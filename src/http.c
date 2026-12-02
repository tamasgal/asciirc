#include "http.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define HTTP_MAX_RESPONSE (64u * 1024 * 1024)

void url_encode(Buf *b, const char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~')
			buf_putc(b, (char)c);
		else
			buf_printf(b, "%%%02X", c);
	}
}

/* encodes what is never valid raw in a request target, like the spaces in file links of old messages,
   and keeps everything else, so an already encoded path stays as it is */
void url_encode_path(Buf *b, const char *s)
{
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c <= 0x20 || c >= 0x7f || strchr("\"<>\\^`{|}", c))
			buf_printf(b, "%%%02X", c);
		else
			buf_putc(b, (char)c);
	}
}

static const char *find_header(const char *hdrs, size_t hlen, const char *name)
{
	size_t nlen = strlen(name);
	const char *p = hdrs;
	const char *end = hdrs + hlen;
	while (p < end) {
		const char *eol = strstr(p, "\r\n");
		if (!eol || eol > end)
			eol = end;
		if ((size_t)(eol - p) > nlen && p[nlen] == ':') {
			size_t i;
			for (i = 0; i < nlen; i++)
				if (tolower((unsigned char)p[i]) != tolower((unsigned char)name[i]))
					break;
			if (i == nlen) {
				const char *v = p + nlen + 1;
				while (*v == ' ' || *v == '\t')
					v++;
				return v;
			}
		}
		p = eol + 2;
	}
	return NULL;
}

static int dechunk(const char *p, size_t n, Buf *out)
{
	const char *end = p + n;
	for (;;) {
		char *endp;
		unsigned long sz = strtoul(p, &endp, 16);
		if (endp == p)
			return -1;
		const char *eol = strstr(endp, "\r\n");
		if (!eol || eol + 2 > end)
			return -1;
		p = eol + 2;
		if (sz == 0)
			return 0;
		if ((size_t)(end - p) < sz + 2)
			return -1;
		buf_append(out, p, sz);
		p += sz + 2;
	}
}

static Conn *send_request(const Url *u, const char *method, const char *path, const char *extra_headers,
			  const char *ctype, const char *body, size_t body_len, char *err, size_t errlen)
{
	Conn *c = net_connect(u, err, errlen);
	if (!c)
		return NULL;

	int default_port = strcmp(u->port, u->tls ? "443" : "80") == 0;
	Buf req;
	buf_init(&req);
	buf_printf(&req, "%s ", method);
	url_encode_path(&req, u->path);
	url_encode_path(&req, path);
	buf_puts(&req, " HTTP/1.1\r\n");
	if (default_port)
		buf_printf(&req, "Host: %s\r\n", u->host);
	else
		buf_printf(&req, "Host: %s:%s\r\n", u->host, u->port);
	buf_puts(&req, "User-Agent: asciirc\r\nAccept: application/json\r\nConnection: close\r\n");
	if (extra_headers)
		buf_puts(&req, extra_headers);
	if (ctype)
		buf_printf(&req, "Content-Type: %s\r\nContent-Length: %zu\r\n", ctype, body_len);
	buf_puts(&req, "\r\n");
	int wr = net_write_all(c, req.data, req.len);
	buf_free(&req);
	if (wr >= 0 && ctype && body_len > 0)
		wr = net_write_all(c, body, body_len);
	if (wr < 0) {
		snprintf(err, errlen, "write failed");
		net_close(c);
		return NULL;
	}
	return c;
}

int http_request(const Url *u, const char *method, const char *path, const char *extra_headers,
		 const char *ctype, const char *body, size_t body_len, HttpResponse *resp, char *err, size_t errlen)
{
	resp->status = 0;
	resp->location = NULL;
	buf_init(&resp->body);

	Conn *c = send_request(u, method, path, extra_headers, ctype, body, body_len, err, errlen);
	if (!c)
		return -1;

	Buf raw;
	buf_init(&raw);
	char tmp[16384];
	for (;;) {
		ssize_t r = net_read(c, tmp, sizeof(tmp));
		if (r == 0)
			break;
		if (r < 0) {
			/* some servers drop tls without close_notify */
			if (raw.len > 0 && r != NET_AGAIN)
				break;
			if (r == NET_AGAIN)
				snprintf(err, errlen, "no answer from the server within %d seconds", NET_TIMEOUT);
			else
				snprintf(err, errlen, "read failed");
			buf_free(&raw);
			net_close(c);
			return -1;
		}
		buf_append(&raw, tmp, (size_t)r);
		if (raw.len > HTTP_MAX_RESPONSE) {
			snprintf(err, errlen, "response too large");
			buf_free(&raw);
			net_close(c);
			return -1;
		}
	}
	net_close(c);

	const char *hend = raw.data ? strstr(raw.data, "\r\n\r\n") : NULL;
	if (!hend || sscanf(raw.data, "HTTP/%*d.%*d %d", &resp->status) != 1) {
		snprintf(err, errlen, "malformed HTTP response");
		buf_free(&raw);
		return -1;
	}
	size_t hlen = (size_t)(hend - raw.data);
	const char *rbody = hend + 4;
	size_t blen = raw.len - hlen - 4;
	const char *loc = find_header(raw.data, hlen, "Location");
	if (loc)
		resp->location = xstrndup(loc, strcspn(loc, "\r\n"));
	const char *te = find_header(raw.data, hlen, "Transfer-Encoding");
	if (te && strncmp(te, "chunked", 7) == 0) {
		if (dechunk(rbody, blen, &resp->body) < 0) {
			snprintf(err, errlen, "malformed chunked response");
			buf_free(&raw);
			buf_free(&resp->body);
			free(resp->location);
			resp->location = NULL;
			return -1;
		}
	} else {
		const char *cl = find_header(raw.data, hlen, "Content-Length");
		if (cl) {
			size_t want = (size_t)strtoull(cl, NULL, 10);
			if (want < blen)
				blen = want;
		}
		buf_append(&resp->body, rbody, blen);
	}
	buf_free(&raw);
	return 0;
}

static int write_all(int fd, const char *p, size_t n)
{
	while (n > 0) {
		ssize_t w = write(fd, p, n);
		if (w < 0 && errno == EINTR)
			continue;
		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

enum { CH_SIZE, CH_DATA, CH_CRLF, CH_DONE };

typedef struct {
	int state;
	unsigned long long left;
	char line[64];
	size_t llen;
} Dechunk;

static int dechunk_feed(Dechunk *d, const char *p, size_t n, int fd)
{
	while (n > 0 && d->state != CH_DONE) {
		if (d->state == CH_DATA) {
			size_t k = d->left < n ? (size_t)d->left : n;
			if (write_all(fd, p, k) < 0)
				return -1;
			p += k;
			n -= k;
			d->left -= k;
			if (d->left == 0)
				d->state = CH_CRLF;
			continue;
		}
		char c = *p++;
		n--;
		if (c != '\n') {
			if (d->state == CH_SIZE && d->llen < sizeof(d->line) - 1)
				d->line[d->llen++] = c;
			continue;
		}
		if (d->state == CH_CRLF) {
			d->state = CH_SIZE;
			continue;
		}
		d->line[d->llen] = '\0';
		d->llen = 0;
		char *end;
		d->left = strtoull(d->line, &end, 16);
		if (end == d->line)
			return -1;
		d->state = d->left ? CH_DATA : CH_DONE;
	}
	return 0;
}

int http_download(const Url *u, const char *path, const char *extra_headers, int fd, HttpResponse *resp, char *err,
		  size_t errlen)
{
	resp->status = 0;
	resp->location = NULL;
	buf_init(&resp->body);
	Conn *c = send_request(u, "GET", path, extra_headers, NULL, NULL, 0, err, errlen);
	if (!c)
		return -1;
	Buf head;
	buf_init(&head);
	char tmp[65536];
	const char *hend = NULL;
	int ret = -1;
	while (!hend) {
		ssize_t r = net_read(c, tmp, sizeof(tmp));
		if (r <= 0) {
			snprintf(err, errlen, r == NET_AGAIN ? "no answer from the server" : "connection closed");
			goto out;
		}
		buf_append(&head, tmp, (size_t)r);
		hend = strstr(head.data, "\r\n\r\n");
		if (!hend && head.len > 65536) {
			snprintf(err, errlen, "malformed HTTP response");
			goto out;
		}
	}
	if (sscanf(head.data, "HTTP/%*d.%*d %d", &resp->status) != 1) {
		snprintf(err, errlen, "malformed HTTP response");
		goto out;
	}
	size_t hlen = (size_t)(hend - head.data);
	const char *loc = find_header(head.data, hlen, "Location");
	if (loc)
		resp->location = xstrndup(loc, strcspn(loc, "\r\n"));
	if (resp->status < 200 || resp->status >= 300) {
		ret = 0;
		goto out;
	}
	const char *te = find_header(head.data, hlen, "Transfer-Encoding");
	int chunked = te && strncmp(te, "chunked", 7) == 0;
	const char *cl = find_header(head.data, hlen, "Content-Length");
	long long want = cl && !chunked ? (long long)strtoull(cl, NULL, 10) : -1;
	Dechunk d;
	memset(&d, 0, sizeof(d));
	const char *p = hend + 4;
	size_t n = head.len - hlen - 4;
	long long got = 0;
	for (;;) {
		if (chunked) {
			if (dechunk_feed(&d, p, n, fd) < 0) {
				snprintf(err, errlen, "write failed or malformed chunked response");
				goto out;
			}
			if (d.state == CH_DONE)
				break;
		} else {
			if (want >= 0 && got + (long long)n > want)
				n = (size_t)(want - got);
			if (write_all(fd, p, n) < 0) {
				snprintf(err, errlen, "write failed: %s", strerror(errno));
				goto out;
			}
			got += (long long)n;
			if (want >= 0 && got >= want)
				break;
		}
		ssize_t r = net_read(c, tmp, sizeof(tmp));
		if (r == 0 || (r < 0 && r != NET_AGAIN && !chunked && want < 0))
			break;
		if (r < 0) {
			snprintf(err, errlen, r == NET_AGAIN ? "download stalled" : "read failed");
			goto out;
		}
		p = tmp;
		n = (size_t)r;
	}
	if (chunked ? d.state != CH_DONE : want >= 0 && got < want) {
		snprintf(err, errlen, "download incomplete");
		goto out;
	}
	ret = 0;
out:
	buf_free(&head);
	net_close(c);
	return ret;
}

void http_response_free(HttpResponse *resp)
{
	buf_free(&resp->body);
	free(resp->location);
	resp->location = NULL;
}
