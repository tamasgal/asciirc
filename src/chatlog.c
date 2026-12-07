#include "chatlog.h"
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define LOG_SEEN 1024

static char *safe_name(const char *s)
{
	Buf b;
	buf_init(&b);
	for (const char *p = s; *p; p++) {
		unsigned char c = (unsigned char)*p;
		buf_putc(&b, c < 0x20 || c == 0x7f || c == '/' || c == '\\' || (p == s && c == '.') ? '_' : (char)c);
	}
	return b.data ? buf_steal(&b) : NULL;
}

static unsigned long hash_bytes(const char *p, size_t n)
{
	unsigned long h = 2166136261UL;
	for (size_t i = 0; i < n; i++)
		h = (h ^ (unsigned char)p[i]) * 16777619UL;
	return h;
}

static long long iso_ms(const char *s)
{
	long long ms = (long long)parse_iso8601(s) * 1000;
	const char *t = strchr(s, 'T');
	const char *dot = t ? strchr(t, '.') : NULL;
	if (dot) {
		int scale = 100;
		for (const char *p = dot + 1; *p >= '0' && *p <= '9' && scale > 0; p++, scale /= 10)
			ms += (*p - '0') * scale;
	}
	return ms;
}

long long chatlog_ts(const Json *v)
{
	if (json_str(v))
		return iso_ms(json_str(v));
	return (long long)json_num(json_get(v, "$date"), 0);
}

static int slurp(const char *path, Buf *b)
{
	buf_init(b);
	FILE *f = fopen(path, "r");
	if (!f)
		return -1;
	char tmp[8192];
	size_t n;
	while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0)
		buf_append(b, tmp, n);
	fclose(f);
	return 0;
}

static char *path_in(const ChatLog *log, const char *sub, const char *name, const char *ext)
{
	Buf b;
	buf_init(&b);
	buf_puts(&b, log->dir);
	if (sub)
		buf_printf(&b, "/%s", sub);
	buf_printf(&b, "/%s%s", name, ext);
	return buf_steal(&b);
}

static int write_file(const char *path, const Buf *b)
{
	Buf tmp;
	buf_init(&tmp);
	buf_printf(&tmp, "%s.tmp", path);
	int fd = open(tmp.data, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	int ok = fd >= 0 && (b->len == 0 || write(fd, b->data, b->len) == (ssize_t)b->len);
	if (fd >= 0 && close(fd) != 0)
		ok = 0;
	if (ok && rename(tmp.data, path) < 0)
		ok = 0;
	if (!ok)
		unlink(tmp.data);
	buf_free(&tmp);
	return ok ? 0 : -1;
}

/* the last (from_end) or first want complete lines of a file, NUL terminated inside store */
static char **file_lines(const char *path, size_t want, int from_end, Buf *store, size_t *n)
{
	*n = 0;
	buf_init(store);
	FILE *f = fopen(path, "r");
	if (!f || want == 0) {
		if (f)
			fclose(f);
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	long chunk = 65536;
	long start = 0;
	for (;;) {
		long len = chunk < size ? chunk : size;
		start = from_end ? size - len : 0;
		buf_free(store);
		buf_init(store);
		buf_reserve(store, (size_t)len + 1);
		fseek(f, start, SEEK_SET);
		store->len = fread(store->data, 1, (size_t)len, f);
		store->data[store->len] = '\0';
		size_t nl = 0;
		for (size_t i = 0; i < store->len; i++)
			nl += store->data[i] == '\n';
		if (len >= size || nl > want)
			break;
		chunk *= 2;
	}
	fclose(f);
	char *p = store->data;
	char *end = store->data + store->len;
	if (from_end && start > 0) {
		char *nl = memchr(p, '\n', (size_t)(end - p));
		p = nl ? nl + 1 : end;
	}
	char **lines = NULL;
	size_t cap = 0;
	while (p < end) {
		char *nl = memchr(p, '\n', (size_t)(end - p));
		if (!nl)
			break;
		*nl = '\0';
		if (nl > p) {
			if (*n == cap) {
				cap = cap ? cap * 2 : 64;
				lines = xrealloc(lines, cap * sizeof(*lines));
			}
			lines[(*n)++] = p;
		}
		p = nl + 1;
	}
	if (from_end && *n > want) {
		memmove(lines, lines + (*n - want), want * sizeof(*lines));
		*n = want;
	} else if (!from_end && *n > want) {
		*n = want;
	}
	return lines;
}

static void load_rooms(ChatLog *log)
{
	char *path = path_in(log, NULL, "rooms", "");
	Buf b;
	if (slurp(path, &b) == 0 && b.data) {
		for (char *line = b.data; line && *line;) {
			char *next = strchr(line, '\n');
			if (next)
				*next++ = '\0';
			char rid[256];
			long long synced, oldest, count;
			int done, off = 0;
			if (sscanf(line, "%255s %lld %lld %lld %d %n", rid, &synced, &oldest, &count, &done, &off) == 5 && off > 0 &&
			    line[off]) {
				log->rooms = xrealloc(log->rooms, (log->nrooms + 1) * sizeof(*log->rooms));
				LogRoom *r = &log->rooms[log->nrooms++];
				memset(r, 0, sizeof(*r));
				r->rid = xstrdup(rid);
				r->file = xstrdup(line + off);
				r->synced = synced;
				r->oldest = oldest;
				r->count = count;
				r->done = done;
				r->lm = -1;
				char *f[6] = { NULL };
				char *p = r->file;
				for (int k = 0; k < 6 && (p = strchr(p, '\t')) != NULL; k++) {
					*p++ = '\0';
					f[k] = p;
				}
				if (f[0] && *f[0])
					r->type = f[0][0];
				r->open = f[1] && strcmp(f[1], "1") == 0;
				chatlog_set_str(&r->name, f[2]);
				chatlog_set_str(&r->fname, f[3]);
				chatlog_set_str(&r->topic, f[4]);
				r->fav = f[5] && strcmp(f[5], "1") == 0;
			}
			line = next;
		}
	}
	buf_free(&b);
	free(path);
}

void chatlog_set_str(char **dst, const char *v)
{
	if (v && !*v)
		v = NULL;
	if ((!v && !*dst) || (v && *dst && strcmp(v, *dst) == 0))
		return;
	free(*dst);
	*dst = v ? xstrdup(v) : NULL;
}

static void put_field(Buf *b, const char *s)
{
	buf_putc(b, '\t');
	for (; s && *s; s++)
		buf_putc(b, (unsigned char)*s < 0x20 ? ' ' : *s);
}

/* uploads are relative to the server, other links come from integrations and link previews */
static int is_upload(const char *link)
{
	return link[0] == '/' && link[1] != '/';
}

static void save_files(const ChatLog *log)
{
	Buf b;
	buf_init(&b);
	for (size_t i = 0; i < log->nfiles; i++)
		buf_printf(&b, "%s\t%s\t%d\t%d\n", log->files[i].link, log->files[i].path, log->files[i].backfill,
			   log->files[i].tries);
	char *path = path_in(log, NULL, "files.pending", "");
	write_file(path, &b);
	free(path);
	buf_free(&b);
}

static void add_file(ChatLog *log, const char *link, const char *path, int backfill, int tries)
{
	log->files = xrealloc(log->files, (log->nfiles + 1) * sizeof(*log->files));
	LogFile *f = &log->files[log->nfiles++];
	f->link = xstrdup(link);
	f->path = xstrdup(path);
	f->backfill = backfill;
	f->failed = 0;
	f->tries = tries;
}

static void load_files(ChatLog *log)
{
	char *path = path_in(log, NULL, "files.pending", "");
	Buf b;
	int dropped = 0;
	if (slurp(path, &b) == 0 && b.data) {
		for (char *line = b.data; line && *line;) {
			char *next = strchr(line, '\n');
			if (next)
				*next++ = '\0';
			char *t1 = strchr(line, '\t');
			char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
			if (t2 && !is_upload(line)) {
				dropped = 1;
			} else if (t2) {
				*t1 = *t2 = '\0';
				char *t3 = strchr(t2 + 1, '\t');
				add_file(log, line, t1 + 1, atoi(t2 + 1), t3 ? atoi(t3 + 1) : 0);
				Buf part;
				buf_init(&part);
				buf_printf(&part, "%s.part", t1 + 1);
				unlink(part.data);
				buf_free(&part);
			}
			line = next;
		}
	}
	buf_free(&b);
	free(path);
	if (dropped)
		save_files(log);
}

/* fcntl locks go away with the process and are not inherited by the fetcher child */
static int lock_dir(ChatLog *log, char *err, size_t errlen)
{
	char *path = path_in(log, NULL, "lock", "");
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	free(path);
	if (fd < 0) {
		snprintf(err, errlen, "cannot open the lock file in %s: %s", log->dir, strerror(errno));
		return -1;
	}
	struct flock fl;
	memset(&fl, 0, sizeof(fl));
	fl.l_type = F_WRLCK;
	fl.l_whence = SEEK_SET;
	if (fcntl(fd, F_SETLK, &fl) == 0) {
		log->lock_fd = fd;
		return 0;
	}
	int locked = errno == EACCES || errno == EAGAIN;
	if (!locked)
		snprintf(err, errlen, "cannot lock %s: %s", log->dir, strerror(errno));
	else if (fcntl(fd, F_GETLK, &fl) == 0 && fl.l_type != F_UNLCK)
		snprintf(err, errlen, "used by another asciirc (pid %ld)", (long)fl.l_pid);
	else
		snprintf(err, errlen, "used by another asciirc");
	close(fd);
	return locked ? CHATLOG_LOCKED : -1;
}

int chatlog_open(ChatLog *log, const char *base, const char *server, char *err, size_t errlen)
{
	memset(log, 0, sizeof(*log));
	log->lock_fd = -1;
	char *name = safe_name(server);
	Buf b;
	buf_init(&b);
	buf_printf(&b, "%s/%s", base, name ? name : "server");
	free(name);
	log->dir = buf_steal(&b);
	char *old = path_in(log, NULL, "old", "");
	int r = mkdir_p(old);
	free(old);
	if (r < 0) {
		snprintf(err, errlen, "cannot create %s: %s", log->dir, strerror(errno));
		free(log->dir);
		log->dir = NULL;
		return -1;
	}
	r = lock_dir(log, err, errlen);
	if (r < 0) {
		free(log->dir);
		log->dir = NULL;
		return r;
	}
	load_rooms(log);
	load_files(log);
	return 0;
}

void chatlog_free(ChatLog *log)
{
	for (size_t i = 0; i < log->nrooms; i++) {
		LogRoom *r = &log->rooms[i];
		free(r->rid);
		free(r->file);
		free(r->name);
		free(r->fname);
		free(r->topic);
		for (size_t k = 0; k < r->nidx; k++)
			free(r->idx[k].id);
		free(r->idx);
		if (r->seen)
			for (size_t k = 0; k < LOG_SEEN; k++)
				free(r->seen[k].id);
		free(r->seen);
	}
	free(log->rooms);
	for (size_t i = 0; i < log->nfiles; i++) {
		free(log->files[i].link);
		free(log->files[i].path);
	}
	free(log->files);
	if (log->dir && log->lock_fd >= 0)
		close(log->lock_fd);
	free(log->dir);
	memset(log, 0, sizeof(*log));
}

LogRoom *chatlog_find(ChatLog *log, const char *rid)
{
	for (size_t i = 0; i < log->nrooms; i++)
		if (strcmp(log->rooms[i].rid, rid) == 0)
			return &log->rooms[i];
	return NULL;
}

static int file_used(const ChatLog *log, const LogRoom *self, const char *file)
{
	for (size_t i = 0; i < log->nrooms; i++)
		if (&log->rooms[i] != self && strcmp(log->rooms[i].file, file) == 0)
			return 1;
	return 0;
}

static char *room_file(const ChatLog *log, const LogRoom *self, const char *rid, const char *name)
{
	char *file = safe_name(name && *name ? name : rid);
	if (!file || file_used(log, self, file)) {
		Buf b;
		buf_init(&b);
		buf_printf(&b, "%s-%s", file ? file : "room", rid);
		free(file);
		file = safe_name(b.data);
		buf_free(&b);
	}
	return file;
}

static int move_file(const ChatLog *log, const char *sub, const char *from, const char *to)
{
	char *a = path_in(log, sub, from, ".jsonl");
	char *b = path_in(log, sub, to, ".jsonl");
	struct stat st;
	int ret = 0;
	if (stat(b, &st) == 0)
		ret = -1;
	else if (rename(a, b) < 0 && errno != ENOENT)
		ret = -1;
	free(a);
	free(b);
	return ret;
}

/* follows a new name of a known room by renaming its files; the pointer is valid until the next call that adds a room */
LogRoom *chatlog_room(ChatLog *log, const char *rid, const char *name)
{
	LogRoom *r = chatlog_find(log, rid);
	if (!log->dir)
		return r;
	if (r) {
		if (!name || !*name)
			return r;
		char *file = room_file(log, r, rid, name);
		if (strcmp(file, r->file) != 0 && move_file(log, NULL, r->file, file) == 0) {
			if (move_file(log, "old", r->file, file) == 0) {
				free(r->file);
				r->file = file;
				chatlog_save(log);
				return r;
			}
			move_file(log, NULL, file, r->file);
		}
		free(file);
		return r;
	}
	log->rooms = xrealloc(log->rooms, (log->nrooms + 1) * sizeof(*log->rooms));
	r = &log->rooms[log->nrooms++];
	memset(r, 0, sizeof(*r));
	r->rid = xstrdup(rid);
	r->file = room_file(log, r, rid, name);
	r->lm = -1;
	return r;
}

static void seen_put(LogRoom *r, const char *id, unsigned long hash)
{
	LogSeen *s = &r->seen[r->seen_pos];
	free(s->id);
	s->id = xstrdup(id);
	s->hash = hash;
	r->seen_pos = (r->seen_pos + 1) % LOG_SEEN;
}

static LogSeen *seen_find(LogRoom *r, const char *id)
{
	for (size_t i = 0; i < LOG_SEEN; i++)
		if (r->seen[i].id && strcmp(r->seen[i].id, id) == 0)
			return &r->seen[i];
	return NULL;
}

static void seen_load(ChatLog *log, LogRoom *r)
{
	if (r->seen_loaded)
		return;
	r->seen_loaded = 1;
	r->seen = xcalloc(LOG_SEEN, sizeof(*r->seen));
	char *path = path_in(log, NULL, r->file, ".jsonl");
	Buf store;
	size_t n;
	char **lines = file_lines(path, LOG_SEEN, 1, &store, &n);
	for (size_t i = 0; i < n; i++) {
		size_t len = strlen(lines[i]);
		Json *m = json_parse(lines[i], len);
		const char *id = json_get_str(m, "_id");
		if (id) {
			LogSeen *s = seen_find(r, id);
			if (s)
				s->hash = hash_bytes(lines[i], len);
			else
				seen_put(r, id, hash_bytes(lines[i], len));
		}
		json_free(m);
	}
	free(lines);
	buf_free(&store);
	free(path);
}

static int is_date_key(const char *k)
{
	return strcmp(k, "ts") == 0 || strcmp(k, "_updatedAt") == 0 || strcmp(k, "editedAt") == 0;
}

/* REST gives dates as ISO strings and DDP as {"$date": ms}, the log always uses the latter */
static void serialize(Buf *b, const Json *m)
{
	if (m->type != JSON_OBJECT) {
		json_write(b, m);
		return;
	}
	buf_putc(b, '{');
	for (size_t i = 0; i < m->len; i++) {
		if (i)
			buf_putc(b, ',');
		buf_json_str(b, m->keys[i]);
		buf_putc(b, ':');
		if (is_date_key(m->keys[i]) && m->items[i]->type == JSON_STRING)
			buf_printf(b, "{\"$date\":%lld}", iso_ms(m->items[i]->str));
		else
			json_write(b, m->items[i]);
	}
	buf_putc(b, '}');
}

static int url_hex(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static char *url_decode(const char *s, size_t n)
{
	Buf b;
	buf_init(&b);
	for (size_t i = 0; i < n; i++) {
		int h, l;
		if (s[i] == '%' && i + 2 < n && (h = url_hex(s[i + 1])) >= 0 && (l = url_hex(s[i + 2])) >= 0) {
			buf_putc(&b, (char)(h * 16 + l));
			i += 2;
		} else {
			buf_putc(&b, s[i]);
		}
	}
	return b.data ? buf_steal(&b) : xstrdup("");
}

/* files/<id>/<name> from the last two segments of /file-upload/<id>/<name> */
static char *file_path(const ChatLog *log, const char *link)
{
	size_t len = strcspn(link, "?#");
	const char *end = link + len;
	const char *slash = end;
	while (slash > link && slash[-1] != '/')
		slash--;
	char *name = url_decode(slash, (size_t)(end - slash));
	char *id = NULL;
	if (slash > link + 1) {
		const char *seg_end = slash - 1;
		const char *seg = seg_end;
		while (seg > link && seg[-1] != '/')
			seg--;
		if (seg < seg_end && !(seg_end - seg == 11 && memcmp(seg, "file-upload", 11) == 0))
			id = url_decode(seg, (size_t)(seg_end - seg));
	}
	if (!id) {
		char tmp[32];
		snprintf(tmp, sizeof(tmp), "%08lx", hash_bytes(link, len));
		id = xstrdup(tmp);
	}
	char *sid = safe_name(id);
	char *sname = safe_name(*name ? name : "file");
	Buf b;
	buf_init(&b);
	buf_printf(&b, "%s/files/%s/%s", log->dir, sid ? sid : "file", sname ? sname : "file");
	free(sid);
	free(sname);
	free(id);
	free(name);
	return buf_steal(&b);
}

char *chatlog_file(const ChatLog *log, const char *link)
{
	if (!log->dir || !link)
		return NULL;
	char *path = file_path(log, link);
	struct stat st;
	if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
		return path;
	free(path);
	return NULL;
}

static void queue_files(ChatLog *log, const Json *m, int backfill)
{
	const Json *atts = json_get(m, "attachments");
	int added = 0;
	for (size_t i = 0; i < json_len(atts); i++) {
		const char *link = json_get_str(json_at(atts, i), "title_link");
		if (!link || !is_upload(link))
			continue;
		int queued = 0;
		for (size_t k = 0; k < log->nfiles && !queued; k++)
			queued = strcmp(log->files[k].link, link) == 0;
		if (queued)
			continue;
		char *path = chatlog_file(log, link);
		if (path) {
			free(path);
			continue;
		}
		path = file_path(log, link);
		add_file(log, link, path, backfill, 0);
		free(path);
		added = 1;
	}
	if (added)
		save_files(log);
}

/* 1 for a message id not seen before, 0 for a known one, -1 when writing failed */
int chatlog_append(ChatLog *log, LogRoom *r, const Json *m, int backfill)
{
	if (!log->dir || !r || !m || m->type != JSON_OBJECT)
		return 0;
	Buf line;
	buf_init(&line);
	serialize(&line, m);
	unsigned long hash = hash_bytes(line.data, line.len);
	const char *id = json_get_str(m, "_id");
	int fresh = 1;
	if (!backfill && id) {
		seen_load(log, r);
		LogSeen *s = seen_find(r, id);
		if (s && s->hash == hash) {
			buf_free(&line);
			return 0;
		}
		if (s) {
			s->hash = hash;
			fresh = 0;
		} else {
			seen_put(r, id, hash);
		}
	}
	buf_putc(&line, '\n');
	char *path = path_in(log, backfill ? "old" : NULL, r->file, ".jsonl");
	int fd = open(path, O_WRONLY | O_APPEND | O_CREAT, 0600);
	int ok = fd >= 0 && write(fd, line.data, line.len) == (ssize_t)line.len;
	if (fd >= 0)
		close(fd);
	free(path);
	buf_free(&line);
	queue_files(log, m, backfill);
	return ok ? fresh : -1;
}

typedef struct {
	Json *m;
	const char *id;
	long long ts;
	size_t seq;
} Entry;

static int by_id_seq(const void *pa, const void *pb)
{
	const Entry *a = pa, *b = pb;
	int c = strcmp(a->id ? a->id : "", b->id ? b->id : "");
	if (c)
		return c;
	return a->seq < b->seq ? -1 : a->seq > b->seq;
}

static int by_ts_desc(const void *pa, const void *pb)
{
	const Entry *a = pa, *b = pb;
	if (a->ts != b->ts)
		return a->ts < b->ts ? 1 : -1;
	return a->seq < b->seq ? 1 : a->seq > b->seq ? -1 : 0;
}

static size_t parse_lines(Entry **es, size_t n, size_t *cap, char **lines, size_t nl, size_t seq0)
{
	for (size_t i = 0; i < nl; i++) {
		Json *m = json_parse(lines[i], strlen(lines[i]));
		if (!m || m->type != JSON_OBJECT) {
			json_free(m);
			continue;
		}
		if (n == *cap) {
			*cap = *cap ? *cap * 2 : 256;
			*es = xrealloc(*es, *cap * sizeof(**es));
		}
		Entry *e = &(*es)[n++];
		e->m = m;
		e->id = json_get_str(m, "_id");
		e->ts = chatlog_ts(json_get(m, "ts"));
		e->seq = seq0 + i;
	}
	return n;
}

/* drops all but the last line of each message id */
static size_t dedup(Entry *es, size_t n)
{
	qsort(es, n, sizeof(*es), by_id_seq);
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		if (es[i].id && i + 1 < n && es[i + 1].id && strcmp(es[i].id, es[i + 1].id) == 0) {
			json_free(es[i].m);
			continue;
		}
		es[k++] = es[i];
	}
	return k;
}

/* the newest max messages, newest first like loadHistory answers */
Json *chatlog_read(ChatLog *log, const LogRoom *r, size_t max)
{
	if (!log->dir || !r || max == 0)
		return NULL;
	Entry *es = NULL;
	size_t n = 0, cap = 0;
	Buf store;
	size_t nl;
	char *path = path_in(log, NULL, r->file, ".jsonl");
	char **lines = file_lines(path, max * 2, 1, &store, &nl);
	free(path);
	n = parse_lines(&es, n, &cap, lines, nl, 0);
	free(lines);
	buf_free(&store);
	n = dedup(es, n);
	if (n < max) {
		path = path_in(log, "old", r->file, ".jsonl");
		lines = file_lines(path, max - n, 0, &store, &nl);
		free(path);
		n = parse_lines(&es, n, &cap, lines, nl, 0);
		free(lines);
		buf_free(&store);
		n = dedup(es, n);
	}
	if (n == 0) {
		free(es);
		return NULL;
	}
	qsort(es, n, sizeof(*es), by_ts_desc);
	Json *arr = xcalloc(1, sizeof(*arr));
	arr->type = JSON_ARRAY;
	arr->len = n < max ? n : max;
	arr->items = xcalloc(arr->len, sizeof(*arr->items));
	for (size_t i = 0; i < n; i++) {
		if (i < arr->len)
			arr->items[i] = es[i].m;
		else
			json_free(es[i].m);
	}
	free(es);
	return arr;
}

static int idx_by_id(const void *pa, const void *pb)
{
	const LogIdx *a = pa, *b = pb;
	int c = strcmp(a->id ? a->id : "", b->id ? b->id : "");
	if (c)
		return c;
	if (a->old != b->old)
		return a->old ? -1 : 1;
	return a->off < b->off ? -1 : a->off > b->off;
}

static int idx_by_ts(const void *pa, const void *pb)
{
	const LogIdx *a = pa, *b = pb;
	if (a->ts != b->ts)
		return a->ts < b->ts ? -1 : 1;
	if (a->old != b->old)
		return a->old ? -1 : 1;
	return a->off < b->off ? -1 : a->off > b->off;
}

static void idx_reset(LogRoom *r)
{
	for (size_t i = 0; i < r->nidx; i++)
		free(r->idx[i].id);
	free(r->idx);
	r->idx = NULL;
	r->nidx = 0;
	r->idx_end[0] = r->idx_end[1] = 0;
}

/* indexes the complete lines added to the room's file since the last call, returns how many */
static size_t idx_scan(ChatLog *log, LogRoom *r, int old, size_t *cap)
{
	char *path = path_in(log, old ? "old" : NULL, r->file, ".jsonl");
	FILE *f = fopen(path, "r");
	free(path);
	if (!f)
		return 0;
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	long start = r->idx_end[old];
	if (size <= start) {
		fclose(f);
		return 0;
	}
	Buf b;
	buf_init(&b);
	buf_reserve(&b, (size_t)(size - start) + 1);
	fseek(f, start, SEEK_SET);
	b.len = fread(b.data, 1, (size_t)(size - start), f);
	b.data[b.len] = '\0';
	fclose(f);
	size_t added = 0;
	char *p = b.data, *end = b.data + b.len;
	char *nl;
	while (p < end && (nl = memchr(p, '\n', (size_t)(end - p))) != NULL) {
		Json *m = json_parse(p, (size_t)(nl - p));
		if (m && m->type == JSON_OBJECT) {
			if (r->nidx == *cap) {
				*cap = *cap ? *cap * 2 : 1024;
				r->idx = xrealloc(r->idx, *cap * sizeof(*r->idx));
			}
			LogIdx *e = &r->idx[r->nidx++];
			const char *id = json_get_str(m, "_id");
			e->id = id ? xstrdup(id) : NULL;
			e->ts = chatlog_ts(json_get(m, "ts"));
			e->off = start + (long)(p - b.data);
			e->len = (long)(nl - p);
			e->old = old;
			added++;
		}
		json_free(m);
		p = nl + 1;
	}
	r->idx_end[old] = start + (long)(p - b.data);
	buf_free(&b);
	return added;
}

/* keeps the last line of each message id, a line in the main file wins over one in old/ */
static void idx_update(ChatLog *log, LogRoom *r)
{
	size_t cap = r->nidx;
	size_t added = idx_scan(log, r, 0, &cap) + idx_scan(log, r, 1, &cap);
	if (!added)
		return;
	qsort(r->idx, r->nidx, sizeof(*r->idx), idx_by_id);
	size_t k = 0;
	for (size_t i = 0; i < r->nidx; i++) {
		LogIdx *e = &r->idx[i];
		if (e->id && i + 1 < r->nidx && r->idx[i + 1].id && strcmp(e->id, r->idx[i + 1].id) == 0) {
			free(e->id);
			continue;
		}
		r->idx[k++] = *e;
	}
	r->nidx = k;
	qsort(r->idx, r->nidx, sizeof(*r->idx), idx_by_ts);
}

/* the newest max messages older than before (ms), newest first like loadHistory answers */
Json *chatlog_read_before(ChatLog *log, LogRoom *r, long long before, size_t max)
{
	if (!log->dir || !r || max == 0)
		return NULL;
	idx_update(log, r);
	size_t lo = 0, hi = r->nidx;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (r->idx[mid].ts < before)
			lo = mid + 1;
		else
			hi = mid;
	}
	if (lo == 0)
		return NULL;
	size_t n = lo < max ? lo : max;
	FILE *f[2] = { NULL, NULL };
	for (int k = 0; k < 2; k++) {
		char *path = path_in(log, k ? "old" : NULL, r->file, ".jsonl");
		f[k] = fopen(path, "r");
		free(path);
	}
	Json *arr = xcalloc(1, sizeof(*arr));
	arr->type = JSON_ARRAY;
	arr->items = xcalloc(n, sizeof(*arr->items));
	Buf line;
	buf_init(&line);
	int stale = 0;
	for (size_t i = 0; i < n; i++) {
		const LogIdx *e = &r->idx[lo - 1 - i];
		FILE *fp = f[e->old];
		Json *m = NULL;
		if (fp) {
			line.len = 0;
			buf_reserve(&line, (size_t)e->len + 1);
			fseek(fp, e->off, SEEK_SET);
			line.len = fread(line.data, 1, (size_t)e->len, fp);
			m = line.len == (size_t)e->len ? json_parse(line.data, line.len) : NULL;
		}
		if (m && m->type == JSON_OBJECT)
			arr->items[arr->len++] = m;
		else {
			json_free(m);
			stale = 1;
		}
	}
	buf_free(&line);
	for (int k = 0; k < 2; k++)
		if (f[k])
			fclose(f[k]);
	if (stale)
		idx_reset(r);
	if (arr->len == 0) {
		json_free(arr);
		return NULL;
	}
	return arr;
}

char *chatlog_user(const ChatLog *log)
{
	if (!log->dir)
		return NULL;
	char *path = path_in(log, NULL, "user", "");
	Buf b;
	char *user = NULL;
	if (slurp(path, &b) == 0 && b.data) {
		b.data[strcspn(b.data, "\r\n")] = '\0';
		if (*b.data)
			user = xstrdup(b.data);
	}
	buf_free(&b);
	free(path);
	return user;
}

void chatlog_set_user(const ChatLog *log, const char *user)
{
	if (!log->dir || !user)
		return;
	char *old = chatlog_user(log);
	if (!old || strcmp(old, user) != 0) {
		Buf b;
		buf_init(&b);
		buf_printf(&b, "%s\n", user);
		char *path = path_in(log, NULL, "user", "");
		write_file(path, &b);
		free(path);
		buf_free(&b);
	}
	free(old);
}

int chatlog_save(const ChatLog *log)
{
	if (!log->dir)
		return 0;
	Buf b;
	buf_init(&b);
	for (size_t i = 0; i < log->nrooms; i++) {
		const LogRoom *r = &log->rooms[i];
		buf_printf(&b, "%s %lld %lld %lld %d %s", r->rid, r->synced, r->oldest, r->count, r->done, r->file);
		char type[2] = { r->type, '\0' };
		put_field(&b, type);
		put_field(&b, r->open ? "1" : "0");
		put_field(&b, r->name);
		put_field(&b, r->fname);
		put_field(&b, r->topic);
		put_field(&b, r->fav ? "1" : "0");
		buf_putc(&b, '\n');
	}
	char *path = path_in(log, NULL, "rooms", "");
	int ret = write_file(path, &b);
	free(path);
	buf_free(&b);
	return ret;
}

LogFile *chatlog_next_file(ChatLog *log, int backfill)
{
	for (int pass = 0; pass <= backfill; pass++)
		for (size_t i = 0; i < log->nfiles; i++)
			if (!log->files[i].failed && log->files[i].backfill == pass)
				return &log->files[i];
	return NULL;
}

void chatlog_file_done(ChatLog *log, const char *link)
{
	for (size_t i = 0; i < log->nfiles; i++) {
		if (strcmp(log->files[i].link, link) != 0)
			continue;
		free(log->files[i].link);
		free(log->files[i].path);
		memmove(&log->files[i], &log->files[i + 1], (log->nfiles - i - 1) * sizeof(*log->files));
		log->nfiles--;
		save_files(log);
		return;
	}
}

int chatlog_file_partial(ChatLog *log, const char *link)
{
	for (size_t i = 0; i < log->nfiles; i++) {
		if (strcmp(log->files[i].link, link) != 0)
			continue;
		LogFile f = log->files[i];
		f.tries++;
		memmove(&log->files[i], &log->files[i + 1], (log->nfiles - i - 1) * sizeof(*log->files));
		log->files[log->nfiles - 1] = f;
		save_files(log);
		return f.tries;
	}
	return 0;
}

void chatlog_file_give_up(ChatLog *log, const char *link)
{
	for (size_t i = 0; i < log->nfiles; i++) {
		if (strcmp(log->files[i].link, link) != 0)
			continue;
		char *path = path_in(log, NULL, "files.failed", "");
		FILE *f = fopen(path, "a");
		if (f) {
			fprintf(f, "%s\t%s\n", link, log->files[i].path);
			fclose(f);
		}
		free(path);
		break;
	}
	chatlog_file_done(log, link);
}

int chatlog_backfill_open(const LogRoom *r, int to_join)
{
	if (r->done || r->synced == 0 || r->oldest <= 0)
		return 0;
	return !to_join || (r->joined > 0 && r->oldest > r->joined);
}

int chatlog_needs_fill(const LogRoom *r)
{
	return r->lm < 0 || r->lm > r->synced;
}

/* rooms the running gap fill still has to fetch, the current one included */
size_t chatlog_fill_left(const ChatLog *log)
{
	size_t n = 0;
	for (size_t i = log->fill_next; i < log->nrooms; i++)
		n += !log->rooms[i].filled && chatlog_needs_fill(&log->rooms[i]);
	return n;
}

const char *chatlog_room_label(const LogRoom *r, char *buf, size_t n)
{
	const char *name = r->name && *r->name ? r->name : r->rid;
	snprintf(buf, n, "%s%s", r->type == 'd' ? "" : "#", name);
	return buf;
}

/* messages logged and messages on the server, a finished room counts as complete */
void chatlog_progress(const ChatLog *log, int to_join, long long *have, long long *total, int *open)
{
	for (size_t i = 0; i < log->nrooms; i++) {
		const LogRoom *r = &log->rooms[i];
		if (r->msgs <= 0)
			continue;
		int complete = r->done || (to_join && (r->joined == 0 || (r->oldest > 0 && r->oldest <= r->joined)));
		*total += r->msgs;
		*have += complete ? r->msgs : r->count < r->msgs ? r->count : r->msgs;
		if (!complete)
			(*open)++;
	}
}
