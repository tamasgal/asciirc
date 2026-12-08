#ifndef ASCIIRC_APP_H
#define ASCIIRC_APP_H

#include <stddef.h>
#include <sys/types.h>
#include <time.h>

#include "chatlog.h"
#include "image.h"
#include "rc.h"

typedef enum {
	LINE_MSG,
	LINE_ACTION,
	LINE_EVENT,
	LINE_INFO,
	LINE_ERROR
} LineKind;

typedef struct {
	char *name;
	char *link;
	char *thumb;
	char *mime;
	long long size;
	int width;
	int height;
} Attachment;

typedef struct {
	time_t ts;
	LineKind kind;
	char *nick;
	char *name;
	char *text;
	char *msgid;
	char *raw;
	char *tmid;
	size_t ctx_len;
	size_t meta_len;
	Attachment *atts;
	size_t natts;
	int highlight;
	int own;
} Line;

typedef enum {
	ACT_NONE,
	ACT_EVENT,
	ACT_MSG,
	ACT_HIGHLIGHT
} Activity;

typedef struct Server Server;

typedef struct {
	Server *srv;
	char *rid;
	char *name;
	char *label;
	char type;
	char *topic;
	Line *lines;
	size_t nlines;
	size_t cap;
	Activity activity;
	int unread;
	int unread_credit;
	int scroll;
	int history_loaded;
	unsigned history_call;
	unsigned names_call;
	unsigned older_call;
	int want_older;
	int older_done;
	int needs_read;
	int fav;
	time_t seen;
	time_t marker;
} Window;

static inline const char *win_label(const Window *w)
{
	return w->label ? w->label : w->name;
}

typedef struct {
	char *rid;
	char *name;
	char *fname;
	char type;
	int open;
	int fav;
	int unread;
	int mentions;
	int alert;
	time_t ls;
	long long ts;
} Subscription;

struct Server {
	struct App *app;
	char *name;
	Rc rc;
	Subscription *subs;
	size_t nsubs;
	int ever_ready;
	int subs_stale;
	char *login_user;
	char *password;
	char *down_err;
	long long reconnect_at;
	int reconnect_delay;
	long long lost_at;
	char **tctx_id;
	char **tctx_text;
	size_t ntctx;
	int tctx_budget;
	char **hl_words;
	size_t nhl_words;
	ChatLog log;
};

typedef enum {
	PREVIEW_PENDING,
	PREVIEW_READY,
	PREVIEW_FAILED
} PreviewState;

typedef struct {
	Server *srv;
	char *link;
	PreviewState state;
	Buf data;
	int width;
	int height;
	unsigned id;
	unsigned sent;
	unsigned long used;
} Preview;

#define INPUT_MAX 8192
#define HISTORY_MAX 100
#define SPIN_MS 250

typedef struct {
	char text[INPUT_MAX];
	size_t len;
	size_t cur;
	char *history[HISTORY_MAX];
	int nhistory;
	int hpos;
} Input;

typedef struct {
	pid_t pid;
	int fd;
	Server *srv;
	char *link;
	char *path;
	int backfill;
	Buf msg;
	long long back_at;
} Fetch;

typedef enum {
	SIDE_ALL,
	SIDE_CHANNELS,
	SIDE_DIRECT,
	SIDE_GROUPS,
	SIDE_FAVS,
	SIDE_KINDS
} SideKind;

typedef struct App {
	Server **servers;
	size_t nservers;
	Server *status_srv;
	Window **wins;
	size_t nwins;
	size_t cur;
	Input input;
	int quit;
	int dirty;
	int show_usernames;
	char **comp;
	char **comp_names;
	size_t ncomp;
	size_t comp_idx;
	size_t comp_start;
	size_t comp_len;
	int comp_mode;
	int goto_active;
	char goto_text[64];
	long goto_match;
	size_t *goto_list;
	size_t goto_n;
	size_t goto_idx;
	char *sel_id;
	char *reply_tmid;
	char *reply_to;
	int react_active;
	char react_text[64];
	const char **react_list;
	size_t react_n;
	size_t react_idx;
	int scroll_mode;
	int search_active;
	char search_text[64];
	size_t search_hit;
	int search_reveal;
	int search_failed;
	int pasting;
	Buf paste;
	char **upload_paths;
	size_t upload_n;
	Graphics gfx;
	char *downloads;
	int view_active;
	int view_dirty;
	size_t view_idx;
	char *view_name;
	Buf view_data;
	int view_w;
	int view_h;
	int preview_rows;
	int sidebar;
	int sidebar_width;
	int notify;
	int side_focus;
	int side_temp;
	int side_filtering;
	char side_filter[64];
	SideKind side_kind;
	size_t side_cursor;
	Preview **previews;
	size_t npreviews;
	unsigned preview_ids;
	unsigned long preview_frame;
	int preview_flush;
	int backfill;
	int backfill_all;
	long long backfill_delay;
	Fetch fetch;
} App;

static inline Server *win_server(const App *app, const Window *w)
{
	return w && w->srv ? w->srv : app->status_srv;
}

void app_init(App *app);
void app_free(App *app);
void app_info(App *app, Window *w, const char *fmt, ...);
void app_error(App *app, Window *w, const char *fmt, ...);
Server *app_add_server(App *app, const char *name, const Rc *rc);
void app_add_highlight(Server *srv, const char *word);
void app_start(App *app);
void app_switch(App *app, size_t idx);
void app_submit(App *app, const char *line);
void app_tab_complete(App *app, int dir);
void app_tab_reset(App *app);
void app_goto_update(App *app);
void app_goto_cycle(App *app, int dir);
void app_jump_activity(App *app);
void app_select_start(App *app);
void app_select_move(App *app, int dir);
void app_select_end(App *app);
void app_reply_start(App *app);
void app_reply_cancel(App *app);
void app_react_start(App *app);
void app_react_update(App *app);
void app_react_cycle(App *app, int dir);
void app_react_send(App *app);
void app_scroll_start(App *app);
void app_scroll_end(App *app);
void app_search(App *app, int dir);
void app_paste(App *app, const char *text);
void app_upload_answer(App *app, int yes);
void app_attachment_open(App *app);
void app_view_step(App *app, int dir);
void app_view_save(App *app, int open);
void app_view_close(App *app);
void app_sidebar_toggle(App *app);
void app_side_focus(App *app);
void app_side_leave(App *app);
void app_side_move(App *app, long delta);
void app_side_kind(App *app, int dir);
void app_side_filter_update(App *app);
void app_side_open(App *app);
void app_side_fav(App *app);
void app_ddp_tick(App *app);
void app_ddp_readable(App *app, Server *srv);
int app_older_pending(const App *app);
void app_load_older(App *app);
long long app_next_timer(const App *app);

#endif
