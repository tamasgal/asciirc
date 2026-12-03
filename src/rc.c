#include "rc.h"
#include "http.h"
#include "util.h"

#include <openssl/rand.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DDP_LOGIN_ID "login"

void rc_init(Rc *rc, const Url *url)
{
	memset(rc, 0, sizeof(*rc));
	rc->url = *url;
	rc->state = DDP_OFFLINE;
	rc->ws.closed = 1;
	rc->next_id = 1;
}

void rc_free(Rc *rc)
{
	rc_ddp_disconnect(rc);
	free(rc->user_id);
	free(rc->token);
	free(rc->username);
}

static void auth_headers(Rc *rc, Buf *h)
{
	if (rc->user_id && rc->token)
		buf_printf(h, "X-User-Id: %s\r\nX-Auth-Token: %s\r\n", rc->user_id, rc->token);
}

static Json *rc_request(Rc *rc, const char *method, const char *path, const char *ctype, const char *body,
			size_t body_len, int *status, char *err, size_t errlen)
{
	if (rc->offline) {
		snprintf(err, errlen, "not connected to the server");
		rc->last_status = 0;
		if (status)
			*status = 0;
		return NULL;
	}
	Buf h;
	buf_init(&h);
	auth_headers(rc, &h);
	HttpResponse resp;
	int r = http_request(&rc->url, method, path, h.data, ctype, body, body_len, &resp, err, errlen);
	buf_free(&h);
	rc->last_status = r < 0 ? 0 : resp.status;
	if (status)
		*status = rc->last_status;
	if (r < 0) {
		char tmp[256];
		snprintf(tmp, sizeof(tmp), "%s", err);
		snprintf(err, errlen, "%.*s: %s", (int)strcspn(path, "?"), path, tmp);
		return NULL;
	}

	Json *j = json_parse(resp.body.data ? resp.body.data : "", resp.body.len);
	if (resp.status < 200 || resp.status >= 300 || !j ||
	    (json_get(j, "success") && !json_bool(json_get(j, "success")))) {
		const char *msg = json_get_str(j, "error");
		if (!msg)
			msg = json_get_str(j, "message");
		if (msg)
			snprintf(err, errlen, "%s", msg);
		else if (resp.status == 401)
			snprintf(err, errlen, "%s %s: unauthorized (check user id and token)", method, path);
		else
			snprintf(err, errlen, "%s %s: HTTP %d", method, path, resp.status);
		json_free(j);
		j = NULL;
	}
	http_response_free(&resp);
	return j;
}

Json *rc_get(Rc *rc, const char *path, char *err, size_t errlen)
{
	return rc_request(rc, "GET", path, NULL, NULL, 0, NULL, err, errlen);
}

Json *rc_post(Rc *rc, const char *path, const char *body, char *err, size_t errlen)
{
	if (!body)
		body = "{}";
	return rc_request(rc, "POST", path, "application/json", body, strlen(body), NULL, err, errlen);
}

static void form_field(Buf *b, const char *boundary, const char *name, const char *value)
{
	buf_printf(b, "--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n%s\r\n", boundary, name, value);
}

void rc_multipart(Buf *b, const char *boundary, const RcFile *f, const char *desc, const char *tmid)
{
	buf_printf(b, "--%s\r\nContent-Disposition: form-data; name=\"file\"; filename=\"", boundary);
	for (const char *p = f->name; *p; p++)
		buf_putc(b, *p == '"' || *p == '\r' || *p == '\n' || *p == '\\' ? '_' : *p);
	buf_printf(b, "\"\r\nContent-Type: %s\r\n\r\n", f->mime);
	buf_append(b, f->data, f->len);
	buf_puts(b, "\r\n");
	if (desc && *desc)
		form_field(b, boundary, "description", desc);
	if (tmid)
		form_field(b, boundary, "tmid", tmid);
	buf_printf(b, "--%s--\r\n", boundary);
}

static Json *post_multipart(Rc *rc, const char *path, const RcFile *f, const char *desc, const char *tmid,
			    int *status, char *err, size_t errlen)
{
	unsigned char rnd[12];
	char boundary[64] = "asciirc-";
	if (RAND_bytes(rnd, sizeof(rnd)) != 1)
		memset(rnd, 0x5a, sizeof(rnd));
	for (size_t i = 0; i < sizeof(rnd); i++)
		snprintf(boundary + 8 + 2 * i, 3, "%02x", rnd[i]);
	Buf body, ctype;
	buf_init(&body);
	buf_init(&ctype);
	rc_multipart(&body, boundary, f, desc, tmid);
	buf_printf(&ctype, "multipart/form-data; boundary=%s", boundary);
	Json *j = rc_request(rc, "POST", path, ctype.data, body.data, body.len, status, err, errlen);
	buf_free(&body);
	buf_free(&ctype);
	return j;
}

static int split_url(const char *s, Url *u, const char **path)
{
	const char *host = strstr(s, "://");
	if (!host)
		return -1;
	const char *slash = strchr(host + 3, '/');
	char *base = xstrndup(s, slash ? (size_t)(slash - s) : strlen(s));
	int r = url_parse(base, u);
	free(base);
	*path = slash ? slash : "/";
	return r;
}

/* GET a file link from a message, relative to the server or absolute, following redirects.
   Credentials are only sent to the server itself. The body goes to out, or to fd when out is NULL. */
static int fetch(Rc *rc, const char *link, Buf *out, int fd, int *status, char *err, size_t errlen)
{
	Url u = rc->url;
	if (status)
		*status = 0;
	if (rc->offline) {
		snprintf(err, errlen, "not connected to the server");
		return -1;
	}
	char *cur = xstrdup(link);
	int ret = -1;
	err[0] = '\0';
	for (int hop = 0; hop < 6; hop++) {
		const char *path = cur;
		if (cur[0] != '/') {
			if (split_url(cur, &u, &path) < 0) {
				snprintf(err, errlen, "unsupported link");
				break;
			}
			u.insecure = rc->url.insecure;
		} else if (hop == 0) {
			u = rc->url;
		} else {
			u.path[0] = '\0';
		}
		int same = strcmp(u.host, rc->url.host) == 0 && strcmp(u.port, rc->url.port) == 0 && u.tls == rc->url.tls;
		Buf h;
		buf_init(&h);
		if (same)
			auth_headers(rc, &h);
		HttpResponse resp;
		int r = !out ? http_download(&u, path, h.data, fd, &resp, err, errlen)
				: http_request(&u, "GET", path, h.data, NULL, NULL, 0, &resp, err, errlen);
		buf_free(&h);
		if (r < 0) {
			if (status)
				*status = resp.status;
			http_response_free(&resp);
			break;
		}
		if (resp.status >= 300 && resp.status < 400 && resp.location) {
			free(cur);
			cur = xstrdup(resp.location);
			http_response_free(&resp);
			continue;
		}
		if (status)
			*status = resp.status;
		if (resp.status < 200 || resp.status >= 300) {
			snprintf(err, errlen, resp.status == 401 || resp.status == 403 ? "access denied (HTTP %d)" : "HTTP %d",
				 resp.status);
			http_response_free(&resp);
			break;
		}
		if (out) {
			*out = resp.body;
			buf_init(&resp.body);
		}
		http_response_free(&resp);
		ret = 0;
		break;
	}
	if (ret < 0 && !err[0])
		snprintf(err, errlen, "too many redirects");
	free(cur);
	return ret;
}

int rc_fetch(Rc *rc, const char *link, Buf *out, char *err, size_t errlen)
{
	return fetch(rc, link, out, -1, NULL, err, errlen);
}

int rc_fetch_fd(Rc *rc, const char *link, int fd, int *status, char *err, size_t errlen)
{
	return fetch(rc, link, NULL, fd, status, err, errlen);
}

Json *rc_upload(Rc *rc, const char *rid, const RcFile *f, const char *desc, const char *tmid, char *err,
		size_t errlen)
{
	Buf path;
	buf_init(&path);
	buf_puts(&path, "/api/v1/rooms.media/");
	url_encode(&path, rid);
	int status;
	Json *j = post_multipart(rc, path.data, f, NULL, NULL, &status, err, errlen);
	if (!j && status == 404) {
		buf_free(&path);
		buf_init(&path);
		buf_puts(&path, "/api/v1/rooms.upload/");
		url_encode(&path, rid);
		j = post_multipart(rc, path.data, f, desc, tmid, NULL, err, errlen);
		buf_free(&path);
		return j;
	}
	if (!j) {
		buf_free(&path);
		return NULL;
	}
	const char *fid = json_str(json_path(j, "file._id"));
	if (!fid) {
		snprintf(err, errlen, "upload response without a file id");
		json_free(j);
		buf_free(&path);
		return NULL;
	}
	buf_free(&path);
	buf_init(&path);
	buf_puts(&path, "/api/v1/rooms.mediaConfirm/");
	url_encode(&path, rid);
	buf_putc(&path, '/');
	url_encode(&path, fid);
	json_free(j);
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"description\":");
	buf_json_str(&body, desc ? desc : "");
	if (tmid) {
		buf_puts(&body, ",\"tmid\":");
		buf_json_str(&body, tmid);
	}
	buf_putc(&body, '}');
	j = rc_post(rc, path.data, body.data, err, errlen);
	buf_free(&body);
	buf_free(&path);
	return j;
}

int rc_login_password(Rc *rc, const char *user, const char *password, char *err, size_t errlen)
{
	Buf b;
	buf_init(&b);
	buf_puts(&b, "{\"user\":");
	buf_json_str(&b, user);
	buf_puts(&b, ",\"password\":");
	buf_json_str(&b, password);
	buf_puts(&b, "}");
	Json *j = rc_post(rc, "/api/v1/login", b.data, err, errlen);
	memset(b.data, 0, b.len);
	buf_free(&b);
	if (!j)
		return -1;
	const char *uid = json_str(json_path(j, "data.userId"));
	const char *tok = json_str(json_path(j, "data.authToken"));
	if (!uid || !tok) {
		snprintf(err, errlen, "login response without credentials (two-factor authentication is not supported, use a personal access token)");
		json_free(j);
		return -1;
	}
	free(rc->user_id);
	free(rc->token);
	rc->user_id = xstrdup(uid);
	rc->token = xstrdup(tok);
	json_free(j);
	return 0;
}

int rc_fetch_me(Rc *rc, char *err, size_t errlen)
{
	Json *j = rc_get(rc, "/api/v1/me", err, errlen);
	if (!j)
		return -1;
	const char *name = json_get_str(j, "username");
	if (!name) {
		snprintf(err, errlen, "/api/v1/me returned no username");
		json_free(j);
		return -1;
	}
	free(rc->username);
	rc->username = xstrdup(name);
	json_free(j);
	return 0;
}

/* a proxy answers with 5xx while the server behind it is down */
static int login_failure(const Rc *rc)
{
	return rc->last_status == 0 || rc->last_status >= 500 ? RC_UNREACHABLE : RC_REFUSED;
}

/* password is NULL for a personal access token, then user_id and token are already set */
int rc_login(Rc *rc, const char *user, const char *password, char *err, size_t errlen)
{
	rc->offline = 0;
	if ((password && rc_login_password(rc, user, password, err, errlen) < 0) || rc_fetch_me(rc, err, errlen) < 0) {
		int r = login_failure(rc);
		rc->offline = r == RC_UNREACHABLE;
		return r;
	}
	return 0;
}

static int ddp_send(Rc *rc, Buf *b)
{
	return ws_send_text(&rc->ws, b->data, b->len);
}

int rc_ddp_connect(Rc *rc, char *err, size_t errlen)
{
	rc_ddp_disconnect(rc);
	if (ws_connect(&rc->ws, &rc->url, "/websocket", err, errlen) < 0)
		return -1;
	Buf b;
	buf_init(&b);
	buf_puts(&b, "{\"msg\":\"connect\",\"version\":\"1\",\"support\":[\"1\",\"pre2\",\"pre1\"]}");
	int r = ddp_send(rc, &b);
	buf_free(&b);
	if (r < 0) {
		snprintf(err, errlen, "websocket write failed");
		rc_ddp_disconnect(rc);
		return -1;
	}
	rc->state = DDP_CONNECTING;
	rc->last_recv = now_ms();
	rc->ping_sent = 0;
	return 0;
}

void rc_ddp_disconnect(Rc *rc)
{
	if (!rc->ws.closed || rc->ws.conn)
		ws_close(&rc->ws);
	rc->state = DDP_OFFLINE;
}

int rc_ddp_fd(const Rc *rc)
{
	return rc->ws.conn && !rc->ws.closed ? net_fd(rc->ws.conn) : -1;
}

static void ddp_subscribe(Rc *rc, const char *name, const char *event)
{
	Buf b;
	buf_init(&b);
	buf_printf(&b, "{\"msg\":\"sub\",\"id\":\"sub%u\",\"name\":", rc->next_id++);
	buf_json_str(&b, name);
	buf_puts(&b, ",\"params\":[");
	buf_json_str(&b, event);
	buf_puts(&b, ",{\"useCollection\":false,\"args\":[]}]}");
	ddp_send(rc, &b);
	buf_free(&b);
}

static void ddp_handle(Rc *rc, const Json *m, const RcHandlers *h, void *ctx)
{
	const char *type = json_get_str(m, "msg");
	if (!type)
		return;
	if (strcmp(type, "ping") == 0) {
		Buf b;
		buf_init(&b);
		const char *id = json_get_str(m, "id");
		if (id) {
			buf_puts(&b, "{\"msg\":\"pong\",\"id\":");
			buf_json_str(&b, id);
			buf_puts(&b, "}");
		} else {
			buf_puts(&b, "{\"msg\":\"pong\"}");
		}
		ddp_send(rc, &b);
		buf_free(&b);
	} else if (strcmp(type, "connected") == 0) {
		Buf b;
		buf_init(&b);
		/* resume works for personal access tokens too */
		buf_puts(&b, "{\"msg\":\"method\",\"method\":\"login\",\"id\":\"" DDP_LOGIN_ID "\",\"params\":[{\"resume\":");
		buf_json_str(&b, rc->token);
		buf_puts(&b, "}]}");
		ddp_send(rc, &b);
		memset(b.data, 0, b.len);
		buf_free(&b);
		rc->state = DDP_LOGGING_IN;
	} else if (strcmp(type, "failed") == 0) {
		h->status(ctx, 1, "realtime connection refused: unsupported DDP version");
		rc_ddp_disconnect(rc);
	} else if (strcmp(type, "result") == 0) {
		const char *id = json_get_str(m, "id");
		if (id && id[0] == 'm' && h->result) {
			const Json *e = json_get(m, "error");
			const char *reason = json_get_str(e, "reason");
			if (!reason)
				reason = json_get_str(e, "message");
			h->result(ctx, (unsigned)strtoul(id + 1, NULL, 10), json_get(m, "result"),
				  e ? (reason ? reason : "unknown error") : NULL);
			return;
		}
		if (!id || strcmp(id, DDP_LOGIN_ID) != 0)
			return;
		const Json *e = json_get(m, "error");
		if (e) {
			char tmp[512];
			const char *reason = json_get_str(e, "reason");
			if (!reason)
				reason = json_get_str(e, "message");
			snprintf(tmp, sizeof(tmp), "realtime login failed: %s", reason ? reason : "unknown error");
			h->status(ctx, 1, tmp);
			rc_ddp_disconnect(rc);
			return;
		}
		char ev[256];
		ddp_subscribe(rc, "stream-room-messages", "__my_messages__");
		snprintf(ev, sizeof(ev), "%s/subscriptions-changed", rc->user_id);
		ddp_subscribe(rc, "stream-notify-user", ev);
		snprintf(ev, sizeof(ev), "%s/rooms-changed", rc->user_id);
		ddp_subscribe(rc, "stream-notify-user", ev);
		rc->state = DDP_READY;
		h->ready(ctx);
	} else if (strcmp(type, "nosub") == 0) {
		const Json *e = json_get(m, "error");
		if (e) {
			char tmp[512];
			const char *reason = json_get_str(e, "reason");
			snprintf(tmp, sizeof(tmp), "subscription rejected: %s", reason ? reason : "unknown error");
			h->status(ctx, 1, tmp);
		}
	} else if (strcmp(type, "changed") == 0) {
		const char *coll = json_get_str(m, "collection");
		const Json *fields = json_get(m, "fields");
		const char *event = json_get_str(fields, "eventName");
		const Json *args = json_get(fields, "args");
		if (coll && event && args)
			h->stream(ctx, coll, event, args);
	} else if (strcmp(type, "error") == 0) {
		const char *reason = json_get_str(m, "reason");
		char tmp[512];
		snprintf(tmp, sizeof(tmp), "realtime protocol error: %s", reason ? reason : "unknown");
		h->status(ctx, 1, tmp);
	}
}

int rc_ddp_process(Rc *rc, const RcHandlers *h, void *ctx)
{
	size_t before = rc->ws.in.len;
	int alive = ws_fill(&rc->ws) == 0;
	if (rc->ws.in.len > before) {
		rc->last_recv = now_ms();
		rc->ping_sent = 0;
	}
	for (;;) {
		char *msg;
		size_t len;
		int r = ws_next_message(&rc->ws, &msg, &len);
		if (r == 0)
			break;
		if (r < 0) {
			alive = 0;
			break;
		}
		Json *j = json_parse(msg, len);
		free(msg);
		if (j)
			ddp_handle(rc, j, h, ctx);
		json_free(j);
		if (rc->state == DDP_OFFLINE)
			return -1;
	}
	if (!alive) {
		rc_ddp_disconnect(rc);
		return -1;
	}
	return 0;
}

int rc_ddp_ping(Rc *rc)
{
	Buf b;
	buf_init(&b);
	buf_puts(&b, "{\"msg\":\"ping\"}");
	int r = ddp_send(rc, &b);
	buf_free(&b);
	if (r == 0)
		rc->ping_sent = now_ms();
	return r;
}

unsigned rc_ddp_call(Rc *rc, const char *method, const char *params)
{
	if (rc->state != DDP_READY)
		return 0;
	unsigned id = rc->next_id++;
	Buf b;
	buf_init(&b);
	buf_printf(&b, "{\"msg\":\"method\",\"id\":\"m%u\",\"method\":", id);
	buf_json_str(&b, method);
	buf_printf(&b, ",\"params\":%s}", params);
	ddp_send(rc, &b);
	buf_free(&b);
	return id;
}
