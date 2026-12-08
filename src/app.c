#include "app.h"
#include "config.h"
#include "fetcher.h"
#include "files.h"
#include "http.h"
#include "preview.h"
#include "ui.h"
#include "util.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MAX_LINES 5000
#define HISTORY_COUNT 50
#define LOG_LOAD 1000
#define BACKFILL_MAX_DELAY 600000
#define RECONNECT_MAX 60
#define PING_IDLE 30000
#define PING_TIMEOUT 15000
#define LOG_CALL_TIMEOUT 60000
#define UPLOAD_MAX (100L * 1024 * 1024)

typedef struct {
	char err[512];
} Err;

static void line_free(Line *ln)
{
	free(ln->nick);
	free(ln->name);
	free(ln->text);
	free(ln->msgid);
	free(ln->raw);
	free(ln->tmid);
	for (size_t i = 0; i < ln->natts; i++) {
		free(ln->atts[i].name);
		free(ln->atts[i].link);
		free(ln->atts[i].thumb);
		free(ln->atts[i].mime);
	}
	free(ln->atts);
}

static Window *win_new(App *app, Server *srv, const char *rid, const char *name, char type)
{
	Window *w = xcalloc(1, sizeof(*w));
	w->srv = srv;
	w->rid = rid ? xstrdup(rid) : NULL;
	w->name = ui_sanitize(name);
	w->type = type;
	app->wins = xrealloc(app->wins, (app->nwins + 1) * sizeof(*app->wins));
	app->wins[app->nwins++] = w;
	app->dirty = 1;
	return w;
}

static void win_free(Window *w)
{
	for (size_t i = 0; i < w->nlines; i++)
		line_free(&w->lines[i]);
	free(w->lines);
	free(w->rid);
	free(w->name);
	free(w->label);
	free(w->topic);
	free(w);
}

static size_t win_index(const App *app, const Window *w)
{
	for (size_t i = 0; i < app->nwins; i++)
		if (app->wins[i] == w)
			return i;
	return 0;
}

static Window *win_by_rid(App *app, Server *srv, const char *rid)
{
	for (size_t i = 0; i < app->nwins; i++)
		if (app->wins[i]->srv == srv && app->wins[i]->rid && strcmp(app->wins[i]->rid, rid) == 0)
			return app->wins[i];
	return NULL;
}

static Window *win_by_name(App *app, Server *srv, const char *name)
{
	const char *bare = name[0] == '#' ? name + 1 : name;
	for (size_t i = 0; i < app->nwins; i++) {
		const char *wn = app->wins[i]->name;
		if (app->wins[i]->srv == srv && app->wins[i]->rid && str_casecmp(wn[0] == '#' ? wn + 1 : wn, bare) == 0)
			return app->wins[i];
	}
	return NULL;
}

static Window *current(App *app)
{
	return app->wins[app->cur];
}

static Server *cur_srv(App *app)
{
	return win_server(app, current(app));
}

static void load_history(App *app, Window *w);

static void upload_cancel(App *app)
{
	path_list_free(app->upload_paths, app->upload_n);
	app->upload_paths = NULL;
	app->upload_n = 0;
}

static void view_free(App *app)
{
	app->view_active = 0;
	app->view_dirty = 0;
	free(app->view_name);
	app->view_name = NULL;
	buf_free(&app->view_data);
}

static void reset_modes(App *app)
{
	upload_cancel(app);
	view_free(app);
	free(app->sel_id);
	app->sel_id = NULL;
	free(app->reply_tmid);
	app->reply_tmid = NULL;
	free(app->reply_to);
	app->reply_to = NULL;
	app->react_active = 0;
	app->scroll_mode = 0;
	app->search_active = 0;
	app->search_text[0] = '\0';
	app->search_hit = 0;
	app->search_reveal = 0;
	app->search_failed = 0;
}

static void win_remove(App *app, Window *w)
{
	size_t idx = win_index(app, w);
	if (idx == 0)
		return;
	reset_modes(app);
	win_free(w);
	memmove(app->wins + idx, app->wins + idx + 1, (app->nwins - idx - 1) * sizeof(*app->wins));
	app->nwins--;
	if (app->cur >= idx && app->cur > 0)
		app->cur--;
	Window *c = current(app);
	c->activity = ACT_NONE;
	c->unread = 0;
	c->unread_credit = 0;
	if (!c->history_loaded)
		load_history(app, c);
	app->dirty = 1;
}

static void notify_line(const Window *w, const Line *ln)
{
	const char *text = ln->text + ln->ctx_len;
	size_t len = strlen(text);
	if (ln->meta_len && len > ln->meta_len)
		len -= ln->meta_len + 1;
	Buf b;
	buf_init(&b);
	buf_puts(&b, ln->name ? ln->name : ln->nick ? ln->nick : "?");
	if (w->type != 'd')
		buf_printf(&b, " in %s", w->name);
	buf_puts(&b, ": ");
	buf_append(&b, text, len);
	ui_notify(b.data);
	buf_free(&b);
}

static void win_append(App *app, Window *w, Line *ln, int notify)
{
	if (w->nlines == w->cap) {
		w->cap = w->cap ? w->cap * 2 : 64;
		w->lines = xrealloc(w->lines, w->cap * sizeof(*w->lines));
	}
	w->lines[w->nlines++] = *ln;
	if (w->nlines > MAX_LINES) {
		size_t drop = w->nlines - MAX_LINES;
		for (size_t i = 0; i < drop; i++)
			line_free(&w->lines[i]);
		memmove(w->lines, w->lines + drop, MAX_LINES * sizeof(*w->lines));
		w->nlines = MAX_LINES;
	}
	if (notify && !ln->own) {
		Activity a = ACT_EVENT;
		if (ln->highlight || (w->type == 'd' && ln->kind != LINE_EVENT))
			a = ACT_HIGHLIGHT;
		else if (ln->kind == LINE_MSG || ln->kind == LINE_ACTION)
			a = ACT_MSG;
		if (w != current(app)) {
			if (a > w->activity)
				w->activity = a;
			if (a >= ACT_MSG) {
				if (w->unread_credit > 0)
					w->unread_credit--;
				else
					w->unread++;
			}
		}
		if (a >= ACT_MSG && w->rid)
			w->needs_read = 1;
		if (ln->highlight && app->notify)
			notify_line(w, ln);
	}
	app->dirty = 1;
}

static void add_raw(App *app, Window *w, LineKind kind, const char *text)
{
	Line ln;
	memset(&ln, 0, sizeof(ln));
	ln.ts = time(NULL);
	ln.kind = kind;
	ln.text = ui_sanitize(text);
	win_append(app, w ? w : app->wins[0], &ln, 0);
}

static void add_text(App *app, Window *w, LineKind kind, const char *fmt, va_list ap)
{
	char tmp[4096];
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	add_raw(app, w, kind, tmp);
}

void app_info(App *app, Window *w, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	add_text(app, w, LINE_INFO, fmt, ap);
	va_end(ap);
}

void app_error(App *app, Window *w, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	add_text(app, w, LINE_ERROR, fmt, ap);
	va_end(ap);
}

static void srv_msg(Server *srv, LineKind kind, const char *fmt, ...)
{
	char tmp[4096];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(tmp, sizeof(tmp), fmt, ap);
	va_end(ap);
	if (srv->app->nservers > 1)
		(kind == LINE_ERROR ? app_error : app_info)(srv->app, NULL, "[%s] %s", srv->name, tmp);
	else
		(kind == LINE_ERROR ? app_error : app_info)(srv->app, NULL, "%s", tmp);
}

static Line *find_line(Window *w, const char *msgid)
{
	for (size_t i = w->nlines; i > 0; i--)
		if (w->lines[i - 1].msgid && strcmp(w->lines[i - 1].msgid, msgid) == 0)
			return &w->lines[i - 1];
	return NULL;
}

static void base_url(const Url *u, Buf *b)
{
	int def = strcmp(u->port, u->tls ? "443" : "80") == 0;
	buf_printf(b, "%s://%s%s%s%s", u->tls ? "https" : "http", u->host, def ? "" : ":", def ? "" : u->port,
		   u->path);
}

static void describe_event(Buf *b, const char *t, const char *user, const char *msg)
{
	if (strcmp(t, "uj") == 0 || strcmp(t, "ujt") == 0)
		buf_printf(b, "%s has joined", user);
	else if (strcmp(t, "ul") == 0 || strcmp(t, "ult") == 0)
		buf_printf(b, "%s has left", user);
	else if (strcmp(t, "au") == 0 || strcmp(t, "added-user-to-team") == 0)
		buf_printf(b, "%s added %s", user, msg);
	else if (strcmp(t, "ru") == 0 || strcmp(t, "removed-user-from-team") == 0)
		buf_printf(b, "%s removed %s", user, msg);
	else if (strcmp(t, "r") == 0)
		buf_printf(b, "%s changed the room name to %s", user, msg);
	else if (strcmp(t, "room_changed_topic") == 0)
		buf_printf(b, "%s changed the topic to: %s", user, msg);
	else if (strcmp(t, "room_changed_description") == 0)
		buf_printf(b, "%s changed the description to: %s", user, msg);
	else if (strcmp(t, "room_changed_announcement") == 0)
		buf_printf(b, "%s changed the announcement to: %s", user, msg);
	else if (strcmp(t, "user-muted") == 0)
		buf_printf(b, "%s muted %s", user, msg);
	else if (strcmp(t, "user-unmuted") == 0)
		buf_printf(b, "%s unmuted %s", user, msg);
	else if (strcmp(t, "subscription-role-added") == 0)
		buf_printf(b, "%s was given a role by %s", msg, user);
	else if (strcmp(t, "subscription-role-removed") == 0)
		buf_printf(b, "%s lost a role, removed by %s", msg, user);
	else if (strcmp(t, "message_pinned") == 0)
		buf_printf(b, "%s pinned a message", user);
	else if (strcmp(t, "discussion-created") == 0)
		buf_printf(b, "%s started a discussion: %s", user, msg);
	else if (strcmp(t, "rm") == 0)
		buf_printf(b, "message by %s was removed", user);
	else if (*msg)
		buf_printf(b, "%s: %s (%s)", user, msg, t);
	else
		buf_printf(b, "%s: %s", user, t);
}

static int matches_keyword(const Server *srv, const char *text)
{
	if (srv->rc.username && str_find_word(text, srv->rc.username))
		return 1;
	for (size_t i = 0; i < srv->nhl_words; i++)
		if (str_find_word(text, srv->hl_words[i]))
			return 1;
	return 0;
}

static int mentions_me(const Json *m, const char *me)
{
	const Json *mentions = json_get(m, "mentions");
	for (size_t i = 0; i < json_len(mentions); i++) {
		const char *u = json_get_str(json_at(mentions, i), "username");
		if (u && (strcmp(u, "all") == 0 || strcmp(u, "here") == 0 || (me && strcmp(u, me) == 0)))
			return 1;
	}
	return 0;
}

static void put_size(Buf *b, long long n)
{
	if (n >= 1024LL * 1024 * 1024)
		buf_printf(b, "%.1f GB", n / 1073741824.0);
	else if (n >= 1024 * 1024)
		buf_printf(b, "%.1f MB", n / 1048576.0);
	else if (n >= 1024)
		buf_printf(b, "%lld kB", (n + 1023) / 1024);
	else
		buf_printf(b, "%lld B", n);
}

static const Json *file_entry(const Json *m, const char *name)
{
	const Json *files = json_get(m, "files");
	for (size_t i = 0; i < json_len(files); i++) {
		const char *fn = json_get_str(json_at(files, i), "name");
		if (fn && name && strcmp(fn, name) == 0)
			return json_at(files, i);
	}
	const Json *f = json_get(m, "file");
	const char *fn = json_get_str(f, "name");
	return fn && name && strcmp(fn, name) == 0 ? f : NULL;
}

static void describe_attachments(Line *ln, Buf *b, const Json *m)
{
	const Json *atts = json_get(m, "attachments");
	for (size_t i = 0; i < json_len(atts); i++) {
		const Json *a = json_at(atts, i);
		const char *title = json_get_str(a, "title");
		const char *link = json_get_str(a, "title_link");
		const char *desc = json_get_str(a, "description");
		const char *text = json_get_str(a, "text");
		const char *author = json_get_str(a, "author_name");
		if (b->len > 0)
			buf_putc(b, '\n');
		if (link) {
			const Json *f = file_entry(m, title);
			const char *mime = json_get_str(a, "image_type");
			if (!mime)
				mime = json_get_str(f, "type");
			double size = json_num(json_get(a, "image_size"), json_num(json_get(a, "size"), json_num(json_get(f, "size"), -1)));
			ln->atts = xrealloc(ln->atts, (ln->natts + 1) * sizeof(*ln->atts));
			Attachment *at = &ln->atts[ln->natts++];
			at->name = ui_sanitize(title ? title : path_base(link));
			at->link = xstrdup(link);
			const char *thumb = json_get_str(a, "image_url");
			at->thumb = thumb && *thumb ? xstrdup(thumb) : NULL;
			at->mime = mime ? ui_sanitize(mime) : NULL;
			at->size = (long long)size;
			at->width = (int)json_num(json_path(a, "image_dimensions.width"), 0);
			at->height = (int)json_num(json_path(a, "image_dimensions.height"), 0);
			buf_printf(b, "[file] %s", at->name);
			if (at->size >= 0 || at->mime) {
				buf_puts(b, " (");
				if (at->size >= 0)
					put_size(b, at->size);
				if (at->mime)
					buf_printf(b, "%s%s", at->size >= 0 ? ", " : "", at->mime);
				buf_putc(b, ')');
			}
			if (desc && *desc)
				buf_printf(b, " %s", desc);
		} else if (author && text) {
			buf_printf(b, "[quote] %s: %s", author, text);
		} else {
			buf_puts(b, "[attachment]");
			if (title)
				buf_printf(b, " %s", title);
			if (text)
				buf_printf(b, " %s", text);
			if (desc)
				buf_printf(b, " %s", desc);
		}
	}
}

static int is_me(Server *srv, const char *user)
{
	return user && srv->rc.username && strcmp(user, srv->rc.username) == 0;
}

static void put_snippet(Buf *b, const char *s, size_t max)
{
	size_t n = 0;
	while (s[n] && n < max)
		n++;
	while (n > 0 && s[n] && ((unsigned char)s[n] & 0xc0) == 0x80)
		n--;
	for (size_t i = 0; i < n; i++)
		buf_putc(b, s[i] == '\n' || s[i] == '\r' || s[i] == '\t' ? ' ' : s[i]);
	if (s[n])
		buf_puts(b, "...");
}

static void put_context(App *app, Buf *b, const Json *m)
{
	const char *user = json_str(json_path(m, "u.username"));
	const char *name = json_str(json_path(m, "u.name"));
	const char *msg = json_get_str(m, "msg");
	buf_puts(b, !app->show_usernames && name && *name ? name : user ? user : "?");
	if (msg && *msg) {
		buf_puts(b, ": ");
		put_snippet(b, msg, 40);
	}
}

static const Json *find_msg(const Json *arr, const char *id)
{
	for (size_t i = 0; i < json_len(arr); i++) {
		const char *mid = json_get_str(json_at(arr, i), "_id");
		if (mid && strcmp(mid, id) == 0)
			return json_at(arr, i);
	}
	return NULL;
}

static char *thread_context(App *app, Window *w, const char *tmid, const Json *scope)
{
	Server *srv = w->srv;
	Buf b;
	buf_init(&b);
	Line *p = find_line(w, tmid);
	const Json *pm = find_msg(scope, tmid);
	if (p) {
		buf_puts(&b, p->name ? p->name : p->nick);
		if (p->raw && *p->raw) {
			buf_puts(&b, ": ");
			put_snippet(&b, p->raw, 40);
		}
		return buf_steal(&b);
	}
	if (pm) {
		put_context(app, &b, pm);
		return buf_steal(&b);
	}
	for (size_t i = 0; i < srv->ntctx; i++)
		if (strcmp(srv->tctx_id[i], tmid) == 0)
			return srv->tctx_text[i] ? xstrdup(srv->tctx_text[i]) : NULL;
	if (srv->tctx_budget == 0 || srv->rc.offline)
		return NULL;
	if (srv->tctx_budget > 0)
		srv->tctx_budget--;
	Buf path;
	buf_init(&path);
	buf_puts(&path, "/api/v1/chat.getMessage?msgId=");
	url_encode(&path, tmid);
	Err e;
	Json *j = rc_get(&srv->rc, path.data, e.err, sizeof(e.err));
	buf_free(&path);
	const Json *jm = json_get(j, "message");
	char *text = NULL;
	if (jm) {
		put_context(app, &b, jm);
		text = buf_steal(&b);
	}
	json_free(j);
	srv->tctx_id = xrealloc(srv->tctx_id, (srv->ntctx + 1) * sizeof(*srv->tctx_id));
	srv->tctx_text = xrealloc(srv->tctx_text, (srv->ntctx + 1) * sizeof(*srv->tctx_text));
	srv->tctx_id[srv->ntctx] = xstrdup(tmid);
	srv->tctx_text[srv->ntctx] = text;
	srv->ntctx++;
	buf_free(&b);
	return text ? xstrdup(text) : NULL;
}

static void describe_meta(App *app, Server *srv, Buf *b, const Json *m)
{
	const Json *r = json_get(m, "reactions");
	for (size_t i = 0; r && r->type == JSON_OBJECT && i < r->len; i++) {
		const Json *users = json_get(r->items[i], "usernames");
		const Json *names = app->show_usernames ? NULL : json_get(r->items[i], "names");
		size_t n = json_len(users);
		if (n == 0)
			continue;
		if (b->len)
			buf_puts(b, "  ");
		buf_puts(b, r->keys[i]);
		buf_putc(b, ' ');
		for (size_t k = 0; k < n && k < 3; k++) {
			const char *u = json_str(json_at(users, k));
			const char *nm = json_str(json_at(names, k));
			if (k)
				buf_puts(b, ", ");
			buf_puts(b, is_me(srv, u) ? "you" : nm && *nm ? nm : u ? u : "?");
		}
		if (n > 3)
			buf_printf(b, " +%zu", n - 3);
	}
	int tc = (int)json_num(json_get(m, "tcount"), 0);
	if (tc > 0) {
		if (b->len)
			buf_puts(b, "  ");
		buf_printf(b, tc == 1 ? "%d reply" : "%d replies", tc);
	}
}

static int msg_to_line(App *app, const Json *m, Window *w, Line *ln, const Json *scope)
{
	Server *srv = w->srv;
	memset(ln, 0, sizeof(*ln));
	const char *id = json_get_str(m, "_id");
	const char *user = json_str(json_path(m, "u.username"));
	const char *msg = json_get_str(m, "msg");
	const char *t = json_get_str(m, "t");
	const char *name = json_str(json_path(m, "u.name"));
	if (!user)
		user = "?";
	if (app->show_usernames || (name && !*name))
		name = NULL;
	if (!msg)
		msg = "";

	const Json *tsj = json_get(m, "ts");
	ln->ts = time(NULL);
	if (json_str(tsj))
		ln->ts = parse_iso8601(json_str(tsj));
	else if (json_get(tsj, "$date"))
		ln->ts = (time_t)(json_num(json_get(tsj, "$date"), 0) / 1000);

	Buf text;
	buf_init(&text);
	if (t && strcmp(t, "e2e") != 0) {
		ln->kind = LINE_EVENT;
		describe_event(&text, t, name ? name : user, msg);
	} else {
		ln->kind = LINE_MSG;
		if (t)
			buf_puts(&text, "[encrypted message]");
		else
			buf_puts(&text, msg);
		size_t before = text.len;
		Buf att;
		buf_init(&att);
		describe_attachments(ln, &att, m);
		if (att.len) {
			if (before > 0 && msg[0])
				buf_putc(&text, '\n');
			buf_append(&text, att.data, att.len);
		}
		buf_free(&att);
		if (json_get(m, "editedAt"))
			buf_puts(&text, " (edited)");
	}

	ln->nick = ui_sanitize(user);
	ln->name = name ? ui_sanitize(name) : NULL;
	const char *tmid = json_get_str(m, "tmid");
	if (tmid)
		ln->tmid = xstrdup(tmid);
	Buf full;
	buf_init(&full);
	if (tmid && ln->kind == LINE_MSG) {
		char *ctx = thread_context(app, w, tmid, scope);
		Buf c;
		buf_init(&c);
		buf_puts(&c, ctx ? "[re " : "[thread");
		if (ctx)
			buf_puts(&c, ctx);
		buf_puts(&c, "] ");
		free(ctx);
		char *cs = ui_sanitize(c.data);
		buf_puts(&full, cs);
		ln->ctx_len = full.len;
		free(cs);
		buf_free(&c);
	}
	char *body = ui_sanitize(text.data ? text.data : "");
	buf_puts(&full, body);
	free(body);
	buf_free(&text);
	if (ln->kind == LINE_MSG) {
		Buf meta;
		buf_init(&meta);
		describe_meta(app, srv, &meta, m);
		if (meta.len) {
			char *ms = ui_sanitize(meta.data);
			buf_putc(&full, '\n');
			buf_puts(&full, ms);
			ln->meta_len = strlen(ms);
			free(ms);
		}
		buf_free(&meta);
	}
	ln->text = buf_steal(&full);
	ln->msgid = id ? xstrdup(id) : NULL;
	ln->raw = xstrdup(msg);
	ln->own = is_me(srv, user);
	if (!ln->own && ln->kind == LINE_MSG)
		ln->highlight = mentions_me(m, srv->rc.username) || (!t && matches_keyword(srv, msg));
	return 0;
}

/* moves the changed parts of ln into old, ln keeps the old ones for line_free */
static void line_update(Line *old, Line *ln)
{
	Line tmp = *old;
	old->text = ln->text;
	old->raw = ln->raw;
	old->atts = ln->atts;
	old->natts = ln->natts;
	old->kind = ln->kind;
	old->ctx_len = ln->ctx_len;
	old->meta_len = ln->meta_len;
	ln->text = tmp.text;
	ln->raw = tmp.raw;
	ln->atts = tmp.atts;
	ln->natts = tmp.natts;
}

/* DM logs carry the display name too, a bare username is hard to recognize */
static LogRoom *log_sub_room(Server *srv, const Subscription *sub)
{
	LogRoom *r;
	if (!sub->fname || strcmp(sub->fname, sub->name) == 0) {
		r = chatlog_room(&srv->log, sub->rid, sub->name);
	} else {
		Buf b;
		buf_init(&b);
		buf_printf(&b, "%s (%s)", sub->name, sub->fname);
		r = chatlog_room(&srv->log, sub->rid, b.data);
		buf_free(&b);
	}
	if (r) {
		r->type = sub->type;
		r->open = sub->open;
		r->fav = sub->fav;
		if (sub->ts > 0)
			r->joined = sub->ts;
		chatlog_set_str(&r->name, sub->name);
		chatlog_set_str(&r->fname, sub->fname);
	}
	return r;
}

static LogRoom *log_room(Server *srv, const char *rid)
{
	if (!srv->log.dir || !rid)
		return NULL;
	LogRoom *r = chatlog_find(&srv->log, rid);
	if (r)
		return r;
	for (size_t i = 0; i < srv->nsubs; i++)
		if (strcmp(srv->subs[i].rid, rid) == 0)
			return log_sub_room(srv, &srv->subs[i]);
	return chatlog_room(&srv->log, rid, NULL);
}

static void log_msg(Server *srv, const char *rid, const Json *m)
{
	LogRoom *r = log_room(srv, rid);
	if (r && chatlog_append(&srv->log, r, m, 0) > 0)
		r->count++;
}

static void log_batch(Server *srv, const char *rid, const Json *msgs)
{
	for (size_t i = 0; i < json_len(msgs); i++)
		log_msg(srv, rid, json_at(msgs, i));
}

static void add_message(App *app, Window *w, const Json *m, int notify)
{
	log_msg(w->srv, w->rid, m);
	Line ln;
	if (msg_to_line(app, m, w, &ln, NULL) < 0)
		return;
	if (ln.msgid) {
		Line *old = find_line(w, ln.msgid);
		if (old) {
			if (strcmp(old->text, ln.text) != 0 || ln.kind != old->kind) {
				line_update(old, &ln);
				app->dirty = 1;
			}
			line_free(&ln);
			return;
		}
	}
	win_append(app, w, &ln, notify);
}

static const char *history_endpoint(char type)
{
	switch (type) {
	case 'c': return "channels";
	case 'p': return "groups";
	case 'd': return "im";
	default: return NULL;
	}
}

static void merge_history(App *app, Window *w, const Json *msgs);

static void load_history(App *app, Window *w)
{
	int first = !w->history_loaded;
	w->history_loaded = 1;
	const char *ep = history_endpoint(w->type);
	if (!w->rid || !ep)
		return;
	if (first) {
		LogRoom *r = log_room(w->srv, w->rid);
		Json *local = r ? chatlog_read(&w->srv->log, r, LOG_LOAD) : NULL;
		if (local)
			merge_history(app, w, local);
		json_free(local);
	}
	Buf params;
	buf_init(&params);
	buf_puts(&params, "[");
	buf_json_str(&params, w->rid);
	buf_printf(&params, ",null,%d,null]", HISTORY_COUNT);
	w->history_call = rc_ddp_call(&w->srv->rc, "loadHistory", params.data);
	buf_free(&params);
	if (w->history_call || w->srv->rc.offline)
		return;
	Buf path;
	buf_init(&path);
	buf_printf(&path, "/api/v1/%s.history?roomId=", ep);
	url_encode(&path, w->rid);
	buf_printf(&path, "&count=%d", HISTORY_COUNT);
	Err e;
	Json *j = rc_get(&w->srv->rc, path.data, e.err, sizeof(e.err));
	buf_free(&path);
	if (!j) {
		app_error(app, w, "Could not load history: %s", e.err);
		return;
	}
	log_batch(w->srv, w->rid, json_get(j, "messages"));
	merge_history(app, w, json_get(j, "messages"));
	json_free(j);
}

static void merge_history(App *app, Window *w, const Json *msgs)
{
	size_t n = json_len(msgs);
	Line *hist = xcalloc(n ? n : 1, sizeof(*hist));
	size_t nh = 0;
	w->srv->tctx_budget = 10;
	for (size_t i = n; i > 0; i--) {
		Line ln;
		if (msg_to_line(app, json_at(msgs, i - 1), w, &ln, msgs) < 0)
			continue;
		Line *old = ln.msgid ? find_line(w, ln.msgid) : NULL;
		if (old) {
			if (strcmp(old->text, ln.text) != 0)
				line_update(old, &ln);
			line_free(&ln);
			continue;
		}
		hist[nh++] = ln;
	}
	w->srv->tctx_budget = -1;
	for (size_t i = 1; i < nh; i++) {
		Line ln = hist[i];
		size_t k = i;
		for (; k > 0 && hist[k - 1].ts > ln.ts; k--)
			hist[k] = hist[k - 1];
		hist[k] = ln;
	}

	size_t total = nh + w->nlines;
	Line *merged = xcalloc(total ? total : 1, sizeof(*merged));
	size_t a = 0, b = 0, k = 0;
	while (a < nh || b < w->nlines) {
		if (b >= w->nlines || (a < nh && hist[a].ts <= w->lines[b].ts))
			merged[k++] = hist[a++];
		else
			merged[k++] = w->lines[b++];
	}
	free(hist);
	free(w->lines);
	w->lines = merged;
	w->nlines = total;
	w->cap = total ? total : 1;
	app->dirty = 1;
}

static void mark_read(Window *w)
{
	if (w->rid && w->srv->rc.offline)
		return;
	w->needs_read = 0;
	if (!w->rid)
		return;
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"rid\":");
	buf_json_str(&body, w->rid);
	buf_puts(&body, "}");
	Err e;
	Json *j = rc_post(&w->srv->rc, "/api/v1/subscriptions.read", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j)
		srv_msg(w->srv, LINE_ERROR, "Could not mark %s as read: %s", w->name, e.err);
	json_free(j);
}

void app_switch(App *app, size_t idx)
{
	if (idx >= app->nwins)
		return;
	if (idx != app->cur)
		reset_modes(app);
	Window *old = current(app);
	if (idx != app->cur) {
		if (old->needs_read)
			mark_read(old);
		old->seen = time(NULL);
		old->marker = 0;
	}
	app->cur = idx;
	Window *w = current(app);
	int unread = w->activity >= ACT_MSG || w->needs_read;
	if (w->activity >= ACT_MSG)
		w->marker = w->seen;
	w->activity = ACT_NONE;
	w->unread = 0;
	w->unread_credit = 0;
	if (!w->history_loaded)
		load_history(app, w);
	if (unread)
		mark_read(w);
	app->dirty = 1;
}

static char *window_name(const char *name, char type)
{
	Buf b;
	buf_init(&b);
	if (type == 'c' || type == 'p')
		buf_putc(&b, '#');
	buf_puts(&b, name);
	return buf_steal(&b);
}

static const char *sub_display_name(const Json *s)
{
	const char *fname = json_get_str(s, "fname");
	if (json_get(s, "prid") && fname)
		return fname;
	const char *name = json_get_str(s, "name");
	return name ? name : fname ? fname : "?";
}

static void label_window(App *app, Window *w)
{
	for (size_t i = 0; w->rid && i < w->srv->nsubs; i++)
		if (strcmp(w->srv->subs[i].rid, w->rid) == 0)
			w->fav = w->srv->subs[i].fav;
	if (app->show_usernames || !w->rid)
		return;
	for (size_t i = 0; i < w->srv->nsubs; i++) {
		Subscription *s = &w->srv->subs[i];
		if (!s->fname || strcmp(s->rid, w->rid) != 0)
			continue;
		if (!w->label || strcmp(w->label, s->fname) != 0) {
			free(w->label);
			w->label = ui_sanitize(s->fname);
			free(w->topic);
			w->topic = xstrdup(w->label);
			app->dirty = 1;
		}
		return;
	}
}

static Window *open_window(App *app, Server *srv, const char *rid, const char *name, char type)
{
	Window *w = win_by_rid(app, srv, rid);
	if (w)
		return w;
	char *wn = window_name(name, type);
	w = win_new(app, srv, rid, wn, type);
	free(wn);
	if (type == 'd')
		w->topic = xstrdup(w->name);
	w->seen = time(NULL) - 1;
	label_window(app, w);
	return w;
}

static int type_rank(char t)
{
	return t == 'c' || t == 'p' ? 0 : t == 'd' ? 1 : 2;
}

static int sub_cmp(const void *pa, const void *pb)
{
	const Subscription *a = pa, *b = pb;
	int ra = type_rank(a->type), rb = type_rank(b->type);
	if (ra != rb)
		return ra - rb;
	return str_casecmp(a->name, b->name);
}

static void free_subs(Server *srv)
{
	for (size_t i = 0; i < srv->nsubs; i++) {
		free(srv->subs[i].rid);
		free(srv->subs[i].name);
		free(srv->subs[i].fname);
	}
	free(srv->subs);
	srv->subs = NULL;
	srv->nsubs = 0;
}

static int load_subscriptions(App *app, Server *srv, int initial)
{
	Err e;
	Json *j = rc_get(&srv->rc, "/api/v1/subscriptions.get", e.err, sizeof(e.err));
	if (!j) {
		srv_msg(srv, LINE_ERROR, "Could not load subscriptions: %s", e.err);
		return -1;
	}
	const Json *upd = json_get(j, "update");
	size_t n = json_len(upd);
	free_subs(srv);
	srv->subs = xcalloc(n ? n : 1, sizeof(*srv->subs));
	for (size_t i = 0; i < n; i++) {
		const Json *s = json_at(upd, i);
		const char *rid = json_get_str(s, "rid");
		const char *t = json_get_str(s, "t");
		if (!rid || !t)
			continue;
		Subscription *sub = &srv->subs[srv->nsubs++];
		sub->rid = xstrdup(rid);
		sub->name = xstrdup(sub_display_name(s));
		const char *fname = json_get_str(s, "fname");
		sub->fname = fname && *fname && t[0] == 'd' ? xstrdup(fname) : NULL;
		sub->type = t[0];
		sub->open = json_get(s, "open") ? json_bool(json_get(s, "open")) : 1;
		sub->fav = json_bool(json_get(s, "f"));
		sub->unread = (int)json_num(json_get(s, "unread"), 0);
		sub->mentions = (int)json_num(json_get(s, "userMentions"), 0);
		sub->alert = json_bool(json_get(s, "alert"));
		sub->ts = chatlog_ts(json_get(s, "ts"));
		const Json *ls = json_get(s, "ls");
		if (json_str(ls))
			sub->ls = parse_iso8601(json_str(ls));
		else if (json_get(ls, "$date"))
			sub->ls = (time_t)(json_num(json_get(ls, "$date"), 0) / 1000);
	}
	json_free(j);
	qsort(srv->subs, srv->nsubs, sizeof(*srv->subs), sub_cmp);
	for (size_t i = 0; i < srv->nsubs && srv->log.dir; i++)
		log_sub_room(srv, &srv->subs[i]);
	if (srv->subs_stale)
		initial = 1;
	srv->subs_stale = 0;

	for (size_t i = 0; i < srv->nsubs; i++) {
		Subscription *s = &srv->subs[i];
		Window *w = win_by_rid(app, srv, s->rid);
		if (!w && s->open)
			w = open_window(app, srv, s->rid, s->name, s->type);
		else if (!initial)
			continue;
		if (!w)
			continue;
		if (s->ls)
			w->seen = s->ls;
		if (initial && (s->unread > 0 || s->mentions > 0 || s->alert)) {
			if (w != current(app)) {
				w->activity = s->mentions > 0 || s->type == 'd' ? ACT_HIGHLIGHT : ACT_MSG;
				w->unread = s->unread;
			}
			w->needs_read = 1;
		}
	}
	for (size_t i = 0; i < app->nwins; i++)
		if (app->wins[i]->srv == srv)
			label_window(app, app->wins[i]);
	return 0;
}

/* the rooms of the last session, so the windows are there while the server cannot be reached */
static void subs_from_log(App *app, Server *srv)
{
	ChatLog *log = &srv->log;
	free_subs(srv);
	srv->subs = xcalloc(log->nrooms ? log->nrooms : 1, sizeof(*srv->subs));
	for (size_t i = 0; i < log->nrooms; i++) {
		const LogRoom *r = &log->rooms[i];
		if (!r->type || !r->name)
			continue;
		Subscription *sub = &srv->subs[srv->nsubs++];
		sub->rid = xstrdup(r->rid);
		sub->name = xstrdup(r->name);
		sub->fname = r->fname ? xstrdup(r->fname) : NULL;
		sub->type = r->type;
		sub->open = r->open;
		sub->fav = r->fav;
	}
	qsort(srv->subs, srv->nsubs, sizeof(*srv->subs), sub_cmp);
	srv->subs_stale = 1;
	for (size_t i = 0; i < srv->nsubs; i++) {
		Subscription *s = &srv->subs[i];
		if (!s->open || win_by_rid(app, srv, s->rid))
			continue;
		Window *w = open_window(app, srv, s->rid, s->name, s->type);
		const LogRoom *r = chatlog_find(log, s->rid);
		if (w->type != 'd' && r && r->topic) {
			free(w->topic);
			w->topic = ui_sanitize(r->topic);
		}
	}
	for (size_t i = 0; i < app->nwins; i++)
		if (app->wins[i]->srv == srv)
			label_window(app, app->wins[i]);
}

static void load_topics(App *app, Server *srv)
{
	Err e;
	Json *j = rc_get(&srv->rc, "/api/v1/rooms.get", e.err, sizeof(e.err));
	if (!j) {
		srv_msg(srv, LINE_ERROR, "Could not load room topics: %s", e.err);
		return;
	}
	const Json *upd = json_get(j, "update");
	for (size_t i = 0; i < json_len(upd); i++) {
		const Json *r = json_at(upd, i);
		const char *id = json_get_str(r, "_id");
		const char *topic = json_get_str(r, "topic");
		LogRoom *lr = id ? chatlog_find(&srv->log, id) : NULL;
		if (lr) {
			const Json *lm = json_get(r, "lm");
			lr->lm = lm ? chatlog_ts(lm) : 0;
			lr->msgs = (long long)json_num(json_get(r, "msgs"), 0);
		}
		Window *w = id ? win_by_rid(app, srv, id) : NULL;
		if (lr && lr->type != 'd')
			chatlog_set_str(&lr->topic, topic);
		if (w && w->type != 'd' && topic) {
			free(w->topic);
			w->topic = ui_sanitize(topic);
		}
	}
	json_free(j);
}

static Subscription *sub_by_name(Server *srv, const char *name, int want_dm)
{
	const char *bare = name[0] == '#' ? name + 1 : name;
	for (size_t i = 0; i < srv->nsubs; i++) {
		Subscription *s = &srv->subs[i];
		if ((s->type == 'd') == want_dm && str_casecmp(s->name, bare) == 0)
			return s;
	}
	return NULL;
}

static void set_fav(App *app, Window *w, int fav)
{
	w->fav = fav;
	for (size_t i = 0; i < w->srv->nsubs; i++)
		if (strcmp(w->srv->subs[i].rid, w->rid) == 0)
			w->srv->subs[i].fav = fav;
	LogRoom *r = chatlog_find(&w->srv->log, w->rid);
	if (r)
		r->fav = fav;
	app->dirty = 1;
}

static void sync_unread(App *app, Window *w, const Json *sub)
{
	const Json *unread = json_get(sub, "unread");
	if (!unread || unread->type != JSON_NUMBER)
		return;
	/* the server may count messages before they arrive here, those are not counted again */
	int n = (int)unread->num;
	w->unread_credit = n > w->unread ? n - w->unread : 0;
	w->unread = n;
	if (w->unread == 0 && !json_bool(json_get(sub, "alert"))) {
		w->activity = ACT_NONE;
		w->needs_read = 0;
	} else if (w->unread > 0 && w->activity < ACT_MSG) {
		w->activity = ACT_MSG;
	}
	if (json_num(json_get(sub, "userMentions"), 0) > 0)
		w->activity = ACT_HIGHLIGHT;
	app->dirty = 1;
}

static void on_stream(void *ctx, const char *coll, const char *event, const Json *args)
{
	Server *srv = ctx;
	App *app = srv->app;
	if (strcmp(coll, "stream-room-messages") == 0) {
		const Json *m = json_at(args, 0);
		const char *rid = json_get_str(m, "rid");
		if (!rid)
			return;
		Window *w = win_by_rid(app, srv, rid);
		if (!w) {
			load_subscriptions(app, srv, 0);
			w = win_by_rid(app, srv, rid);
			if (!w) {
				log_msg(srv, rid, m);
				return;
			}
		}
		add_message(app, w, m, 1);
	} else if (strcmp(coll, "stream-notify-user") == 0) {
		const char *slash = strrchr(event, '/');
		if (!slash)
			return;
		const char *action = json_str(json_at(args, 0));
		const Json *obj = json_at(args, 1);
		if (strcmp(slash, "/subscriptions-changed") == 0) {
			const char *rid = json_get_str(obj, "rid");
			Window *w = rid ? win_by_rid(app, srv, rid) : NULL;
			if (action && strcmp(action, "removed") != 0 && rid && !w && json_bool(json_get(obj, "open")))
				load_subscriptions(app, srv, 0);
			else if (w && json_get(obj, "f"))
				set_fav(app, w, json_bool(json_get(obj, "f")));
			if (w && w != current(app))
				sync_unread(app, w, obj);
		} else if (strcmp(slash, "/rooms-changed") == 0) {
			const char *id = json_get_str(obj, "_id");
			Window *w = id ? win_by_rid(app, srv, id) : NULL;
			const char *topic = json_get_str(obj, "topic");
			LogRoom *lr = id && topic ? chatlog_find(&srv->log, id) : NULL;
			if (lr && lr->type != 'd')
				chatlog_set_str(&lr->topic, topic);
			if (w && topic && (!w->topic || strcmp(w->topic, topic) != 0)) {
				free(w->topic);
				w->topic = ui_sanitize(topic);
				app->dirty = 1;
			}
		}
	}
}

static void on_status(void *ctx, int is_error, const char *text)
{
	srv_msg(ctx, is_error ? LINE_ERROR : LINE_INFO, "%s", text);
}

static unsigned history_page(Server *srv, const char *rid, long long end)
{
	Buf p;
	buf_init(&p);
	buf_puts(&p, "[");
	buf_json_str(&p, rid);
	if (end > 0)
		buf_printf(&p, ",{\"$date\":%lld}", end);
	else
		buf_puts(&p, ",null");
	buf_printf(&p, ",%d,null]", LOG_PAGE);
	unsigned id = rc_ddp_call(&srv->rc, "loadHistory", p.data);
	buf_free(&p);
	return id;
}

/* gap fill: one loadHistory at a time, paging back from now until the room's synced time is reached */
static void fill_step(Server *srv)
{
	ChatLog *log = &srv->log;
	if (!log->dir || log->fill_call || srv->rc.state != DDP_READY)
		return;
	for (; log->fill_next < log->nrooms; log->fill_next++, log->fill_end = 0, log->fill_page = 0) {
		LogRoom *r = &log->rooms[log->fill_next];
		if (r->filled)
			continue;
		if (chatlog_needs_fill(r)) {
			log->fill_call = history_page(srv, r->rid, log->fill_end);
			log->call_at = now_ms();
			log->fill_page++;
			return;
		}
		r->filled = 1;
		if (r->lm == 0 && r->synced == 0) {
			r->done = 1;
			r->synced = log->ready_at;
		}
	}
	chatlog_save(log);
	srv->app->dirty = 1;
}

static void fill_result(Server *srv, const Json *result, const char *error)
{
	App *app = srv->app;
	ChatLog *log = &srv->log;
	log->fill_call = 0;
	if (log->fill_next >= log->nrooms)
		return;
	int more = 0;
	if (error) {
		char name[128];
		srv_msg(srv, LINE_ERROR, "Could not fetch new messages of %s, retried after the next reconnect: %s",
			chatlog_room_label(&log->rooms[log->fill_next], name, sizeof(name)), error);
	} else {
		const Json *msgs = json_get(result, "messages");
		size_t n = json_len(msgs);
		log_batch(srv, log->rooms[log->fill_next].rid, msgs);
		LogRoom *r = &log->rooms[log->fill_next];
		Window *w = win_by_rid(app, srv, r->rid);
		if (w && w->history_loaded && n > 0)
			merge_history(app, w, msgs);
		long long oldest = n ? chatlog_ts(json_get(json_at(msgs, n - 1), "ts")) : 0;
		if (r->synced == 0) {
			if (n > 0)
				r->oldest = oldest;
			if (n < LOG_PAGE)
				r->done = 1;
		} else if (n >= LOG_PAGE && oldest > r->synced && (log->fill_end == 0 || oldest < log->fill_end)) {
			log->fill_end = oldest;
			more = 1;
		}
		if (!more) {
			r->synced = log->ready_at;
			r->filled = 1;
		}
	}
	if (!more) {
		log->fill_next++;
		log->fill_end = 0;
		log->fill_page = 0;
		log->fill_done++;
		chatlog_save(log);
	}
	app->dirty = 1;
	fill_step(srv);
}

static void log_start(Server *srv)
{
	ChatLog *log = &srv->log;
	if (!log->dir)
		return;
	log->ready_at = now_ms();
	log->fill_next = 0;
	log->fill_end = 0;
	log->fill_call = 0;
	log->fill_page = 0;
	log->fill_done = 0;
	log->back_call = 0;
	log->back_at = 0;
	log->back_delay = srv->app->backfill_delay;
	for (size_t i = 0; i < log->nrooms; i++)
		log->rooms[i].filled = 0;
	for (size_t i = 0; i < log->nfiles; i++)
		log->files[i].failed = 0;
	fill_step(srv);
}

/* rooms that were complete when the connection came up stayed complete through realtime until upto */
static void log_stop(Server *srv, long long upto)
{
	ChatLog *log = &srv->log;
	if (!log->dir)
		return;
	for (size_t i = 0; i < log->nrooms; i++) {
		LogRoom *r = &log->rooms[i];
		if (r->filled && upto > r->synced)
			r->synced = upto;
		r->filled = 0;
	}
	log->fill_call = 0;
	log->back_call = 0;
	log->fill_next = log->nrooms;
	chatlog_save(log);
}

static long backfill_room(const App *app, const ChatLog *log)
{
	long best = -1;
	for (size_t i = 0; i < log->nrooms; i++) {
		const LogRoom *r = &log->rooms[i];
		if (!chatlog_backfill_open(r, !app->backfill_all))
			continue;
		if (best < 0 || r->lm > log->rooms[best].lm)
			best = (long)i;
	}
	return best;
}

static int backfill_ready(const App *app, const Server *srv)
{
	const ChatLog *log = &srv->log;
	return app->backfill && log->dir && srv->rc.state == DDP_READY && !log->fill_call && log->fill_next >= log->nrooms &&
	       !log->back_call;
}

static void backfill_step(App *app, Server *srv)
{
	ChatLog *log = &srv->log;
	if (!backfill_ready(app, srv) || now_ms() < log->back_at)
		return;
	long i = backfill_room(app, log);
	if (i < 0)
		return;
	log->back_room = (size_t)i;
	log->back_call = history_page(srv, log->rooms[i].rid, log->rooms[i].oldest);
	log->call_at = now_ms();
}

static void backfill_result(Server *srv, const Json *result, const char *error);

/* a loadHistory that is never answered would hold up the gap fill or backfill until the next reconnect */
static void log_call_timeout(Server *srv)
{
	ChatLog *log = &srv->log;
	if ((!log->fill_call && !log->back_call) || now_ms() < log->call_at + LOG_CALL_TIMEOUT)
		return;
	char msg[64];
	snprintf(msg, sizeof(msg), "no answer within %ds", LOG_CALL_TIMEOUT / 1000);
	if (log->fill_call)
		fill_result(srv, NULL, msg);
	else
		backfill_result(srv, NULL, msg);
}

static void backfill_result(Server *srv, const Json *result, const char *error)
{
	App *app = srv->app;
	ChatLog *log = &srv->log;
	log->back_call = 0;
	if (log->back_room >= log->nrooms)
		return;
	if (error) {
		log->back_delay = log->back_delay * 2 < BACKFILL_MAX_DELAY ? log->back_delay * 2 : BACKFILL_MAX_DELAY;
		log->back_at = now_ms() + log->back_delay;
		char name[128];
		srv_msg(srv, LINE_ERROR, "History download of %s paused for %llds: %s",
			chatlog_room_label(&log->rooms[log->back_room], name, sizeof(name)), log->back_delay / 1000, error);
		return;
	}
	log->back_delay = app->backfill_delay;
	LogRoom *r = &log->rooms[log->back_room];
	const Json *msgs = json_get(result, "messages");
	size_t n = json_len(msgs);
	long long oldest = r->oldest;
	for (size_t i = 0; i < n; i++) {
		const Json *m = json_at(msgs, i);
		long long ts = chatlog_ts(json_get(m, "ts"));
		int before_join = !app->backfill_all && r->joined > 0 && ts > 0 && ts < r->joined;
		if (!before_join && chatlog_append(log, r, m, 1) > 0)
			r->count++;
		if (ts > 0 && ts < oldest)
			oldest = ts;
	}
	if (n < LOG_PAGE || oldest >= r->oldest)
		r->done = 1;
	r->oldest = oldest;
	chatlog_save(log);
	log->back_at = now_ms() + log->back_delay;
	app->dirty = 1;
}

static void on_ready(void *ctx)
{
	Server *srv = ctx;
	App *app = srv->app;
	srv->reconnect_delay = 0;
	srv_msg(srv, LINE_INFO, "Realtime connection established");
	if (srv->lost_at) {
		long long s = (now_ms() - srv->lost_at) / 1000;
		char dur[32];
		if (s < 60)
			snprintf(dur, sizeof(dur), "%llds", s);
		else if (s < 3600)
			snprintf(dur, sizeof(dur), "%lldm %llds", s / 60, s % 60);
		else
			snprintf(dur, sizeof(dur), "%lldh %lldm", s / 3600, s / 60 % 60);
		for (size_t i = 0; i < app->nwins; i++)
			if (app->wins[i]->srv == srv)
				app_info(app, app->wins[i], "Reconnected after %s offline", dur);
		srv->lost_at = 0;
	}
	int again = srv->ever_ready || srv->subs_stale;
	if (again)
		load_subscriptions(app, srv, 0);
	if (again || srv->log.dir)
		load_topics(app, srv);
	for (size_t i = 0; i < app->nwins; i++) {
		Window *w = app->wins[i];
		if (w->srv != srv)
			continue;
		w->older_done = 0;
		w->older_call = 0;
		if (again && w->history_loaded)
			load_history(app, w);
	}
	srv->ever_ready = 1;
	log_start(srv);
}

static void names_result(App *app, Window *w, const Json *result);

static void on_result(void *ctx, unsigned id, const Json *result, const char *error)
{
	Server *srv = ctx;
	App *app = srv->app;
	if (id && id == srv->log.fill_call) {
		fill_result(srv, result, error);
		return;
	}
	if (id && id == srv->log.back_call) {
		backfill_result(srv, result, error);
		return;
	}
	for (size_t i = 0; i < app->nwins; i++) {
		Window *w = app->wins[i];
		if (w->srv != srv || !id)
			continue;
		if (w->names_call == id) {
			w->names_call = 0;
			if (error)
				app_error(app, w, "Could not list users: %s", error);
			else
				names_result(app, w, result);
			return;
		}
		if (w->older_call == id) {
			w->older_call = 0;
			size_t had = w->nlines;
			if (error) {
				app_error(app, w, "Could not load older messages: %s", error);
			} else {
				log_batch(srv, w->rid, json_get(result, "messages"));
				merge_history(app, w, json_get(result, "messages"));
			}
			if (w->nlines == had)
				w->older_done = 1;
			return;
		}
		if (w->history_call != id)
			continue;
		w->history_call = 0;
		if (error)
			app_error(app, w, "Could not load history: %s", error);
		else {
			log_batch(srv, w->rid, json_get(result, "messages"));
			merge_history(app, w, json_get(result, "messages"));
		}
		return;
	}
}

static const RcHandlers handlers = { on_stream, on_status, on_ready, on_result };

int app_older_pending(const App *app)
{
	const Window *w = app->wins[app->cur];
	return w->want_older && w->rid && w->history_loaded && !w->older_done && !w->older_call && !w->history_call;
}

/* the page before the first line of the current window: from the local history, else from the server */
void app_load_older(App *app)
{
	Window *w = current(app);
	int pending = app_older_pending(app);
	w->want_older = 0;
	if (!pending)
		return;
	time_t first = 0;
	for (size_t i = 0; i < w->nlines && !first; i++)
		if (w->lines[i].msgid)
			first = w->lines[i].ts;
	long long before = first ? ((long long)first + 1) * 1000 : 1LL << 62;
	LogRoom *r = log_room(w->srv, w->rid);
	Json *a = r ? chatlog_read_before(&w->srv->log, r, before, LOG_PAGE) : NULL;
	size_t had = w->nlines;
	if (a)
		merge_history(app, w, a);
	json_free(a);
	if (w->nlines > had)
		return;
	if (w->srv->rc.state == DDP_READY)
		w->older_call = history_page(w->srv, w->rid, first ? before : 0);
	if (!w->older_call)
		w->older_done = 1;
}

static void schedule_reconnect(Server *srv)
{
	srv->reconnect_delay = srv->reconnect_delay ? srv->reconnect_delay * 2 : 2;
	if (srv->reconnect_delay > RECONNECT_MAX)
		srv->reconnect_delay = RECONNECT_MAX;
	srv->reconnect_at = now_ms() + srv->reconnect_delay * 1000LL;
	srv_msg(srv, LINE_INFO, "Reconnecting in %d seconds", srv->reconnect_delay);
}

static void connection_lost(Server *srv, const char *why)
{
	App *app = srv->app;
	for (size_t i = 0; i < app->nwins; i++)
		if (app->wins[i]->srv == srv)
			app->wins[i]->older_call = 0;
	log_stop(srv, srv->rc.last_recv - 5000);
	rc_ddp_disconnect(&srv->rc);
	srv_msg(srv, LINE_ERROR, "Realtime connection %s", why);
	if (srv->ever_ready && !srv->lost_at) {
		srv->lost_at = now_ms();
		for (size_t i = 0; i < app->nwins; i++)
			if (app->wins[i]->srv == srv)
				app_error(app, app->wins[i], "Connection to the server %s, reconnecting", why);
	}
	schedule_reconnect(srv);
	app->dirty = 1;
}

static void logged_in(Server *srv)
{
	Buf b;
	buf_init(&b);
	base_url(&srv->rc.url, &b);
	srv_msg(srv, LINE_INFO, "Logged in to %s as %s", b.data, srv->rc.username);
	buf_free(&b);
	chatlog_set_user(&srv->log, srv->rc.username);
	if (srv->password) {
		memset(srv->password, 0, strlen(srv->password));
		free(srv->password);
		srv->password = NULL;
	}
}

/* the login that failed at startup because the server could not be reached */
static int srv_login(Server *srv)
{
	App *app = srv->app;
	Err e;
	int r = rc_login(&srv->rc, srv->login_user, srv->password, e.err, sizeof(e.err));
	if (r == 0) {
		logged_in(srv);
		for (size_t i = 0; i < app->npreviews; i++)
			if (app->previews[i]->srv == srv && app->previews[i]->state == PREVIEW_FAILED)
				app->previews[i]->state = PREVIEW_PENDING;
		return 0;
	}
	if (r == RC_REFUSED) {
		srv_msg(srv, LINE_ERROR, "Login failed: %s", e.err);
		srv->reconnect_at = -1;
		return -1;
	}
	srv_msg(srv, LINE_ERROR, "Server not reachable: %s", e.err);
	schedule_reconnect(srv);
	return -1;
}

void app_ddp_tick(App *app)
{
	long long now = now_ms();
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		Rc *rc = &srv->rc;
		if (rc->state == DDP_OFFLINE)
			continue;
		if (rc->ping_sent && now - rc->ping_sent >= PING_TIMEOUT)
			connection_lost(srv, "stalled");
		else if (!rc->ping_sent && now - rc->last_recv >= PING_IDLE && rc_ddp_ping(rc) < 0)
			connection_lost(srv, "lost");
	}
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		if (srv->rc.state != DDP_OFFLINE || srv->reconnect_at < 0 || now_ms() < srv->reconnect_at)
			continue;
		Err e;
		app->dirty = 1;
		if (srv->rc.offline && srv_login(srv) < 0)
			continue;
		srv_msg(srv, LINE_INFO, "Connecting to realtime API");
		if (rc_ddp_connect(&srv->rc, e.err, sizeof(e.err)) < 0) {
			srv_msg(srv, LINE_ERROR, "Realtime connection failed: %s", e.err);
			schedule_reconnect(srv);
		}
	}
	for (size_t i = 0; i < app->nservers; i++) {
		log_call_timeout(app->servers[i]);
		backfill_step(app, app->servers[i]);
	}
	fetch_tick(app);
}

void app_ddp_readable(App *app, Server *srv)
{
	if (rc_ddp_process(&srv->rc, &handlers, srv) < 0)
		connection_lost(srv, "lost");
	app->dirty = 1;
}

long long app_next_timer(const App *app)
{
	long long next = -1;
	for (size_t i = 0; i < app->nservers; i++) {
		const Rc *rc = &app->servers[i]->rc;
		long long t;
		if (rc->state == DDP_OFFLINE)
			t = app->servers[i]->reconnect_at;
		else if (rc->ping_sent)
			t = rc->ping_sent + PING_TIMEOUT;
		else
			t = rc->last_recv + PING_IDLE;
		if (t >= 0 && (next < 0 || t < next))
			next = t;
		const Server *srv = app->servers[i];
		if (backfill_ready(app, srv) && backfill_room(app, &srv->log) >= 0 && (next < 0 || srv->log.back_at < next))
			next = srv->log.back_at;
		if (srv->log.fill_call || srv->log.back_call) {
			t = srv->log.call_at + LOG_CALL_TIMEOUT;
			if (next < 0 || t < next)
				next = t;
		}
	}
	long long f = fetch_timer(app);
	if (f >= 0 && (next < 0 || f < next))
		next = f;
	return next;
}

void app_init(App *app)
{
	app->servers = NULL;
	app->nservers = 0;
	app->status_srv = NULL;
	app->wins = NULL;
	app->nwins = 0;
	app->cur = 0;
	memset(&app->input, 0, sizeof(app->input));
	app->quit = 0;
	app->dirty = 1;
	app->show_usernames = 0;
	app->comp = NULL;
	app->comp_names = NULL;
	app->ncomp = 0;
	app->goto_active = 0;
	app->goto_text[0] = '\0';
	app->goto_match = -1;
	app->goto_list = NULL;
	app->goto_n = 0;
	app->goto_idx = 0;
	app->sel_id = NULL;
	app->reply_tmid = NULL;
	app->reply_to = NULL;
	app->react_active = 0;
	app->react_list = NULL;
	app->react_n = 0;
	app->scroll_mode = 0;
	app->search_active = 0;
	app->search_text[0] = '\0';
	app->search_hit = 0;
	app->search_reveal = 0;
	app->search_failed = 0;
	app->comp_mode = 0;
	app->pasting = 0;
	buf_init(&app->paste);
	app->upload_paths = NULL;
	app->upload_n = 0;
	app->gfx = GFX_NONE;
	app->downloads = NULL;
	app->view_active = 0;
	app->view_dirty = 0;
	app->view_idx = 0;
	app->view_name = NULL;
	buf_init(&app->view_data);
	app->view_w = 0;
	app->view_h = 0;
	app->preview_rows = 0;
	app->sidebar = 0;
	app->sidebar_width = SIDEBAR_WIDTH;
	app->side_focus = 0;
	app->side_temp = 0;
	app->side_filtering = 0;
	app->side_filter[0] = '\0';
	app->side_kind = SIDE_ALL;
	app->side_cursor = 0;
	app->previews = NULL;
	app->npreviews = 0;
	app->preview_ids = 0;
	app->preview_frame = 0;
	app->preview_flush = 0;
	app->backfill = 0;
	app->backfill_all = 0;
	app->backfill_delay = 10000;
	memset(&app->fetch, 0, sizeof(app->fetch));
	app->fetch.fd = -1;
	buf_init(&app->fetch.msg);
	Window *st = win_new(app, NULL, NULL, "(status)", 0);
	st->history_loaded = 1;
}

void app_free(App *app)
{
	fetch_stop(app);
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		if (srv->rc.state == DDP_READY)
			log_stop(srv, now_ms());
		else
			chatlog_save(&srv->log);
		chatlog_free(&srv->log);
	}
	for (size_t i = 0; i < app->nwins; i++)
		win_free(app->wins[i]);
	free(app->wins);
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		free_subs(srv);
		for (size_t k = 0; k < srv->ntctx; k++) {
			free(srv->tctx_id[k]);
			free(srv->tctx_text[k]);
		}
		free(srv->tctx_id);
		free(srv->tctx_text);
		for (size_t k = 0; k < srv->nhl_words; k++)
			free(srv->hl_words[k]);
		free(srv->hl_words);
		rc_free(&srv->rc);
		if (srv->password)
			memset(srv->password, 0, strlen(srv->password));
		free(srv->password);
		free(srv->login_user);
		free(srv->down_err);
		free(srv->name);
		free(srv);
	}
	free(app->servers);
	app_tab_reset(app);
	free(app->goto_list);
	free(app->sel_id);
	free(app->reply_tmid);
	free(app->reply_to);
	free(app->react_list);
	upload_cancel(app);
	buf_free(&app->paste);
	view_free(app);
	for (size_t i = 0; i < app->npreviews; i++)
		preview_free(app->previews[i]);
	free(app->previews);
	free(app->downloads);
	for (int i = 0; i < app->input.nhistory; i++)
		free(app->input.history[i]);
}

Server *app_add_server(App *app, const char *name, const Rc *rc)
{
	Server *srv = xcalloc(1, sizeof(*srv));
	srv->app = app;
	srv->name = xstrdup(name);
	srv->rc = *rc;
	srv->tctx_budget = -1;
	app->servers = xrealloc(app->servers, (app->nservers + 1) * sizeof(*app->servers));
	app->servers[app->nservers++] = srv;
	if (!app->status_srv)
		app->status_srv = srv;
	return srv;
}

void app_add_highlight(Server *srv, const char *word)
{
	for (size_t i = 0; i < srv->nhl_words; i++)
		if (str_casecmp(srv->hl_words[i], word) == 0)
			return;
	srv->hl_words = xrealloc(srv->hl_words, (srv->nhl_words + 1) * sizeof(*srv->hl_words));
	srv->hl_words[srv->nhl_words++] = xstrdup(word);
}

void app_start(App *app)
{
	Buf b;
	buf_init(&b);
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		if (i)
			buf_puts(&b, ", ");
		base_url(&srv->rc.url, &b);
	}
	free(app->wins[0]->topic);
	app->wins[0]->topic = xstrdup(b.data ? b.data : "");
	buf_free(&b);
	app_info(app, NULL, "Type /help for a list of commands, Ctrl+G or Ctrl+N/P to switch windows");
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		if (srv->rc.offline) {
			buf_init(&b);
			base_url(&srv->rc.url, &b);
			srv_msg(srv, LINE_ERROR, "Server %s not reachable: %s", b.data, srv->down_err ? srv->down_err : "?");
			buf_free(&b);
			size_t before = app->nwins;
			if (srv->log.dir)
				subs_from_log(app, srv);
			srv_msg(srv, LINE_INFO, "%zu windows from the local history, connecting in the background", app->nwins - before);
			srv->lost_at = now_ms();
			for (size_t k = before; k < app->nwins; k++)
				app_error(app, app->wins[k], "Server not reachable, showing the local history");
			schedule_reconnect(srv);
			continue;
		}
		logged_in(srv);
		size_t before = app->nwins;
		if (load_subscriptions(app, srv, 1) == 0) {
			load_topics(app, srv);
			srv_msg(srv, LINE_INFO, "%zu rooms, %zu windows open", srv->nsubs, app->nwins - before);
		} else {
			if (srv->log.dir)
				subs_from_log(app, srv);
			srv->subs_stale = 1;
			srv_msg(srv, LINE_INFO, "%zu windows from the local history, loading the rooms again when connected",
				app->nwins - before);
		}
	}
	app_ddp_tick(app);
}

static int send_text(App *app, Window *w, const char *text)
{
	if (!w->rid) {
		app_error(app, w, "Not in a room, use /join or /query, or switch windows with Ctrl+G");
		return -1;
	}
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"message\":{\"rid\":");
	buf_json_str(&body, w->rid);
	buf_puts(&body, ",\"msg\":");
	buf_json_str(&body, text);
	int reply = app->reply_tmid && w == current(app);
	if (reply) {
		buf_puts(&body, ",\"tmid\":");
		buf_json_str(&body, app->reply_tmid);
	}
	buf_puts(&body, "}}");
	Err e;
	Json *j = rc_post(&w->srv->rc, "/api/v1/chat.sendMessage", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j) {
		app_error(app, w, "Message not sent: %s", e.err);
		return -1;
	}
	const Json *m = json_get(j, "message");
	if (m)
		add_message(app, w, m, 0);
	json_free(j);
	if (reply)
		app_reply_cancel(app);
	return 0;
}

static int read_whole(const char *path, Buf *b, char *err, size_t errlen)
{
	struct stat st;
	if (stat(path, &st) < 0 || !S_ISREG(st.st_mode)) {
		snprintf(err, errlen, "no such file");
		return -1;
	}
	if (st.st_size > UPLOAD_MAX) {
		snprintf(err, errlen, "larger than %ld MB", UPLOAD_MAX / 1024 / 1024);
		return -1;
	}
	FILE *f = fopen(path, "rb");
	if (!f) {
		snprintf(err, errlen, "cannot open it");
		return -1;
	}
	char tmp[65536];
	size_t n;
	while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0 && b->len <= UPLOAD_MAX)
		buf_append(b, tmp, n);
	int bad = ferror(f) || b->len > UPLOAD_MAX;
	fclose(f);
	if (bad) {
		snprintf(err, errlen, "cannot read it");
		return -1;
	}
	return 0;
}

static void upload_files(App *app, Window *w, char **paths, size_t n, const char *desc)
{
	if (!w->rid) {
		app_error(app, w, "Not in a room, use /join or /query, or switch windows with Ctrl+G");
		return;
	}
	int reply = app->reply_tmid && w == current(app);
	for (size_t i = 0; i < n; i++) {
		const char *name = path_base(paths[i]);
		char *shown = ui_sanitize(name);
		Buf data;
		buf_init(&data);
		Err e;
		if (read_whole(paths[i], &data, e.err, sizeof(e.err)) < 0) {
			app_error(app, w, "Cannot upload %s: %s", shown, e.err);
			buf_free(&data);
			free(shown);
			continue;
		}
		if (data.len >= 1024 * 1024)
			app_info(app, w, "Uploading %s (%.1f MB)...", shown, data.len / 1048576.0);
		else
			app_info(app, w, "Uploading %s (%zu kB)...", shown, (data.len + 1023) / 1024);
		ui_draw(app);
		RcFile f = { name, mime_type(name), data.data ? data.data : "", data.len };
		Json *j = rc_upload(&w->srv->rc, w->rid, &f, i == 0 ? desc : NULL, reply ? app->reply_tmid : NULL,
				    e.err, sizeof(e.err));
		buf_free(&data);
		if (!j) {
			app_error(app, w, "Upload of %s failed: %s", shown, e.err);
		} else {
			const Json *m = json_get(j, "message");
			if (m)
				add_message(app, w, m, 0);
		}
		json_free(j);
		free(shown);
	}
	if (reply)
		app_reply_cancel(app);
	app->dirty = 1;
}

void app_upload_answer(App *app, int yes)
{
	char **paths = app->upload_paths;
	size_t n = app->upload_n;
	app->upload_paths = NULL;
	app->upload_n = 0;
	if (yes)
		upload_files(app, current(app), paths, n, NULL);
	path_list_free(paths, n);
	app->dirty = 1;
}

static int is_upload_cmd(const char *s)
{
	return strncasecmp_ascii(s, "/upload", 7) == 0 && (s[7] == ' ' || s[7] == '\0');
}

static void input_insert(Input *in, const char *s, size_t n)
{
	if (in->len + n >= INPUT_MAX) {
		n = INPUT_MAX - 1 - in->len;
		while (n > 0 && ((unsigned char)s[n] & 0xc0) == 0x80)
			n--;
	}
	memmove(in->text + in->cur + n, in->text + in->cur, in->len - in->cur);
	memcpy(in->text + in->cur, s, n);
	in->len += n;
	in->cur += n;
	in->text[in->len] = '\0';
}

void app_paste(App *app, const char *text)
{
	Input *in = &app->input;
	char **paths;
	size_t n = path_files(text, &paths);
	Buf b;
	buf_init(&b);
	if (n > 0 && is_upload_cmd(in->text)) {
		if (in->cur > 0 && in->text[in->cur - 1] != ' ')
			buf_putc(&b, ' ');
		for (size_t i = 0; i < n; i++) {
			path_escape(&b, paths[i]);
			buf_putc(&b, ' ');
		}
		path_list_free(paths, n);
	} else if (n > 0) {
		if (!current(app)->rid) {
			app_error(app, current(app), "Not in a room, switch to one to upload files");
			path_list_free(paths, n);
		} else {
			upload_cancel(app);
			app->upload_paths = paths;
			app->upload_n = n;
		}
	} else {
		for (const char *p = text; *p; p++) {
			if (*p == '\r' && p[1] == '\n')
				continue;
			if (*p == '\r' || *p == '\n')
				buf_putc(&b, '\n');
			else if (*p == '\t')
				buf_putc(&b, ' ');
			else if ((unsigned char)*p >= 0x20 && *p != 0x7f)
				buf_putc(&b, *p);
		}
		while (b.len > 0 && b.data[b.len - 1] == '\n')
			b.len--;
	}
	if (b.len > 0)
		input_insert(in, b.data, b.len);
	buf_free(&b);
	app->dirty = 1;
}

static void cmd_upload(App *app, const char *arg)
{
	char **paths = NULL;
	size_t n = 0;
	const char *p = arg;
	char *tok;
	for (;;) {
		const char *q = path_token(p, &tok);
		if (!q)
			break;
		struct stat st;
		if (stat(tok, &st) < 0 || !S_ISREG(st.st_mode)) {
			if (n == 0) {
				char *shown = ui_sanitize(tok);
				app_error(app, current(app), "No such file: %s", shown);
				free(shown);
			}
			free(tok);
			break;
		}
		paths = xrealloc(paths, (n + 1) * sizeof(*paths));
		paths[n++] = tok;
		p = q;
	}
	if (n == 0 && !*arg)
		app_error(app, current(app), "Usage: /upload file... [description], Tab completes paths");
	while (*p == ' ')
		p++;
	if (n > 0)
		upload_files(app, current(app), paths, n, p);
	path_list_free(paths, n);
}

static void post_room_action(App *app, Window *w, const char *action, const char *extra_key, const char *extra_val)
{
	const char *ep = history_endpoint(w->type);
	if (!ep) {
		app_error(app, w, "Not supported for this window");
		return;
	}
	char path[128];
	snprintf(path, sizeof(path), "/api/v1/%s.%s", ep, action);
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"roomId\":");
	buf_json_str(&body, w->rid);
	if (extra_key) {
		buf_printf(&body, ",\"%s\":", extra_key);
		buf_json_str(&body, extra_val);
	}
	buf_puts(&body, "}");
	Err e;
	Json *j = rc_post(&w->srv->rc, path, body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j) {
		app_error(app, w, "%s", e.err);
		return;
	}
	json_free(j);
	if (strcmp(action, "leave") == 0 || strcmp(action, "close") == 0)
		win_remove(app, w);
}

static Window *query_window(App *app, Server *srv, const char *user)
{
	const char *bare = user[0] == '@' ? user + 1 : user;
	Window *w = win_by_name(app, srv, bare);
	if (w && w->type == 'd')
		return w;
	Subscription *s = sub_by_name(srv, bare, 1);
	if (s)
		return open_window(app, srv, s->rid, s->name, 'd');
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"username\":");
	buf_json_str(&body, bare);
	buf_puts(&body, "}");
	Err e;
	Json *j = rc_post(&srv->rc, "/api/v1/im.create", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j) {
		app_error(app, NULL, "Could not open conversation with %s: %s", bare, e.err);
		return NULL;
	}
	const char *rid = json_str(json_path(j, "room._id"));
	if (!rid)
		rid = json_str(json_path(j, "room.rid"));
	w = rid ? open_window(app, srv, rid, bare, 'd') : NULL;
	json_free(j);
	if (w)
		load_subscriptions(app, srv, 0);
	return w;
}

static void cmd_join(App *app, const char *arg)
{
	Server *srv = cur_srv(app);
	if (!*arg) {
		app_error(app, current(app), "Usage: /join #channel");
		return;
	}
	Window *w = win_by_name(app, srv, arg);
	if (w && w->type != 'd') {
		app_switch(app, win_index(app, w));
		return;
	}
	Subscription *s = sub_by_name(srv, arg, 0);
	if (s) {
		w = open_window(app, srv, s->rid, s->name, s->type);
		app_switch(app, win_index(app, w));
		return;
	}
	const char *bare = arg[0] == '#' ? arg + 1 : arg;
	Buf path;
	buf_init(&path);
	buf_puts(&path, "/api/v1/channels.info?roomName=");
	url_encode(&path, bare);
	Err e;
	Json *info = rc_get(&srv->rc, path.data, e.err, sizeof(e.err));
	buf_free(&path);
	if (!info) {
		app_error(app, current(app), "Cannot join %s: %s", arg, e.err);
		return;
	}
	const char *rid = json_str(json_path(info, "channel._id"));
	const char *name = json_str(json_path(info, "channel.name"));
	const char *topic = json_str(json_path(info, "channel.topic"));
	if (!rid) {
		app_error(app, current(app), "Cannot join %s: no such channel", arg);
		json_free(info);
		return;
	}
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"roomId\":");
	buf_json_str(&body, rid);
	buf_puts(&body, "}");
	Json *j = rc_post(&srv->rc, "/api/v1/channels.join", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j) {
		app_error(app, current(app), "Cannot join %s: %s", arg, e.err);
		json_free(info);
		return;
	}
	json_free(j);
	w = open_window(app, srv, rid, name ? name : bare, 'c');
	if (topic) {
		free(w->topic);
		w->topic = ui_sanitize(topic);
	}
	json_free(info);
	app_switch(app, win_index(app, w));
	load_subscriptions(app, srv, 0);
}

static void cmd_create(App *app, const char *arg)
{
	Server *srv = cur_srv(app);
	int priv = 0;
	if (strncmp(arg, "-p", 2) == 0 && (arg[2] == ' ' || !arg[2])) {
		priv = 1;
		arg += 2;
		while (*arg == ' ')
			arg++;
	}
	if (*arg == '#')
		arg++;
	size_t n = strcspn(arg, " ");
	if (n == 0) {
		app_error(app, current(app), "Usage: /create [-p] #channel [user...]");
		return;
	}
	char *name = xstrndup(arg, n);
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"name\":");
	buf_json_str(&body, name);
	buf_puts(&body, ",\"members\":[");
	int first = 1;
	for (const char *p = arg + n; *p;) {
		while (*p == ' ')
			p++;
		if (*p == '@')
			p++;
		size_t m = strcspn(p, " ");
		if (m == 0)
			continue;
		char *user = xstrndup(p, m);
		if (!first)
			buf_putc(&body, ',');
		buf_json_str(&body, user);
		free(user);
		first = 0;
		p += m;
	}
	buf_puts(&body, "]}");
	Err e;
	Json *j = rc_post(&srv->rc, priv ? "/api/v1/groups.create" : "/api/v1/channels.create", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j) {
		app_error(app, current(app), "Cannot create #%s: %s", name, e.err);
		free(name);
		return;
	}
	const Json *room = json_get(j, priv ? "group" : "channel");
	const char *rid = json_get_str(room, "_id");
	const char *rname = json_get_str(room, "name");
	if (rid) {
		Window *w = open_window(app, srv, rid, rname ? rname : name, priv ? 'p' : 'c');
		app_switch(app, win_index(app, w));
		load_subscriptions(app, srv, 0);
	} else {
		app_error(app, current(app), "Created #%s, but the server sent no room id", name);
	}
	json_free(j);
	free(name);
}

static Window *target_window(App *app, const char *arg)
{
	if (!*arg)
		return current(app);
	Window *w = win_by_name(app, cur_srv(app), arg);
	if (!w)
		app_error(app, current(app), "No window named %s", arg);
	return w;
}

static void cmd_part(App *app, const char *arg, const char *action)
{
	Window *w = target_window(app, arg);
	if (!w)
		return;
	if (!w->rid) {
		app_error(app, w, "Cannot %s the status window", action);
		return;
	}
	if (w->type == 'd' && strcmp(action, "leave") == 0)
		action = "close";
	post_room_action(app, w, action, NULL, NULL);
}

static void cmd_query(App *app, const char *arg)
{
	char user[256];
	const char *rest = "";
	size_t n = strcspn(arg, " ");
	if (n == 0 || n >= sizeof(user)) {
		app_error(app, current(app), "Usage: /query user [message]");
		return;
	}
	memcpy(user, arg, n);
	user[n] = '\0';
	if (arg[n])
		rest = arg + n + 1;
	Window *w = query_window(app, cur_srv(app), user);
	if (!w)
		return;
	app_switch(app, win_index(app, w));
	if (*rest)
		send_text(app, w, rest);
}

static void cmd_msg(App *app, const char *arg)
{
	char target[256];
	size_t n = strcspn(arg, " ");
	if (n == 0 || n >= sizeof(target) || !arg[n] || !arg[n + 1]) {
		app_error(app, current(app), "Usage: /msg #channel|user message");
		return;
	}
	memcpy(target, arg, n);
	target[n] = '\0';
	Server *srv = cur_srv(app);
	Window *w = target[0] == '#' ? win_by_name(app, srv, target) : query_window(app, srv, target);
	if (!w) {
		app_error(app, current(app), "No window for %s, use /join first", target);
		return;
	}
	send_text(app, w, arg + n + 1);
}

static void cmd_me(App *app, const char *arg)
{
	Window *w = current(app);
	if (!w->rid) {
		app_error(app, w, "Not in a room");
		return;
	}
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"command\":\"me\",\"roomId\":");
	buf_json_str(&body, w->rid);
	buf_puts(&body, ",\"params\":");
	buf_json_str(&body, arg);
	buf_puts(&body, "}");
	Err e;
	Json *j = rc_post(&w->srv->rc, "/api/v1/commands.run", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j)
		app_error(app, w, "%s", e.err);
	json_free(j);
}

static void cmd_window(App *app, const char *arg)
{
	if (strcmp(arg, "next") == 0 || strcmp(arg, "n") == 0) {
		app_switch(app, (app->cur + 1) % app->nwins);
	} else if (strcmp(arg, "prev") == 0 || strcmp(arg, "p") == 0) {
		app_switch(app, (app->cur + app->nwins - 1) % app->nwins);
	} else if (!*arg || strcmp(arg, "list") == 0) {
		for (size_t i = 0; i < app->nwins; i++) {
			Window *w = app->wins[i];
			const char *tag = app->nservers > 1 && w->srv ? w->srv->name : "";
			const char *sep = *tag ? "/" : "";
			if (w->label)
				app_info(app, current(app), "%3zu %s%s%s (%s)", i + 1, tag, sep, w->label, w->name);
			else
				app_info(app, current(app), "%3zu %s%s%s", i + 1, tag, sep, w->name);
		}
	} else if (isdigit((unsigned char)arg[0])) {
		long n = strtol(arg, NULL, 10);
		if (n < 1 || (size_t)n > app->nwins)
			app_error(app, current(app), "No such window: %ld", n);
		else
			app_switch(app, (size_t)n - 1);
	} else {
		Window *w = target_window(app, arg);
		if (w)
			app_switch(app, win_index(app, w));
	}
}

static void cmd_list(App *app, const char *arg)
{
	Err e;
	Json *j = rc_get(&cur_srv(app)->rc, "/api/v1/channels.list?count=500&sort=%7B%22name%22%3A1%7D", e.err, sizeof(e.err));
	if (!j) {
		app_error(app, current(app), "%s", e.err);
		return;
	}
	const Json *chans = json_get(j, "channels");
	size_t shown = 0;
	for (size_t i = 0; i < json_len(chans); i++) {
		const Json *c = json_at(chans, i);
		const char *name = json_get_str(c, "name");
		const char *topic = json_get_str(c, "topic");
		if (!name || (*arg && !strstr(name, arg)))
			continue;
		app_info(app, current(app), "#%-24s %5d  %s", name, (int)json_num(json_get(c, "usersCount"), 0),
			 topic ? topic : "");
		shown++;
	}
	app_info(app, current(app), "End of channel list (%zu of %d)", shown, (int)json_num(json_get(j, "total"), 0));
	json_free(j);
}

#define NAMES_PAGE 100
#define NAMES_MAX_PAGES 50

static size_t names_append(App *app, Buf *out, const Json *users)
{
	size_t n = 0;
	for (size_t i = 0; i < json_len(users); i++) {
		const char *u = json_get_str(json_at(users, i), "username");
		const char *name = json_get_str(json_at(users, i), "name");
		const char *st = json_get_str(json_at(users, i), "status");
		if (!u)
			continue;
		buf_printf(out, "[%s%s", st && strcmp(st, "online") == 0 ? "+" : " ", u);
		if (!app->show_usernames && name && *name && strcmp(name, u) != 0)
			buf_printf(out, " (%s)", name);
		buf_puts(out, "] ");
		n++;
	}
	return n;
}

static void names_show(App *app, Window *w, const Buf *list, size_t n, int total)
{
	Buf out;
	buf_init(&out);
	buf_printf(&out, "Users in %s (%d): %s", w->name, total > (int)n ? total : (int)n, list->data ? list->data : "");
	add_raw(app, w, LINE_INFO, out.data);
	buf_free(&out);
}

static void names_result(App *app, Window *w, const Json *result)
{
	const Json *users = json_get(result, "records");
	Buf list;
	buf_init(&list);
	size_t n = names_append(app, &list, users);
	names_show(app, w, &list, n, (int)json_num(json_get(result, "total"), (double)n));
	buf_free(&list);
}

static void names_rest(App *app, Window *w, const char *ep)
{
	Buf list;
	buf_init(&list);
	size_t n = 0;
	int total = 0;
	for (int page = 0; page < NAMES_MAX_PAGES; page++) {
		Buf path;
		buf_init(&path);
		buf_printf(&path, "/api/v1/%s.members?count=%d&offset=%zu&roomId=", ep, NAMES_PAGE, n);
		url_encode(&path, w->rid);
		Err e;
		Json *j = rc_get(&w->srv->rc, path.data, e.err, sizeof(e.err));
		buf_free(&path);
		if (!j) {
			app_error(app, w, "%s", e.err);
			buf_free(&list);
			return;
		}
		const Json *members = json_get(j, "members");
		size_t got = json_len(members);
		n += names_append(app, &list, members);
		total = (int)json_num(json_get(j, "total"), (double)n);
		json_free(j);
		if (got == 0 || n >= (size_t)total)
			break;
	}
	names_show(app, w, &list, n, total);
	buf_free(&list);
}

static void cmd_names(App *app)
{
	Window *w = current(app);
	const char *ep = history_endpoint(w->type);
	if (!w->rid || !ep) {
		app_error(app, w, "Not in a room");
		return;
	}
	Buf params;
	buf_init(&params);
	buf_puts(&params, "[");
	buf_json_str(&params, w->rid);
	buf_puts(&params, ",true,{\"limit\":0,\"skip\":0},\"\"]");
	w->names_call = rc_ddp_call(&w->srv->rc, "getUsersOfRoom", params.data);
	buf_free(&params);
	if (!w->names_call)
		names_rest(app, w, ep);
}

static void whois_time(App *app, Window *w, const char *label, const char *iso)
{
	time_t t = parse_iso8601(iso);
	if (!t)
		return;
	char s[32];
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(s, sizeof(s), "%Y-%m-%d %H:%M", &tm);
	app_info(app, w, " %-11s: %s", label, s);
}

static void cmd_whois(App *app, const char *arg)
{
	Window *w = current(app);
	if (*arg == '@')
		arg++;
	if (!*arg) {
		if (w->type == 'd' && w->name)
			arg = w->name;
		else {
			app_error(app, w, "Usage: /whois user");
			return;
		}
	}
	Buf path;
	buf_init(&path);
	buf_puts(&path, "/api/v1/users.info?username=");
	url_encode(&path, arg);
	Err e;
	Json *j = rc_get(&cur_srv(app)->rc, path.data, e.err, sizeof(e.err));
	buf_free(&path);
	if (!j) {
		app_error(app, w, "%s: %s", arg, e.err);
		return;
	}
	const Json *u = json_get(j, "user");
	const char *user = json_get_str(u, "username");
	const char *name = json_get_str(u, "name");
	app_info(app, w, "%s [%s]", user ? user : arg, name ? name : "");
	const char *nick = json_get_str(u, "nickname");
	if (nick && *nick)
		app_info(app, w, " %-11s: %s", "nickname", nick);
	const char *st = json_get_str(u, "status");
	const char *st_text = json_get_str(u, "statusText");
	const Json *active = json_get(u, "active");
	if (active && !json_bool(active))
		app_info(app, w, " %-11s: deactivated", "status");
	else if (st)
		app_info(app, w, " %-11s: %s%s%s%s", "status", st, st_text && *st_text ? " (" : "",
			 st_text && *st_text ? st_text : "", st_text && *st_text ? ")" : "");
	const char *bio = json_get_str(u, "bio");
	if (bio && *bio)
		app_info(app, w, " %-11s: %s", "bio", bio);
	const Json *roles = json_get(u, "roles");
	if (json_len(roles)) {
		Buf r;
		buf_init(&r);
		for (size_t i = 0; i < json_len(roles); i++)
			buf_printf(&r, "%s%s", i ? ", " : "", json_str(json_at(roles, i)) ? json_str(json_at(roles, i)) : "?");
		app_info(app, w, " %-11s: %s", "roles", r.data);
		buf_free(&r);
	}
	const Json *off = json_get(u, "utcOffset");
	if (off) {
		double h = json_num(off, 0);
		time_t t = time(NULL) + (time_t)(h * 3600);
		struct tm tm;
		char s[32];
		gmtime_r(&t, &tm);
		strftime(s, sizeof(s), "%a %H:%M", &tm);
		app_info(app, w, " %-11s: %s (UTC%+g)", "local time", s, h);
	}
	whois_time(app, w, "last login", json_get_str(u, "lastLogin"));
	whois_time(app, w, "created", json_get_str(u, "createdAt"));
	app_info(app, w, "End of WHOIS");
	json_free(j);
}

static void cmd_topic(App *app, const char *arg)
{
	Window *w = current(app);
	if (!*arg) {
		app_info(app, w, "Topic for %s: %s", w->name, w->topic ? w->topic : "(none)");
		return;
	}
	if (!w->rid || w->type == 'd') {
		app_error(app, w, "Cannot set a topic here");
		return;
	}
	post_room_action(app, w, "setTopic", "topic", arg);
}

static void cmd_clear(App *app)
{
	Window *w = current(app);
	for (size_t i = 0; i < w->nlines; i++)
		line_free(&w->lines[i]);
	w->nlines = 0;
	w->scroll = 0;
	app->dirty = 1;
}

static void cmd_theme(App *app, const char *arg)
{
	if (*arg) {
		if (ui_set_theme(arg) < 0) {
			app_error(app, current(app), "Unknown theme: %s", arg);
			return;
		}
		/* rows under inline previews are skipped while the previews stay, they would keep the old background */
		ui_redraw_all();
		app_info(app, current(app), "Theme set to %s, add \"theme = %s\" to the config file to keep it",
			 ui_theme_name(), ui_theme_name());
		return;
	}
	Buf b;
	buf_init(&b);
	for (size_t i = 0; ui_theme_at(i); i++)
		buf_printf(&b, "%s%s", i ? ", " : "", ui_theme_at(i));
	app_info(app, current(app), "Current theme: %s. Available: %s, or random", ui_theme_name(), b.data);
	buf_free(&b);
}

static const char *state_name(DdpState st)
{
	switch (st) {
	case DDP_READY: return "connected";
	case DDP_CONNECTING: return "connecting";
	case DDP_LOGGING_IN: return "logging in";
	default: return "offline";
	}
}

static void cmd_server(App *app, const char *arg)
{
	if (!*arg) {
		for (size_t i = 0; i < app->nservers; i++) {
			Server *srv = app->servers[i];
			Buf b;
			buf_init(&b);
			base_url(&srv->rc.url, &b);
			app_info(app, current(app), "%s %-12s %s as %s, %s", srv == app->status_srv ? "*" : " ", srv->name, b.data,
				 srv->rc.username ? srv->rc.username : "?", state_name(srv->rc.state));
			buf_free(&b);
		}
		return;
	}
	for (size_t i = 0; i < app->nservers; i++) {
		if (str_casecmp(app->servers[i]->name, arg) == 0) {
			app->status_srv = app->servers[i];
			app_info(app, current(app), "Commands in the status window now go to %s", app->status_srv->name);
			return;
		}
	}
	app_error(app, current(app), "No server named %s, /server lists them", arg);
}

static long long stat_num(const Json *j, const char *key)
{
	return (long long)json_num(json_get(j, key), 0);
}

/* keys is a NULL terminated list of key, label pairs, absent keys are skipped */
static void stat_line(App *app, Window *w, const char *label, const Json *j, const char *total, const char *total_label,
		      const char **keys)
{
	Buf b;
	buf_init(&b);
	for (size_t i = 0; keys[i]; i += 2)
		if (json_get(j, keys[i]))
			buf_printf(&b, "%s%lld %s", b.len ? ", " : "", stat_num(j, keys[i]), keys[i + 1]);
	if (total && json_get(j, total))
		app_info(app, w, " %-12s: %lld%s%s%s%s%s", label, stat_num(j, total), total_label ? " " : "",
			 total_label ? total_label : "", b.len ? " (" : "", b.len ? b.data : "", b.len ? ")" : "");
	else if (b.len)
		app_info(app, w, " %-12s: %s", label, b.data);
	buf_free(&b);
}

/* installedAt is when the uniqueID setting was created, which can be much later than the first message */
static long long first_activity(Server *srv, const Json *j)
{
	long long first = chatlog_ts(json_get(j, "installedAt"));
	const char *rid = "GENERAL";
	for (size_t i = 0; i < srv->nsubs; i++)
		if (srv->subs[i].type == 'c' && srv->subs[i].name && strcmp(srv->subs[i].name, "general") == 0)
			rid = srv->subs[i].rid;
	Buf path;
	buf_init(&path);
	buf_puts(&path, "/api/v1/channels.messages?count=1&sort=");
	url_encode(&path, "{\"ts\":1}");
	buf_puts(&path, "&roomId=");
	url_encode(&path, rid);
	Err e;
	Json *m = rc_get(&srv->rc, path.data, e.err, sizeof(e.err));
	buf_free(&path);
	long long t = chatlog_ts(json_get(json_at(json_get(m, "messages"), 0), "ts"));
	json_free(m);
	if (t > 0 && (!first || t < first))
		first = t;
	for (size_t i = 0; i < srv->log.nrooms; i++) {
		t = srv->log.rooms[i].oldest;
		if (t > 0 && (!first || t < first))
			first = t;
	}
	return first;
}

static void stats_full(App *app, Window *w, Server *srv, const Json *j)
{
	stat_line(app, w, "users", j, "totalUsers", NULL,
		  (const char *[]){"onlineUsers", "online", "awayUsers", "away", "busyUsers", "busy", "offlineUsers",
				   "offline", NULL});
	static const char *acc[] = {"activeUsers", "active", "nonActiveUsers", "deactivated", "activeGuests", "guests",
				    "appUsers", "apps", NULL};
	Buf a;
	buf_init(&a);
	long long rest = stat_num(j, "totalUsers");
	for (size_t i = 0; acc[i]; i += 2) {
		if (!json_get(j, acc[i]))
			continue;
		buf_printf(&a, "%s%lld %s", a.len ? ", " : "", stat_num(j, acc[i]), acc[i + 1]);
		rest -= stat_num(j, acc[i]);
	}
	/* the counts above leave out bot accounts such as rocket.cat */
	if (a.len && json_get(j, "totalUsers") && rest > 0)
		buf_printf(&a, ", %lld other", rest);
	if (a.len)
		app_info(app, w, " %-12s: %s", "accounts", a.data);
	buf_free(&a);
	stat_line(app, w, "rooms", j, "totalRooms", NULL,
		  (const char *[]){"totalChannels", "channels", "totalPrivateGroups", "private groups", "totalDirect",
				   "direct messages", "totalDiscussions", "discussions", NULL});
	stat_line(app, w, "messages", j, "totalMessages", NULL,
		  (const char *[]){"totalChannelMessages", "in channels", "totalPrivateGroupMessages", "in private groups",
				   "totalDirectMessages", "direct", "totalThreads", "threads", NULL});
	const Json *teams = json_get(j, "teams");
	stat_line(app, w, "teams", teams, "totalTeams", NULL,
		  (const char *[]){"totalRoomsInsideTeams", "rooms", NULL});
	if (json_bool(json_get(j, "livechatEnabled")))
		stat_line(app, w, "omnichannel", j, NULL, NULL,
			  (const char *[]){"totalLivechat", "rooms", "totalLivechatMessages", "messages",
					   "totalLivechatVisitors", "visitors", "totalLivechatAgents", "agents", NULL});
	if (stat_num(j, "totalE2ERooms") || stat_num(j, "totalE2EMessages"))
		stat_line(app, w, "encrypted", j, NULL, NULL,
			  (const char *[]){"totalE2ERooms", "rooms", "totalE2EMessages", "messages", NULL});
	if (stat_num(j, "federatedServers") || stat_num(j, "federatedUsers"))
		stat_line(app, w, "federation", j, NULL, NULL,
			  (const char *[]){"federatedServers", "servers", "federatedUsers", "users", NULL});
	if (json_get(j, "uploadsTotal")) {
		Buf size;
		buf_init(&size);
		put_size(&size, stat_num(j, "uploadsTotalSize"));
		app_info(app, w, " %-12s: %lld files, %s", "uploads", stat_num(j, "uploadsTotal"), size.data);
		buf_free(&size);
	}
	stat_line(app, w, "apps", json_get(j, "apps"), NULL, NULL,
		  (const char *[]){"totalInstalled", "installed", "totalActive", "active", NULL});
	const Json *in = json_get(j, "integrations");
	if (in)
		app_info(app, w, " %-12s: %lld incoming (%lld active), %lld outgoing (%lld active)", "integrations",
			 stat_num(in, "totalIncoming"), stat_num(in, "totalIncomingActive"), stat_num(in, "totalOutgoing"),
			 stat_num(in, "totalOutgoingActive"));
	Buf b;
	buf_init(&b);
	time_t t = (time_t)(first_activity(srv, j) / 1000);
	char s[32];
	struct tm tm;
	if (t) {
		localtime_r(&t, &tm);
		strftime(s, sizeof(s), "%Y-%m-%d", &tm);
		buf_printf(&b, "in use since %s", s);
	}
	long long up = (long long)json_num(json_get(json_get(j, "process"), "uptime"), 0);
	if (up > 0)
		buf_printf(&b, "%sup %lldd %lldh", b.len ? ", " : "", up / 86400, up / 3600 % 24);
	if (json_get(j, "instanceCount"))
		buf_printf(&b, "%s%lld instances", b.len ? ", " : "", stat_num(j, "instanceCount"));
	const char *mongo = json_get_str(j, "mongoVersion");
	if (mongo)
		buf_printf(&b, "%sMongoDB %s", b.len ? ", " : "", mongo);
	t = parse_iso8601(json_get_str(j, "createdAt"));
	if (t) {
		localtime_r(&t, &tm);
		strftime(s, sizeof(s), "%Y-%m-%d %H:%M", &tm);
		buf_printf(&b, "%sstatistics from %s", b.len ? ", " : "", s);
	}
	if (b.len)
		app_info(app, w, " %-12s: %s", "server", b.data);
	buf_free(&b);
}

static long long list_total(Server *srv, const char *path)
{
	Err e;
	Json *j = rc_get(&srv->rc, path, e.err, sizeof(e.err));
	long long n = j ? (long long)json_num(json_get(j, "total"), -1) : -1;
	json_free(j);
	return n;
}

static void stats_server(App *app, Window *w, Server *srv)
{
	Buf b;
	buf_init(&b);
	base_url(&srv->rc.url, &b);
	Err e;
	Json *j = rc_get(&srv->rc, "/api/v1/statistics", e.err, sizeof(e.err));
	const char *ver = json_get_str(j, "version");
	app_info(app, w, "[%s] %s%s%s, %s", srv->name, b.data, ver ? ", Rocket.Chat " : "", ver ? ver : "",
		 state_name(srv->rc.state));
	buf_free(&b);
	if (j) {
		stats_full(app, w, srv, j);
		json_free(j);
	} else {
		long long users = list_total(srv, "/api/v1/users.list?count=1");
		long long chans = list_total(srv, "/api/v1/channels.list?count=1");
		if (users >= 0)
			app_info(app, w, " %-12s: %lld", "users", users);
		if (chans >= 0)
			app_info(app, w, " %-12s: %lld public", "channels", chans);
		app_info(app, w, " Server statistics are not available (%s)", e.err);
	}
	size_t c = 0, p = 0, d = 0, open = 0, wins = 0;
	for (size_t i = 0; i < srv->nsubs; i++) {
		char t = srv->subs[i].type;
		c += t == 'c';
		p += t == 'p';
		d += t == 'd';
		open += srv->subs[i].open;
	}
	for (size_t i = 1; i < app->nwins; i++)
		wins += app->wins[i]->srv == srv;
	app_info(app, w, " %-12s: %zu rooms (%zu channels, %zu private groups, %zu direct), %zu open, %zu windows", "joined",
		 srv->nsubs, c, p, d, open, wins);
	if (srv->log.dir) {
		long long msgs = 0;
		for (size_t i = 0; i < srv->log.nrooms; i++)
			msgs += srv->log.rooms[i].count;
		app_info(app, w, " %-12s: %lld messages in %zu rooms, %zu files queued", "local log", msgs, srv->log.nrooms,
			 srv->log.nfiles);
	}
}

static void cmd_stats(App *app, const char *arg)
{
	Window *w = current(app);
	int found = 0;
	for (size_t i = 0; i < app->nservers; i++) {
		if (*arg && str_casecmp(app->servers[i]->name, arg) != 0)
			continue;
		found = 1;
		stats_server(app, w, app->servers[i]);
	}
	if (!found)
		app_error(app, w, "No server named %s, /server lists them", arg);
}

/* what the attachment download of a server is doing right now */
static void files_activity(App *app, Server *srv)
{
	ChatLog *log = &srv->log;
	Window *w = current(app);
	long long now = now_ms();
	size_t failed = 0, back = 0;
	for (size_t i = 0; i < log->nfiles; i++) {
		failed += log->files[i].failed;
		back += !log->files[i].failed && log->files[i].backfill;
	}
	if (app->fetch.pid > 0 && app->fetch.srv == srv)
		app_info(app, w, "[%s] Downloading %s, %zu files queued", srv->name, path_base(app->fetch.path),
			 log->nfiles);
	else if (failed == log->nfiles)
		app_info(app, w, "[%s] %zu files queued, retried after the next reconnect", srv->name, log->nfiles);
	else if (back == log->nfiles - failed && app->fetch.back_at > now)
		app_info(app, w, "[%s] %zu files queued, files of older messages one every %llds, next in %llds", srv->name,
			 log->nfiles, app->backfill_delay / 1000, (app->fetch.back_at - now + 999) / 1000);
	else
		app_info(app, w, "[%s] %zu files queued", srv->name, log->nfiles);
	if (failed && failed < log->nfiles)
		app_info(app, w, "[%s] %zu of them failed and are retried after the next reconnect", srv->name, failed);
}

/* what the gap fill and the history download of a server are doing right now */
static void backfill_activity(App *app, Server *srv)
{
	ChatLog *log = &srv->log;
	Window *w = current(app);
	long long now = now_ms();
	char name[128];
	size_t left = chatlog_fill_left(log);
	if (srv->rc.state != DDP_READY) {
		app_info(app, w, "[%s] Paused until the realtime connection is back", srv->name);
	} else if (log->fill_next < log->nrooms && left > 0) {
		const LogRoom *r = &log->rooms[log->fill_next];
		app_info(app, w, "[%s] Fetching new messages (sync): %zu of %zu rooms done, now %s page %d", srv->name,
			 log->fill_done, log->fill_done + left, chatlog_room_label(r, name, sizeof(name)), log->fill_page);
		if (log->fill_call)
			app_info(app, w, "[%s] Waiting %llds for the server, gives up after %ds", srv->name,
				 (now - log->call_at) / 1000, LOG_CALL_TIMEOUT / 1000);
	} else if (log->back_call) {
		app_info(app, w, "[%s] Downloading older messages of %s, waiting %llds for the server", srv->name,
			 chatlog_room_label(&log->rooms[log->back_room], name, sizeof(name)), (now - log->call_at) / 1000);
	} else {
		long k = backfill_room(app, log);
		if (k < 0 && log->nfiles)
			app_info(app, w, "[%s] All messages are stored", srv->name);
		else if (k < 0)
			app_info(app, w, "[%s] Nothing to download, the log is up to date", srv->name);
		else if (!app->backfill)
			app_info(app, w, "[%s] Older messages are left to download, /backfill on starts it", srv->name);
		else
			app_info(app, w, "[%s] Next page of %s in %llds%s", srv->name,
				 chatlog_room_label(&log->rooms[k], name, sizeof(name)),
				 log->back_at > now ? (log->back_at - now + 999) / 1000 : 0,
				 log->back_delay > app->backfill_delay ? ", slowed down after an error" : "");
	}
	if (log->nfiles)
		files_activity(app, srv);
}

static void cmd_backfill(App *app, const char *arg)
{
	if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
		app->backfill = arg[1] == 'n';
		for (size_t i = 0; i < app->nservers; i++) {
			app->servers[i]->log.back_at = 0;
			app->servers[i]->log.back_delay = app->backfill_delay;
		}
		app->dirty = 1;
	} else if (*arg) {
		app_error(app, current(app), "Usage: /backfill [on|off]");
		return;
	}
	int any = 0;
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		ChatLog *log = &srv->log;
		if (!log->dir)
			continue;
		any = 1;
		long long have = 0, total = 0;
		int open = 0;
		chatlog_progress(log, !app->backfill_all, &have, &total, &open);
		size_t done = 0, more = 0;
		Buf rest;
		buf_init(&rest);
		for (size_t k = 0; k < log->nrooms; k++) {
			const LogRoom *r = &log->rooms[k];
			if (r->done || (!app->backfill_all && r->synced && !chatlog_backfill_open(r, 1))) {
				done++;
				continue;
			}
			if (rest.len >= 300) {
				more++;
			} else {
				char name[128];
				buf_printf(&rest, "%s%s (%s)", rest.len ? ", " : "", chatlog_room_label(r, name, sizeof(name)),
					   r->synced ? "older messages left" : "not fetched yet");
			}
		}
		app_info(app, current(app), "[%s] %zu of %zu rooms complete, %lld of %lld messages, %zu files queued, logs in %s",
			 srv->name, done, log->nrooms, have, total, log->nfiles, log->dir);
		backfill_activity(app, srv);
		if (rest.len)
			app_info(app, current(app), "[%s] Incomplete: %s", srv->name, rest.data);
		if (more)
			app_info(app, current(app), "[%s] and %zu more", srv->name, more);
		buf_free(&rest);
	}
	if (!any)
		app_info(app, current(app), "History logging is off, set logs in the config to enable it");
	else
		app_info(app, current(app), "Downloading the history %s is %s, one page every %llds",
			 app->backfill_all ? "of all messages" : "back to the join time", app->backfill ? "on" : "off",
			 app->backfill_delay / 1000);
}

void app_sidebar_toggle(App *app)
{
	if (app->side_focus) {
		app->side_temp = 1;
		app_side_leave(app);
		return;
	}
	app->sidebar = !app->sidebar;
	ui_redraw_all();
	app->dirty = 1;
}

void app_side_move(App *app, long delta)
{
	size_t *idx = xcalloc(app->nwins, sizeof(*idx));
	size_t n = ui_side_list(app, idx);
	long pos = -1;
	for (size_t i = 0; i < n; i++)
		if (idx[i] == app->side_cursor)
			pos = (long)i;
	if (n > 0) {
		pos = pos < 0 ? 0 : pos + delta;
		if (pos < 0)
			pos = 0;
		if (pos >= (long)n)
			pos = (long)n - 1;
		app->side_cursor = idx[pos];
	}
	free(idx);
	app->dirty = 1;
}

void app_side_focus(App *app)
{
	if (!app->sidebar) {
		app->sidebar = 1;
		app->side_temp = 1;
		ui_redraw_all();
	}
	app->side_focus = 1;
	app->side_cursor = app->cur;
	app_side_move(app, 0);
}

void app_side_leave(App *app)
{
	app->side_focus = 0;
	app->side_filtering = 0;
	app->side_filter[0] = '\0';
	if (app->side_temp) {
		app->sidebar = 0;
		app->side_temp = 0;
		ui_redraw_all();
	}
	app->dirty = 1;
}

void app_side_kind(App *app, int dir)
{
	app->side_kind = (SideKind)(((int)app->side_kind + dir + SIDE_KINDS) % SIDE_KINDS);
	app_side_move(app, 0);
}

void app_side_filter_update(App *app)
{
	app_side_move(app, 0);
}

void app_side_fav(App *app)
{
	if (app->side_cursor >= app->nwins)
		return;
	Window *w = app->wins[app->side_cursor];
	if (!w->rid) {
		app_error(app, current(app), "The status window cannot be a favourite");
		return;
	}
	Buf body;
	buf_init(&body);
	buf_puts(&body, "{\"roomId\":");
	buf_json_str(&body, w->rid);
	buf_printf(&body, ",\"favorite\":%s}", w->fav ? "false" : "true");
	Err e;
	Json *j = rc_post(&w->srv->rc, "/api/v1/rooms.favorite", body.data, e.err, sizeof(e.err));
	buf_free(&body);
	if (!j) {
		app_error(app, current(app), "Could not change the favourite %s: %s", win_label(w), e.err);
		return;
	}
	json_free(j);
	set_fav(app, w, !w->fav);
}

void app_side_open(App *app)
{
	size_t *idx = xcalloc(app->nwins, sizeof(*idx));
	size_t n = ui_side_list(app, idx);
	size_t target = app->cur;
	for (size_t i = 0; i < n; i++)
		if (idx[i] == app->side_cursor)
			target = idx[i];
	free(idx);
	app_side_leave(app);
	app_switch(app, target);
}

static void cmd_sidebar(App *app, const char *arg)
{
	char *end;
	long n = strtol(arg, &end, 10);
	if (!*arg) {
		app_sidebar_toggle(app);
	} else if (strcmp(arg, "on") == 0 || strcmp(arg, "off") == 0) {
		if (app->sidebar != (arg[1] == 'n'))
			app_sidebar_toggle(app);
	} else if (end != arg && !*end && n >= SIDEBAR_MIN && n <= SIDEBAR_MAX) {
		app->sidebar_width = (int)n;
		app->sidebar = 0;
		app_sidebar_toggle(app);
	} else {
		app_error(app, current(app), "Usage: /sidebar [on|off|width], the width from %d to %d", SIDEBAR_MIN,
			  SIDEBAR_MAX);
	}
}

static void cmd_help(App *app)
{
	static const char *help[] = {
		"/join #channel          join a channel or switch to it",
		"/create [-p] #name ...  create a channel (-p private), invite the users after it",
		"/part [#channel]        leave a channel (closes a direct message)",
		"/close [#channel]       hide a room without leaving it",
		"/query user [message]   open a direct message",
		"/msg target message     send to #channel or user without switching",
		"/me action              send an action",
		"/window n|next|prev     switch window, /window list shows all",
		"/list [filter]          list public channels",
		"/names                  list members of the current room",
		"/whois [user]           show information about a user",
		"/topic [text]          show or set the topic",
		"/clear                  clear the current window",
		"/theme [name|random]    list themes or switch to one",
		"/upload file... [text]  upload files to the current room, Tab completes paths",
		"/reconnect              reconnect the realtime connection",
		"/server [name]          list servers, or pick the one for the status window",
		"/stats [server]         show statistics of every server, or of one",
		"/backfill [on|off]      show what the history sync is doing, or download the full history",
		"/sidebar [on|off|n]     toggle the window list on the left, n sets its width",
		"/quit                   exit",
		"Keys: Ctrl+G go to a window by number or name, Ctrl+X jump to activity,",
		"      Ctrl+R select a message to reply in its thread (r) or react to it (+),",
		"      Ctrl+N/P next/previous, Alt+1..9,0 and Alt+q..o switch windows,",
		"      Ctrl+B or Alt+B shows or hides the window list on the left, Ctrl+H moves",
		"      the focus there (j/k, Enter opens, f favourite, / filters, Tab type),",
		"      Ctrl+L back,",
		"      PgUp/PgDn or Ctrl+U/D scroll, Ctrl+K/J one line, Enter jumps back down,",
		"      Ctrl+S scroll mode with vi keys and / search,",
		"      Ctrl+O write the message in $EDITOR, Tab/Shift+Tab cycle @mentions,",
		"      drop a file on the terminal to upload it,",
		"      // sends a leading slash",
	};
	for (size_t i = 0; i < sizeof(help) / sizeof(help[0]); i++)
		app_info(app, current(app), "%s", help[i]);
}

static void run_command(App *app, const char *line)
{
	char cmd[32];
	size_t n = strcspn(line, " ");
	if (n >= sizeof(cmd))
		n = sizeof(cmd) - 1;
	for (size_t i = 0; i < n; i++)
		cmd[i] = (char)tolower((unsigned char)line[i]);
	cmd[n] = '\0';
	const char *rest = line + strcspn(line, " ");
	while (*rest == ' ')
		rest++;
	size_t alen = strlen(rest);
	while (alen > 0 && rest[alen - 1] == ' ')
		alen--;
	char *argbuf = xstrndup(rest, alen);
	const char *arg = argbuf;

	if (strcmp(cmd, "join") == 0 || strcmp(cmd, "j") == 0)
		cmd_join(app, arg);
	else if (strcmp(cmd, "create") == 0)
		cmd_create(app, arg);
	else if (strcmp(cmd, "part") == 0 || strcmp(cmd, "leave") == 0)
		cmd_part(app, arg, "leave");
	else if (strcmp(cmd, "close") == 0 || strcmp(cmd, "wc") == 0)
		cmd_part(app, arg, "close");
	else if (strcmp(cmd, "query") == 0 || strcmp(cmd, "q") == 0)
		cmd_query(app, arg);
	else if (strcmp(cmd, "msg") == 0)
		cmd_msg(app, arg);
	else if (strcmp(cmd, "me") == 0)
		cmd_me(app, arg);
	else if (strcmp(cmd, "window") == 0 || strcmp(cmd, "win") == 0 || strcmp(cmd, "w") == 0)
		cmd_window(app, arg);
	else if (strcmp(cmd, "list") == 0)
		cmd_list(app, arg);
	else if (strcmp(cmd, "names") == 0 || strcmp(cmd, "who") == 0)
		cmd_names(app);
	else if (strcmp(cmd, "whois") == 0 || strcmp(cmd, "wi") == 0)
		cmd_whois(app, arg);
	else if (strcmp(cmd, "topic") == 0)
		cmd_topic(app, arg);
	else if (strcmp(cmd, "theme") == 0)
		cmd_theme(app, arg);
	else if (strcmp(cmd, "clear") == 0)
		cmd_clear(app);
	else if (strcmp(cmd, "reconnect") == 0) {
		Server *srv = cur_srv(app);
		if (srv->rc.state == DDP_READY)
			log_stop(srv, now_ms());
		rc_ddp_disconnect(&srv->rc);
		srv->reconnect_delay = 0;
		srv->reconnect_at = 0;
		app_ddp_tick(app);
	} else if (strcmp(cmd, "server") == 0)
		cmd_server(app, arg);
	else if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0)
		app->quit = 1;
	else if (strcmp(cmd, "upload") == 0)
		cmd_upload(app, arg);
	else if (strcmp(cmd, "backfill") == 0)
		cmd_backfill(app, arg);
	else if (strcmp(cmd, "stats") == 0)
		cmd_stats(app, arg);
	else if (strcmp(cmd, "sidebar") == 0)
		cmd_sidebar(app, arg);
	else if (strcmp(cmd, "help") == 0)
		cmd_help(app);
	else
		app_error(app, current(app), "Unknown command: /%s (see /help)", cmd);
	free(argbuf);
}

void app_submit(App *app, const char *line)
{
	if (!*line)
		return;
	if (line[0] == '/' && line[1] != '/')
		run_command(app, line + 1);
	else
		send_text(app, current(app), line[0] == '/' ? line + 1 : line);
	app->dirty = 1;
}

static int completes(const char *candidate, const char *prefix, size_t plen)
{
	return candidate && strlen(candidate) >= plen && strncasecmp_ascii(candidate, prefix, plen) == 0;
}

static int name_completes(const char *name, const char *prefix, size_t plen)
{
	if (!name)
		return 0;
	for (const char *p = name; p; p = strchr(p, ' ')) {
		while (*p == ' ')
			p++;
		if (completes(p, prefix, plen))
			return 1;
	}
	return 0;
}

void app_tab_reset(App *app)
{
	for (size_t i = 0; i < app->ncomp; i++) {
		free(app->comp[i]);
		free(app->comp_names[i]);
	}
	free(app->comp);
	free(app->comp_names);
	app->comp = NULL;
	app->comp_names = NULL;
	app->ncomp = 0;
}

enum { COMP_NICK, COMP_PATH, COMP_ARG };

static void add_comp(App *app, const char *text, const char *name)
{
	for (const char *c = text; *c; c++)
		if ((unsigned char)*c < 0x20 || *c == 0x7f)
			return;
	for (size_t k = 0; k < app->ncomp; k++)
		if (strcmp(app->comp[k], text) == 0)
			return;
	app->comp = xrealloc(app->comp, (app->ncomp + 1) * sizeof(*app->comp));
	app->comp_names = xrealloc(app->comp_names, (app->ncomp + 1) * sizeof(*app->comp_names));
	app->comp[app->ncomp] = xstrdup(text);
	app->comp_names[app->ncomp++] = ui_sanitize(name ? name : text);
}

static void add_nicks(App *app, const char *prefix, size_t plen)
{
	Window *w = current(app);
	for (size_t i = w->nlines; i > 0; i--) {
		const Line *ln = &w->lines[i - 1];
		if (!ln->nick || ln->own || ln->kind == LINE_EVENT)
			continue;
		if (completes(ln->nick, prefix, plen) || name_completes(ln->name, prefix, plen))
			add_comp(app, ln->nick, ln->name);
	}
}

static void add_users(App *app, Server *srv, const char *prefix, size_t plen)
{
	if (plen > 0 && prefix[0] == '@') {
		prefix++;
		plen--;
	}
	add_nicks(app, prefix, plen);
	for (size_t i = 0; i < srv->nsubs; i++) {
		const Subscription *s = &srv->subs[i];
		if (s->type != 'd' || !s->name || strstr(s->name, ", "))
			continue;
		const char *fname = app->show_usernames ? NULL : s->fname;
		if (completes(s->name, prefix, plen) || name_completes(fname, prefix, plen))
			add_comp(app, s->name, fname);
	}
}

static void add_windows(App *app, Server *srv, const char *prefix, size_t plen, int channels_only)
{
	if (plen > 0 && prefix[0] == '#') {
		prefix++;
		plen--;
	}
	for (size_t i = 0; i < app->nwins; i++) {
		const Window *w = app->wins[i];
		if (w->srv != srv || !w->rid || (channels_only && w->type == 'd'))
			continue;
		const char *bare = w->name[0] == '#' ? w->name + 1 : w->name;
		if (completes(bare, prefix, plen) || name_completes(w->label, prefix, plen))
			add_comp(app, w->name, win_label(w));
	}
}

static void add_channels(App *app, Server *srv, const char *prefix, size_t plen)
{
	if (plen > 0 && prefix[0] == '#') {
		prefix++;
		plen--;
	}
	Buf b;
	buf_init(&b);
	for (size_t i = 0; i < srv->nsubs; i++) {
		const Subscription *s = &srv->subs[i];
		if ((s->type != 'c' && s->type != 'p') || !completes(s->name, prefix, plen))
			continue;
		b.len = 0;
		buf_printf(&b, "#%s", s->name);
		add_comp(app, b.data, NULL);
	}
	buf_free(&b);
}

static int build_arg_completions(App *app)
{
	Input *in = &app->input;
	if (in->text[0] != '/')
		return 0;
	char cmd[16];
	size_t n = strcspn(in->text + 1, " ");
	if (n == 0 || n >= sizeof(cmd) || 1 + n >= in->cur)
		return 0;
	for (size_t i = 0; i < n; i++)
		cmd[i] = (char)tolower((unsigned char)in->text[1 + i]);
	cmd[n] = '\0';
	size_t start = 1 + n;
	while (start < in->cur && in->text[start] == ' ')
		start++;
	const char *prefix = in->text + start;
	size_t plen = in->cur - start;
	int first_word = !memchr(prefix, ' ', plen);
	Server *srv = cur_srv(app);
	if (!srv)
		return 0;
	if (strcmp(cmd, "join") == 0 || strcmp(cmd, "j") == 0) {
		if (!first_word)
			return 0;
		add_channels(app, srv, prefix, plen);
	} else if (strcmp(cmd, "part") == 0 || strcmp(cmd, "leave") == 0 || strcmp(cmd, "close") == 0 ||
	           strcmp(cmd, "wc") == 0 || strcmp(cmd, "window") == 0 || strcmp(cmd, "win") == 0 ||
	           strcmp(cmd, "w") == 0) {
		add_windows(app, srv, prefix, plen, 0);
	} else if (strcmp(cmd, "query") == 0 || strcmp(cmd, "q") == 0 || strcmp(cmd, "whois") == 0 ||
	           strcmp(cmd, "wi") == 0) {
		if (!first_word)
			return 0;
		add_users(app, srv, prefix, plen);
	} else if (strcmp(cmd, "msg") == 0) {
		if (!first_word)
			return 0;
		if (plen > 0 && prefix[0] == '#')
			add_windows(app, srv, prefix, plen, 1);
		else
			add_users(app, srv, prefix, plen);
	} else {
		return 0;
	}
	app->comp_start = start;
	app->comp_len = plen;
	app->comp_mode = COMP_ARG;
	return 1;
}

static int build_path_completions(App *app)
{
	Input *in = &app->input;
	if (!is_upload_cmd(in->text) || in->cur < 8)
		return 0;
	char *head = xstrndup(in->text, in->cur);
	const char *p = head + 7, *start = head + in->cur;
	char *tok;
	for (;;) {
		while (*p == ' ')
			p++;
		if (!*p)
			break;
		const char *q = path_token(p, &tok);
		free(tok);
		if (!q || !*q) {
			start = p;
			break;
		}
		p = q;
	}
	char **list;
	size_t n = path_complete(start, &list);
	app->comp_start = (size_t)(start - head);
	app->comp_len = in->cur - app->comp_start;
	free(head);
	if (n == 0)
		return 1;
	app->comp = list;
	app->comp_names = xcalloc(n, sizeof(*app->comp_names));
	for (size_t i = 0; i < n; i++) {
		size_t b = strlen(list[i]);
		if (b > 0 && list[i][b - 1] == '/')
			b--;
		while (b > 0 && list[i][b - 1] != '/')
			b--;
		app->comp_names[i] = xstrdup(list[i] + b);
	}
	app->ncomp = n;
	app->comp_mode = COMP_PATH;
	return 1;
}

void app_tab_complete(App *app, int dir)
{
	Input *in = &app->input;
	if (app->ncomp == 0) {
		if (build_path_completions(app) || build_arg_completions(app)) {
			if (app->ncomp == 0)
				return;
		} else {
			size_t start = in->cur;
			while (start > 0 && in->text[start - 1] != ' ' && in->text[start - 1] != '\n')
				start--;
			const char *prefix = in->text + start;
			size_t plen = in->cur - start;
			size_t skip = plen > 0 && prefix[0] == '@';
			if (plen == skip)
				return;
			add_nicks(app, prefix + skip, plen - skip);
			if (app->ncomp == 0)
				return;
			app->comp_start = start;
			app->comp_len = plen;
			app->comp_mode = COMP_NICK;
		}
		app->comp_idx = dir > 0 ? 0 : app->ncomp - 1;
	} else {
		app->comp_idx = (app->comp_idx + app->ncomp + (size_t)(dir > 0 ? 1 : -1)) % app->ncomp;
	}

	Buf c;
	buf_init(&c);
	const char *pick = app->comp[app->comp_idx];
	if (app->comp_mode == COMP_PATH)
		buf_printf(&c, "%s%s", pick, *pick && pick[strlen(pick) - 1] == '/' ? "" : " ");
	else if (app->comp_mode == COMP_ARG)
		buf_printf(&c, "%s ", pick);
	else
		buf_printf(&c, "@%s ", pick);
	size_t clen = c.len;
	size_t start = app->comp_start, end = start + app->comp_len;
	if (end > in->len || in->len - app->comp_len + clen >= INPUT_MAX) {
		buf_free(&c);
		return;
	}
	memmove(in->text + start + clen, in->text + end, in->len - end);
	memcpy(in->text + start, c.data, clen);
	buf_free(&c);
	in->len = in->len - app->comp_len + clen;
	in->cur = start + clen;
	in->text[in->len] = '\0';
	app->comp_len = clen;
	app->dirty = 1;
	if (app->comp_mode != COMP_NICK && app->ncomp == 1)
		app_tab_reset(app);
}

static int str_icontains(const char *hay, const char *needle)
{
	size_t n = strlen(needle);
	for (; *hay; hay++)
		if (strncasecmp_ascii(hay, needle, n) == 0)
			return 1;
	return 0;
}

static int word_prefix(const char *s, const char *q)
{
	size_t n = strlen(q);
	for (const char *p = s; p && *p; p++)
		if ((p == s || p[-1] == ' ' || p[-1] == ',') && strncasecmp_ascii(p, q, n) == 0)
			return 1;
	return 0;
}

static void goto_add(App *app, int *scores, size_t i, int score)
{
	size_t k = app->goto_n++;
	while (k > 0 && scores[k - 1] < score) {
		app->goto_list[k] = app->goto_list[k - 1];
		scores[k] = scores[k - 1];
		k--;
	}
	app->goto_list[k] = i;
	scores[k] = score;
}

void app_goto_update(App *app)
{
	const char *q = app->goto_text;
	app->goto_match = -1;
	app->goto_n = 0;
	app->goto_idx = 0;
	if (!*q)
		return;
	app->goto_list = xrealloc(app->goto_list, app->nwins * sizeof(*app->goto_list));
	const char *p = q;
	while (isdigit((unsigned char)*p))
		p++;
	if (!*p) {
		long n = strtol(q, NULL, 10);
		if (n >= 1 && (size_t)n <= app->nwins) {
			app->goto_list[0] = (size_t)n - 1;
			app->goto_n = 1;
			app->goto_match = n - 1;
		}
		return;
	}
	const char *slash = app->nservers > 1 ? strchr(q, '/') : NULL;
	size_t taglen = slash ? (size_t)(slash - q) : 0;
	if (slash)
		q = slash + 1;
	int *scores = xcalloc(app->nwins, sizeof(*scores));
	for (size_t i = 0; i < app->nwins; i++) {
		const char *name = app->wins[i]->name;
		const char *label = app->wins[i]->label;
		const char *bare = name[0] == '#' ? name + 1 : name;
		Server *srv = app->wins[i]->srv;
		if (slash && (!srv || strncasecmp_ascii(srv->name, app->goto_text, taglen) != 0))
			continue;
		int score;
		if (!*q || strncasecmp_ascii(bare, q, strlen(q)) == 0 || word_prefix(label, q))
			score = 20;
		else if (str_icontains(name, q) || (label && str_icontains(label, q)))
			score = 10;
		else
			continue;
		goto_add(app, scores, i, score + (int)app->wins[i]->activity);
	}
	free(scores);
	if (app->goto_n > 0)
		app->goto_match = (long)app->goto_list[0];
}

void app_goto_cycle(App *app, int dir)
{
	if (app->goto_n == 0)
		return;
	app->goto_idx = (app->goto_idx + app->goto_n + (size_t)(dir > 0 ? 1 : -1)) % app->goto_n;
	app->goto_match = (long)app->goto_list[app->goto_idx];
}

void app_jump_activity(App *app)
{
	size_t best = app->nwins;
	for (size_t i = 0; i < app->nwins; i++) {
		Window *w = app->wins[i];
		if (i == app->cur || w->activity == ACT_NONE)
			continue;
		if (best == app->nwins || w->activity > app->wins[best]->activity ||
		    (w->activity == app->wins[best]->activity && w->unread > app->wins[best]->unread))
			best = i;
	}
	if (best < app->nwins)
		app_switch(app, best);
}

static int selectable(const Line *ln)
{
	return ln->msgid && (ln->kind == LINE_MSG || ln->kind == LINE_ACTION);
}

static long selected_index(App *app)
{
	Window *w = current(app);
	if (!app->sel_id)
		return -1;
	for (size_t i = w->nlines; i > 0; i--)
		if (w->lines[i - 1].msgid && strcmp(w->lines[i - 1].msgid, app->sel_id) == 0)
			return (long)i - 1;
	return -1;
}

static void select_line(App *app, const Line *ln)
{
	free(app->sel_id);
	app->sel_id = xstrdup(ln->msgid);
	app->dirty = 1;
}

void app_select_start(App *app)
{
	Window *w = current(app);
	reset_modes(app);
	for (size_t i = w->nlines; i > 0; i--) {
		if (selectable(&w->lines[i - 1])) {
			select_line(app, &w->lines[i - 1]);
			return;
		}
	}
	app_error(app, w, "No message to select here");
}

void app_select_move(App *app, int dir)
{
	Window *w = current(app);
	long i = selected_index(app);
	if (i < 0) {
		app_select_start(app);
		return;
	}
	for (long k = i + dir; k >= 0 && (size_t)k < w->nlines; k += dir) {
		if (selectable(&w->lines[k])) {
			select_line(app, &w->lines[k]);
			return;
		}
	}
}

void app_scroll_start(App *app)
{
	reset_modes(app);
	app->scroll_mode = 1;
	app->dirty = 1;
}

void app_scroll_end(App *app)
{
	reset_modes(app);
	current(app)->scroll = 0;
	app->dirty = 1;
}

static int ci_contains(const char *s, const char *q)
{
	size_t n = strlen(q);
	if (!s || n == 0)
		return 0;
	for (; *s; s++) {
		size_t i = 0;
		while (i < n && s[i] && tolower((unsigned char)s[i]) == tolower((unsigned char)q[i]))
			i++;
		if (i == n)
			return 1;
	}
	return 0;
}

/* dir -1 searches older lines, 1 newer ones, starting at the current hit or at the bottom */
void app_search(App *app, int dir)
{
	Window *w = current(app);
	const char *q = app->search_text;
	if (app->search_hit > w->nlines)
		app->search_hit = 0;
	long k = app->search_hit ? (long)app->search_hit - 1 : dir < 0 ? (long)w->nlines : -1;
	for (k += dir; k >= 0 && (size_t)k < w->nlines; k += dir) {
		const Line *ln = &w->lines[k];
		if (ci_contains(ln->text, q) || ci_contains(ln->nick, q) || ci_contains(ln->name, q)) {
			app->search_hit = (size_t)k + 1;
			app->search_reveal = 1;
			app->search_failed = 0;
			app->dirty = 1;
			return;
		}
	}
	app->search_failed = 1;
	app->dirty = 1;
}

void app_select_end(App *app)
{
	free(app->sel_id);
	app->sel_id = NULL;
	app->react_active = 0;
	view_free(app);
	app->dirty = 1;
}

static const Line *selected_line(App *app)
{
	long i = selected_index(app);
	return i < 0 ? NULL : &current(app)->lines[i];
}

static int fetch_attachment(App *app, const Attachment *at, Buf *out)
{
	Window *w = current(app);
	Err e;
	char *local = chatlog_file(&w->srv->log, at->link);
	if (local) {
		buf_init(out);
		int r = read_whole(local, out, e.err, sizeof(e.err));
		free(local);
		if (r == 0)
			return 0;
		buf_free(out);
	}
	Buf msg;
	buf_init(&msg);
	if (at->size >= 0) {
		buf_puts(&msg, " (");
		put_size(&msg, at->size);
		buf_putc(&msg, ')');
	}
	app_info(app, w, "Fetching %s%s...", at->name, msg.data ? msg.data : "");
	buf_free(&msg);
	ui_draw(app);
	buf_init(out);
	if (rc_fetch(&w->srv->rc, at->link, out, e.err, sizeof(e.err)) < 0) {
		app_error(app, w, "Could not fetch %s: %s", at->name, e.err);
		return -1;
	}
	return 0;
}

static char *save_data(App *app, const char *name, const Buf *data)
{
	if (!app->downloads)
		app->downloads = downloads_dir(NULL);
	Err e;
	char *path = save_unique(app->downloads, name, data->data ? data->data : "", data->len, e.err, sizeof(e.err));
	if (!path) {
		app_error(app, current(app), "Could not save %s: %s", name, e.err);
		return NULL;
	}
	char *shown = ui_sanitize(path);
	app_info(app, current(app), "Saved %s", shown);
	free(shown);
	return path;
}

static int viewable(App *app, const Attachment *at, Buf *data, int *w, int *h)
{
	if (app->gfx == GFX_NONE || (at->mime && strcmp(at->mime, "image/svg+xml") == 0))
		return 0;
	int known = image_size((const unsigned char *)data->data, data->len, w, h) == 0;
	if (!known && !(at->mime && strncmp(at->mime, "image/", 6) == 0))
		return 0;
	if (!known || *w <= 0 || *h <= 0) {
		*w = at->width;
		*h = at->height;
	}
	if (app->gfx == GFX_KITTY && (data->len < 8 || memcmp(data->data, "\x89PNG", 4) != 0)) {
		Buf png;
		if (convert_png(data, &png) < 0)
			return 0;
		buf_free(data);
		*data = png;
		if (image_size((const unsigned char *)data->data, data->len, w, h) < 0)
			*w = *h = 0;
	}
	return 1;
}

static void open_index(App *app, const Line *ln, size_t idx)
{
	const Attachment *at = &ln->atts[idx];
	Buf data;
	if (fetch_attachment(app, at, &data) < 0)
		return;
	int w = 0, h = 0;
	if (viewable(app, at, &data, &w, &h)) {
		view_free(app);
		app->view_active = 1;
		app->view_dirty = 1;
		app->view_idx = idx;
		app->view_name = xstrdup(at->name);
		app->view_data = data;
		app->view_w = w;
		app->view_h = h;
		app->dirty = 1;
		return;
	}
	char *path = save_data(app, at->name, &data);
	if (path)
		open_external(path);
	free(path);
	buf_free(&data);
	app->dirty = 1;
}

void app_attachment_open(App *app)
{
	const Line *ln = selected_line(app);
	if (!ln || ln->natts == 0) {
		app_error(app, current(app), "No attachment in this message");
		return;
	}
	open_index(app, ln, 0);
}

void app_view_step(App *app, int dir)
{
	const Line *ln = selected_line(app);
	if (!ln || ln->natts < 2)
		return;
	size_t idx = (app->view_idx + ln->natts + (size_t)(dir > 0 ? 1 : -1)) % ln->natts;
	open_index(app, ln, idx);
}

void app_view_save(App *app, int open)
{
	if (!app->view_active)
		return;
	char *path = save_data(app, app->view_name, &app->view_data);
	if (path && open)
		open_external(path);
	free(path);
	app->dirty = 1;
}

void app_view_close(App *app)
{
	view_free(app);
	app->dirty = 1;
}

void app_reply_start(App *app)
{
	long i = selected_index(app);
	if (i < 0) {
		app_select_end(app);
		return;
	}
	const Line *ln = &current(app)->lines[i];
	app_reply_cancel(app);
	app->reply_tmid = xstrdup(ln->tmid ? ln->tmid : ln->msgid);
	app->reply_to = xstrdup(ln->name ? ln->name : ln->nick);
	app_select_end(app);
}

void app_reply_cancel(App *app)
{
	free(app->reply_tmid);
	app->reply_tmid = NULL;
	free(app->reply_to);
	app->reply_to = NULL;
	app->dirty = 1;
}

static const char *const emojis[] = {
	":thumbsup:", ":thumbsdown:", ":heart:", ":joy:", ":smile:", ":slight_smile:", ":laughing:",
	":rofl:", ":sweat_smile:", ":wink:", ":heart_eyes:", ":tada:", ":partying_face:", ":eyes:",
	":rocket:", ":pray:", ":clap:", ":raised_hands:", ":muscle:", ":fire:", ":100:", ":ok_hand:",
	":white_check_mark:", ":heavy_check_mark:", ":x:", ":thinking:", ":wave:", ":cry:", ":sob:",
	":scream:", ":see_no_evil:", ":sunglasses:", ":star:", ":coffee:", ":beer:", ":bug:", ":warning:",
	":question:", ":exclamation:", ":point_up:", ":face_palm:", ":shrug:", ":confused:",
};

void app_react_start(App *app)
{
	if (selected_index(app) < 0) {
		app_select_end(app);
		return;
	}
	app->react_active = 1;
	app->react_text[0] = '\0';
	app_react_update(app);
}

void app_react_update(App *app)
{
	const char *q = app->react_text[0] == ':' ? app->react_text + 1 : app->react_text;
	size_t n = strlen(q);
	while (n > 0 && q[n - 1] == ':')
		n--;
	size_t total = sizeof(emojis) / sizeof(emojis[0]);
	app->react_list = xrealloc(app->react_list, total * sizeof(*app->react_list));
	app->react_n = 0;
	app->react_idx = 0;
	app->dirty = 1;
	if (n == 0)
		return;
	for (int pass = 0; pass < 2; pass++) {
		for (size_t i = 0; i < total; i++) {
			int prefix = strncasecmp_ascii(emojis[i] + 1, q, n) == 0;
			int inside = 0;
			for (const char *p = emojis[i] + 2; *p && !inside; p++)
				inside = strncasecmp_ascii(p, q, n) == 0;
			if (pass == 0 ? prefix : (!prefix && inside))
				app->react_list[app->react_n++] = emojis[i];
		}
	}
}

void app_react_cycle(App *app, int dir)
{
	if (app->react_n == 0)
		return;
	app->react_idx = (app->react_idx + app->react_n + (size_t)(dir > 0 ? 1 : -1)) % app->react_n;
	app->dirty = 1;
}

void app_react_send(App *app)
{
	long i = selected_index(app);
	Buf emoji;
	buf_init(&emoji);
	if (app->react_n > 0) {
		buf_puts(&emoji, app->react_list[app->react_idx]);
	} else {
		const char *q = app->react_text;
		while (*q == ':')
			q++;
		size_t n = strlen(q);
		while (n > 0 && q[n - 1] == ':')
			n--;
		if (n > 0) {
			buf_putc(&emoji, ':');
			buf_append(&emoji, q, n);
			buf_putc(&emoji, ':');
		}
	}
	if (i >= 0 && emoji.len > 0) {
		Buf body;
		buf_init(&body);
		buf_puts(&body, "{\"messageId\":");
		buf_json_str(&body, app->sel_id);
		buf_puts(&body, ",\"emoji\":");
		buf_json_str(&body, emoji.data);
		buf_puts(&body, "}");
		Err e;
		Json *j = rc_post(&cur_srv(app)->rc, "/api/v1/chat.react", body.data, e.err, sizeof(e.err));
		buf_free(&body);
		if (!j)
			app_error(app, current(app), "Could not react with %s: %s", emoji.data, e.err);
		json_free(j);
	}
	buf_free(&emoji);
	app_select_end(app);
}
