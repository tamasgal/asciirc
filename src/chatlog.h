#ifndef ASCIIRC_CHATLOG_H
#define ASCIIRC_CHATLOG_H

#include <stddef.h>

#include "json.h"
#include "util.h"

#define LOG_PAGE 100

typedef struct {
	char *id;
	unsigned long hash;
} LogSeen;

typedef struct {
	long long ts;
	long off;
	long len;
	int old;
	char *id;
} LogIdx;

typedef struct {
	char *rid;
	char *file;
	char type;
	int open;
	int fav;
	char *name;
	char *fname;
	char *topic;
	long long synced;
	long long oldest;
	long long count;
	int done;
	long long lm;
	long long msgs;
	long long joined;
	int filled;
	LogSeen *seen;
	size_t seen_pos;
	int seen_loaded;
	LogIdx *idx;
	size_t nidx;
	long idx_end[2];
} LogRoom;

typedef struct {
	char *link;
	char *path;
	int backfill;
	int failed;
	int tries;
} LogFile;

typedef struct {
	char *dir;
	int lock_fd;
	LogRoom *rooms;
	size_t nrooms;
	LogFile *files;
	size_t nfiles;
	size_t fill_next;
	unsigned fill_call;
	long long fill_end;
	long long ready_at;
	size_t fill_done;
	int fill_page;
	long long call_at;
	unsigned back_call;
	size_t back_room;
	long long back_at;
	long long back_delay;
} ChatLog;

#define CHATLOG_LOCKED (-2)
/* returns CHATLOG_LOCKED when another process has the directory open */
int chatlog_open(ChatLog *log, const char *base, const char *server, char *err, size_t errlen);
void chatlog_free(ChatLog *log);
LogRoom *chatlog_find(ChatLog *log, const char *rid);
LogRoom *chatlog_room(ChatLog *log, const char *rid, const char *name);
int chatlog_append(ChatLog *log, LogRoom *r, const Json *m, int backfill);
Json *chatlog_read(ChatLog *log, const LogRoom *r, size_t max);
Json *chatlog_read_before(ChatLog *log, LogRoom *r, long long before, size_t max);
void chatlog_set_str(char **dst, const char *v);
char *chatlog_user(const ChatLog *log);
void chatlog_set_user(const ChatLog *log, const char *user);
int chatlog_save(const ChatLog *log);
char *chatlog_file(const ChatLog *log, const char *link);
LogFile *chatlog_next_file(ChatLog *log, int backfill);
void chatlog_file_done(ChatLog *log, const char *link);
/* counts a download the server broke off and moves the file to the end of the queue, returns the count so far */
int chatlog_file_partial(ChatLog *log, const char *link);
/* drops a file from the queue and lists it in files.failed */
void chatlog_file_give_up(ChatLog *log, const char *link);
/* the full history download has more to fetch, with to_join only back to the join time */
int chatlog_backfill_open(const LogRoom *r, int to_join);
int chatlog_needs_fill(const LogRoom *r);
size_t chatlog_fill_left(const ChatLog *log);
const char *chatlog_room_label(const LogRoom *r, char *buf, size_t n);
void chatlog_progress(const ChatLog *log, int to_join, long long *have, long long *total, int *open);
long long chatlog_ts(const Json *v);

#endif
