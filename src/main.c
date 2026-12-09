#include "app.h"
#include "config.h"
#include "fetcher.h"
#include "files.h"
#include "net.h"
#include "preview.h"
#include "rc.h"
#include "ui.h"
#include "util.h"

#define ASCIIRC_VERSION "1.7.5"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

static volatile sig_atomic_t got_term;

static void on_term(int sig)
{
	(void)sig;
	got_term = 1;
}

static void usage(FILE *f)
{
	fputs("usage: asciirc [-S name] [-s server] [-i user_id] [-t token] [-u username] [-c config] [-k] [-v]\n"
	      "\n"
	      "  -S name      connect only to the server [name] of the config file\n"
	      "  -s server    server URL, e.g. https://chat.example.com\n"
	      "  -i user_id   user id belonging to a personal access token\n"
	      "  -t token     personal access token (prefer ASCIIRC_TOKEN or the config file)\n"
	      "  -u username  log in with username and password instead of a token\n"
	      "  -c config    config file (default: $XDG_CONFIG_HOME/asciirc/config)\n"
	      "  -k           do not verify TLS certificates\n"
	      "  -v           print the version\n"
	      "\n"
	      "Environment: ASCIIRC_SERVER, ASCIIRC_USER_ID, ASCIIRC_TOKEN, ASCIIRC_USERNAME,\n"
	      "             ASCIIRC_LOGS, ASCIIRC_BACKFILL, ASCIIRC_BACKFILL_LIMIT\n"
	      "Config file lines: server = ..., user_id = ..., token = ..., username = ...,\n"
	      "                   insecure = 1, nicks = name|username, theme = name,\n"
	      "                   logs = path|off, backfill = on, backfill_limit = joined|all,\n"
	      "                   backfill_delay = seconds\n"
	      "Several servers: put each one's lines below a [name] line.\n",
	      f);
}

static char *default_config_path(void)
{
	Buf b;
	buf_init(&b);
	const char *xdg = getenv("XDG_CONFIG_HOME");
	const char *home = getenv("HOME");
	if (xdg && *xdg)
		buf_printf(&b, "%s/asciirc/config", xdg);
	else if (home)
		buf_printf(&b, "%s/.config/asciirc/config", home);
	else
		return NULL;
	return buf_steal(&b);
}

static char *read_password(const char *prompt)
{
	int fd = open("/dev/tty", O_RDWR);
	if (fd < 0)
		return NULL;
	struct termios old, t;
	int have_tty = tcgetattr(fd, &old) == 0;
	if (have_tty) {
		t = old;
		t.c_lflag &= ~(tcflag_t)ECHO;
		tcsetattr(fd, TCSAFLUSH, &t);
	}
	if (write(fd, prompt, strlen(prompt)) < 0) {
	}
	char buf[512];
	size_t n = 0;
	for (;;) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r <= 0 || c == '\n' || c == '\r')
			break;
		if (n < sizeof(buf) - 1)
			buf[n++] = c;
	}
	buf[n] = '\0';
	if (have_tty)
		tcsetattr(fd, TCSAFLUSH, &old);
	if (write(fd, "\n", 1) < 0) {
	}
	close(fd);
	char *p = xstrdup(buf);
	memset(buf, 0, sizeof(buf));
	return p;
}

static void prompt_edit(char *t, size_t cap, const Key *k)
{
	size_t len = strlen(t);
	if (k->type == K_CHAR && len + strlen(k->utf8) < cap) {
		strcat(t, k->utf8);
	} else if (k->type == K_BACKSPACE) {
		while (len > 0 && ((unsigned char)t[len - 1] & 0xc0) == 0x80)
			len--;
		if (len > 0)
			len--;
		t[len] = '\0';
	} else if (k->type == K_CTRL && k->c == 'u') {
		t[0] = '\0';
	}
}

static void handle_goto_key(App *app, const Key *k)
{
	switch (k->type) {
	case K_ENTER:
		app->goto_active = 0;
		if (app->goto_match >= 0)
			app_switch(app, (size_t)app->goto_match);
		return;
	case K_ESC:
		app->goto_active = 0;
		return;
	case K_TAB:
		app_goto_cycle(app, 1);
		return;
	case K_BTAB:
		app_goto_cycle(app, -1);
		return;
	case K_CTRL:
		if (k->c == 'g' || k->c == 'c') {
			app->goto_active = 0;
			return;
		}
		break;
	default:
		break;
	}
	prompt_edit(app->goto_text, sizeof(app->goto_text), k);
	app_goto_update(app);
}

static void handle_react_key(App *app, const Key *k)
{
	switch (k->type) {
	case K_ENTER:
		app_react_send(app);
		return;
	case K_ESC:
		app->react_active = 0;
		return;
	case K_TAB:
		app_react_cycle(app, 1);
		return;
	case K_BTAB:
		app_react_cycle(app, -1);
		return;
	case K_CTRL:
		if (k->c == 'r' || k->c == 'c') {
			app_select_end(app);
			return;
		}
		break;
	default:
		break;
	}
	prompt_edit(app->react_text, sizeof(app->react_text), k);
	app_react_update(app);
}

static void handle_select_key(App *app, const Key *k)
{
	const char *c = k->type == K_CHAR ? k->utf8 : "";
	if (k->type == K_UP || strcmp(c, "k") == 0)
		app_select_move(app, -1);
	else if (k->type == K_DOWN || strcmp(c, "j") == 0)
		app_select_move(app, 1);
	else if (k->type == K_PGUP || k->type == K_PGDN)
		for (int i = 0; i < 10; i++)
			app_select_move(app, k->type == K_PGUP ? -1 : 1);
	else if (k->type == K_ENTER || strcmp(c, "r") == 0)
		app_reply_start(app);
	else if (strcmp(c, "+") == 0)
		app_react_start(app);
	else if (strcmp(c, "o") == 0)
		app_attachment_open(app);
	else if (k->type == K_ESC || strcmp(c, "q") == 0 || (k->type == K_CTRL && (k->c == 'r' || k->c == 'c')))
		app_select_end(app);
}

static void handle_view_key(App *app, const Key *k)
{
	const char *c = k->type == K_CHAR ? k->utf8 : "";
	if (strcmp(c, "n") == 0 || k->type == K_RIGHT || k->type == K_TAB)
		app_view_step(app, 1);
	else if (strcmp(c, "p") == 0 || k->type == K_LEFT || k->type == K_BTAB)
		app_view_step(app, -1);
	else if (strcmp(c, "d") == 0)
		app_view_save(app, 0);
	else if (strcmp(c, "o") == 0)
		app_view_save(app, 1);
	else if (strcmp(c, "q") == 0 || k->type == K_ESC)
		app_view_close(app);
	else if (k->type == K_CTRL && (k->c == 'r' || k->c == 'c'))
		app_select_end(app);
	else if (k->type == K_CTRL && k->c == 'l')
		app->view_dirty = 1;
}

static void handle_search_key(App *app, const Key *k)
{
	if (k->type == K_ENTER || k->type == K_ESC || (k->type == K_CTRL && k->c == 'c')) {
		app->search_active = 0;
		if (k->type != K_ENTER) {
			app->search_text[0] = '\0';
			app->search_hit = 0;
			app->search_failed = 0;
		}
		return;
	}
	prompt_edit(app->search_text, sizeof(app->search_text), k);
	app->search_hit = 0;
	app->search_failed = 0;
	if (app->search_text[0])
		app_search(app, -1);
}

static void handle_scroll_key(App *app, const Key *k, int page)
{
	Window *w = app->wins[app->cur];
	const char *c = k->type == K_CHAR ? k->utf8 : "";
	int ctrl = k->type == K_CTRL ? k->c : 0;
	if (k->type == K_UP || strcmp(c, "k") == 0 || ctrl == 'y')
		w->scroll += 1;
	else if (k->type == K_DOWN || strcmp(c, "j") == 0 || ctrl == 'e')
		w->scroll -= 1;
	else if (ctrl == 'u')
		w->scroll += page;
	else if (ctrl == 'd')
		w->scroll -= page;
	else if (k->type == K_PGUP || ctrl == 'b')
		w->scroll += 2 * page;
	else if (k->type == K_PGDN || ctrl == 'f' || strcmp(c, " ") == 0)
		w->scroll -= 2 * page;
	else if (k->type == K_HOME || strcmp(c, "g") == 0)
		w->scroll = 1 << 30;
	else if (k->type == K_END || strcmp(c, "G") == 0)
		w->scroll = 0;
	else if (strcmp(c, "/") == 0) {
		app->search_active = 1;
		app->search_text[0] = '\0';
		app->search_hit = 0;
		app->search_failed = 0;
	} else if (strcmp(c, "n") == 0 && app->search_text[0])
		app_search(app, -1);
	else if (strcmp(c, "N") == 0 && app->search_text[0])
		app_search(app, 1);
	else if (k->type == K_ESC || strcmp(c, "q") == 0 || ctrl == 's' || ctrl == 'c')
		app_scroll_end(app);
	if (w->scroll < 0)
		w->scroll = 0;
}

static void handle_side_filter_key(App *app, const Key *k)
{
	int ctrl = k->type == K_CTRL ? k->c : 0;
	if (k->type == K_ENTER) {
		app->side_filtering = 0;
	} else if (k->type == K_ESC || ctrl == 'c') {
		app->side_filtering = 0;
		app->side_filter[0] = '\0';
		app_side_filter_update(app);
	} else if (k->type == K_UP || ctrl == 'p') {
		app_side_move(app, -1);
	} else if (k->type == K_DOWN || ctrl == 'n') {
		app_side_move(app, 1);
	} else if (k->type == K_TAB || k->type == K_BTAB) {
		app_side_kind(app, k->type == K_TAB ? 1 : -1);
	} else {
		prompt_edit(app->side_filter, sizeof(app->side_filter), k);
		app_side_filter_update(app);
	}
}

static void handle_side_key(App *app, const Key *k, int page)
{
	if (app->side_filtering) {
		handle_side_filter_key(app, k);
		return;
	}
	const char *c = k->type == K_CHAR ? k->utf8 : "";
	int ctrl = k->type == K_CTRL ? k->c : 0;
	if (k->type == K_UP || strcmp(c, "k") == 0 || ctrl == 'p')
		app_side_move(app, -1);
	else if (k->type == K_DOWN || strcmp(c, "j") == 0 || ctrl == 'n')
		app_side_move(app, 1);
	else if (k->type == K_PGUP || ctrl == 'u')
		app_side_move(app, -page);
	else if (k->type == K_PGDN || ctrl == 'd')
		app_side_move(app, page);
	else if (k->type == K_HOME || strcmp(c, "g") == 0)
		app_side_move(app, -(1L << 30));
	else if (k->type == K_END || strcmp(c, "G") == 0)
		app_side_move(app, 1L << 30);
	else if (k->type == K_ENTER || k->type == K_RIGHT || strcmp(c, "l") == 0)
		app_side_open(app);
	else if (strcmp(c, " ") == 0)
		app_switch(app, app->side_cursor);
	else if (strcmp(c, "f") == 0 || strcmp(c, "F") == 0)
		app_side_fav(app);
	else if (strcmp(c, "/") == 0) {
		app->side_filtering = 1;
		app->side_filter[0] = '\0';
		app_side_filter_update(app);
	} else if (k->type == K_TAB || k->type == K_BTAB)
		app_side_kind(app, k->type == K_TAB ? 1 : -1);
	else if (ctrl == 'b')
		app_sidebar_toggle(app);
	else if (k->type == K_ESC && app->side_filter[0]) {
		app->side_filter[0] = '\0';
		app_side_filter_update(app);
	} else if (k->type == K_ESC || strcmp(c, "q") == 0 || ctrl == 'l' || ctrl == 'c')
		app_side_leave(app);
}

static void compose(App *app)
{
	char *text;
	char err[256];
	int r = ui_edit(app->input.text, &text, err, sizeof(err));
	if (r < 0)
		app_error(app, app->wins[app->cur], "%s", err);
	else if (r > 0 && strlen(text) >= INPUT_MAX)
		app_error(app, app->wins[app->cur], "Message too long (at most %d bytes)", INPUT_MAX - 1);
	else if (r > 0)
		ui_input_set(&app->input, text);
	free(text);
}

static int prompt_active(const App *app)
{
	return app->goto_active || app->react_active || app->sel_id || app->scroll_mode || app->upload_n ||
	       app->view_active || app->side_focus;
}

static void handle_key(App *app, const Key *k);

static void end_paste(App *app)
{
	char *text = app->paste.data ? app->paste.data : "";
	app->pasting = 0;
	if (prompt_active(app)) {
		Key keys[512];
		size_t nk = ui_parse_keys(text, strlen(text), keys, sizeof(keys) / sizeof(keys[0]));
		for (size_t i = 0; i < nk; i++)
			if (keys[i].type == K_CHAR)
				handle_key(app, &keys[i]);
	} else {
		app_paste(app, text);
	}
	buf_free(&app->paste);
	app->dirty = 1;
}

static void add_paste(App *app, const Key *k)
{
	if (app->paste.len > 4 * INPUT_MAX)
		return;
	if (k->type == K_CHAR)
		buf_puts(&app->paste, k->utf8);
	else if (k->type == K_ENTER || (k->type == K_CTRL && k->c == 'j'))
		buf_putc(&app->paste, '\n');
	else if (k->type == K_TAB)
		buf_putc(&app->paste, '\t');
}

static void handle_key(App *app, const Key *k)
{
	Window *w = app->wins[app->cur];
	if (k->type == K_PASTE_START) {
		buf_free(&app->paste);
		app->pasting = 1;
		return;
	}
	if (app->pasting) {
		if (k->type == K_PASTE_END)
			end_paste(app);
		else
			add_paste(app, k);
		return;
	}
	if (app->upload_n) {
		app_upload_answer(app, k->type == K_CHAR && (strcmp(k->utf8, "y") == 0 || strcmp(k->utf8, "Y") == 0));
		return;
	}
	int page = (ui_rows() - 3) / 2;
	if (page < 1)
		page = 1;
	if (k->type != K_TAB && k->type != K_BTAB)
		app_tab_reset(app);
	if (prompt_active(app)) {
		if (app->view_active)
			handle_view_key(app, k);
		else if (app->side_focus)
			handle_side_key(app, k, page);
		else if (app->goto_active)
			handle_goto_key(app, k);
		else if (app->react_active)
			handle_react_key(app, k);
		else if (app->sel_id)
			handle_select_key(app, k);
		else if (app->search_active)
			handle_search_key(app, k);
		else
			handle_scroll_key(app, k, page);
		app->dirty = 1;
		return;
	}
	switch (k->type) {
	case K_ESC:
		if (app->reply_tmid)
			app_reply_cancel(app);
		break;
	case K_ENTER: {
		if (w->scroll > 0) {
			w->scroll = 0;
			break;
		}
		char *line = xstrdup(app->input.text);
		ui_input_push_history(&app->input, line);
		ui_input_set(&app->input, "");
		app->input.hpos = app->input.nhistory;
		w->scroll = 0;
		app_submit(app, line);
		free(line);
		break;
	}
	case K_PGUP:
		w->scroll += page;
		break;
	case K_PGDN:
		w->scroll -= page;
		if (w->scroll < 0)
			w->scroll = 0;
		break;
	case K_TAB:
		app_tab_complete(app, 1);
		break;
	case K_BTAB:
		app_tab_complete(app, -1);
		break;
	case K_ALT: {
		static const char *keys = "1234567890qwertyuio";
		const char *p = k->c ? strchr(keys, k->c) : NULL;
		if (k->c == 'a')
			app_jump_activity(app);
		else if (k->c == 'b' || k->c == 'B')
			app_sidebar_toggle(app);
		else if (p)
			app_switch(app, (size_t)(p - keys));
		break;
	}
	case K_CTRL:
		if (k->c == 'n')
			app_switch(app, (app->cur + 1) % app->nwins);
		else if (k->c == 'p')
			app_switch(app, (app->cur + app->nwins - 1) % app->nwins);
		else if (k->c == 'l')
			ui_redraw_all();
		else if (k->c == 'g') {
			app->goto_active = 1;
			app->goto_text[0] = '\0';
			app_goto_update(app);
		} else if (k->c == 'x')
			app_jump_activity(app);
		else if (k->c == 'b')
			app_sidebar_toggle(app);
		else if (k->c == 'h')
			app_side_focus(app);
		else if (k->c == 'r')
			app_select_start(app);
		else if (k->c == 's')
			app_scroll_start(app);
		else if (k->c == 'o' || k->c == 'm')
			compose(app);
		else if (k->c == 'k')
			w->scroll += 1;
		else if (k->c == 'j')
			w->scroll = w->scroll > 1 ? w->scroll - 1 : 0;
		else if (k->c == 'u')
			w->scroll += page;
		else if (k->c == 'd')
			w->scroll = w->scroll > page ? w->scroll - page : 0;
		else
			ui_input_key(&app->input, k);
		break;
	default:
		ui_input_key(&app->input, k);
		break;
	}
	app->dirty = 1;
}

/* bytes at the end of a read that start a CSI sequence or UTF-8 character
   continuing in the next read, a lone ESC is a key press and not held back */
static size_t incomplete_tail(const char *buf, size_t n)
{
	size_t q = n;
	while (q > 0 && n - q < 3 && ((unsigned char)buf[q - 1] & 0xc0) == 0x80)
		q--;
	if (q > 0 && (unsigned char)buf[q - 1] >= 0xc0) {
		unsigned char c = (unsigned char)buf[q - 1];
		size_t need = (c & 0xe0) == 0xc0 ? 2 : (c & 0xf0) == 0xe0 ? 3 : 4;
		return n - (q - 1) < need ? n - (q - 1) : 0;
	}
	q = n;
	while (q > 0 && n - q < 32 && ((buf[q - 1] >= '0' && buf[q - 1] <= '9') || buf[q - 1] == ';' || buf[q - 1] == ':'))
		q--;
	if (q >= 2 && buf[q - 1] == '[' && buf[q - 2] == 0x1b)
		return n - (q - 2);
	return 0;
}

static int run(App *app)
{
	static char inbuf[16384];
	size_t inlen = 0;
	struct pollfd *fds = xcalloc(app->nservers + 2, sizeof(*fds));
	Server **owner = xcalloc(app->nservers + 2, sizeof(*owner));
	int ret = 0;
	ui_draw(app);
	while (!app->quit && !got_term) {
		nfds_t nfds = 0;
		fds[nfds].fd = STDIN_FILENO;
		fds[nfds].events = POLLIN;
		nfds++;
		for (size_t i = 0; i < app->nservers; i++) {
			int fd = rc_ddp_fd(&app->servers[i]->rc);
			if (fd < 0)
				continue;
			fds[nfds].fd = fd;
			fds[nfds].events = POLLIN;
			owner[nfds] = app->servers[i];
			nfds++;
		}
		nfds_t fetch_idx = 0;
		if (fetch_fd(app) >= 0) {
			fetch_idx = nfds;
			fds[nfds].fd = fetch_fd(app);
			fds[nfds].events = POLLIN;
			owner[nfds] = NULL;
			nfds++;
		}

		long long now = now_ms();
		long long timeout = 60000 - now % 60000 + 10;
		long long next = app_next_timer(app);
		if (next >= 0 && next - now < timeout)
			timeout = next - now < 0 ? 0 : next - now;
		if (ui_sync_busy(app) && timeout > SPIN_MS - now % SPIN_MS)
			timeout = SPIN_MS - now % SPIN_MS;
		if (preview_pending(app) || app_older_pending(app))
			timeout = 0;
		int r = poll(fds, nfds, (int)timeout);
		if (r < 0 && errno != EINTR) {
			ret = -1;
			break;
		}

		if (ui_check_resize())
			app->dirty = 1;
		if (r > 0 && (fds[0].revents & (POLLIN | POLLHUP))) {
			ssize_t n = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen);
			if (n <= 0)
				break;
			size_t total = inlen + (size_t)n;
			size_t keep = incomplete_tail(inbuf, total);
			Key keys[4096];
			size_t nk = ui_parse_keys(inbuf, total - keep, keys, sizeof(keys) / sizeof(keys[0]));
			memmove(inbuf, inbuf + total - keep, keep);
			inlen = keep;
			for (size_t i = 0; i < nk && !app->quit; i++)
				handle_key(app, &keys[i]);
		}
		for (nfds_t i = 1; r > 0 && i < nfds; i++) {
			if (!fds[i].revents)
				continue;
			if (i == fetch_idx)
				fetch_readable(app);
			else
				app_ddp_readable(app, owner[i]);
		}
		app_ddp_tick(app);
		if (r == 0 && app_older_pending(app))
			app_load_older(app);
		else if (r == 0 && preview_pending(app))
			preview_fetch(app);
		else if (r == 0)
			app->dirty = 1;
		if (app->dirty && !app->quit) {
			ui_draw(app);
			app->dirty = 0;
		}
	}
	free(fds);
	free(owner);
	return ret;
}

/* RC_UNREACHABLE leaves the password in *pw for a later login */
static int login(const ServerConfig *sc, int several, Rc *rc, char **pw, char *err, size_t errlen)
{
	*pw = NULL;
	memset(rc, 0, sizeof(*rc));
	rc->ws.closed = 1;
	Url url;
	if (url_parse(sc->server, &url) < 0) {
		snprintf(err, errlen, "invalid server URL: %s", sc->server);
		return RC_REFUSED;
	}
	url.insecure = sc->insecure;
	rc_init(rc, &url);
	if (sc->token) {
		if (!sc->user_id) {
			snprintf(err, errlen, "a personal access token also needs the user id (user_id, -i or ASCIIRC_USER_ID)");
			return RC_REFUSED;
		}
		rc->user_id = xstrdup(sc->user_id);
		rc->token = xstrdup(sc->token);
		return rc_login(rc, NULL, NULL, err, errlen);
	} else if (sc->username) {
		char prompt[300];
		if (several)
			snprintf(prompt, sizeof(prompt), "Password for %s on %s: ", sc->username, sc->name);
		else
			snprintf(prompt, sizeof(prompt), "Password: ");
		*pw = read_password(prompt);
		if (!*pw) {
			snprintf(err, errlen, "cannot read password");
			return RC_REFUSED;
		}
		int r = rc_login(rc, sc->username, *pw, err, errlen);
		if (r != RC_UNREACHABLE) {
			memset(*pw, 0, strlen(*pw));
			free(*pw);
			*pw = NULL;
		}
		return r;
	}
	snprintf(err, errlen, "no credentials, give a user id and token or a username");
	return RC_REFUSED;
}

int main(int argc, char **argv)
{
	setlocale(LC_CTYPE, "");

	Config cfg;
	memset(&cfg, 0, sizeof(cfg));
	ServerConfig ov;
	memset(&ov, 0, sizeof(ov));
	const char *config_path = NULL, *select = NULL;
	ov.server = getenv("ASCIIRC_SERVER");
	ov.user_id = getenv("ASCIIRC_USER_ID");
	ov.token = getenv("ASCIIRC_TOKEN");
	ov.username = getenv("ASCIIRC_USERNAME");
	int c, opt_t = 0, opt_u = 0;
	while ((c = getopt(argc, argv, "S:s:i:t:u:c:khv")) != -1) {
		switch (c) {
		case 'S': select = optarg; break;
		case 's': ov.server = optarg; break;
		case 'i': ov.user_id = optarg; break;
		case 't': ov.token = optarg; opt_t = 1; break;
		case 'u': ov.username = optarg; opt_u = 1; break;
		case 'c': config_path = optarg; break;
		case 'k': ov.insecure = 1; break;
		case 'h': usage(stdout); return 0;
		case 'v': puts("asciirc " ASCIIRC_VERSION); return 0;
		default: usage(stderr); return 2;
		}
	}
	if (optind < argc) {
		usage(stderr);
		return 2;
	}
	if (opt_u && !opt_t)
		ov.token = NULL;

	if (config_path) {
		if (config_load(&cfg, config_path, 1) < 0)
			return 1;
	} else {
		char *p = default_config_path();
		if (p)
			config_load(&cfg, p, 0);
		free(p);
	}
	char err[512];
	if (config_apply(&cfg, select, &ov, err, sizeof(err)) < 0) {
		fprintf(stderr, "asciirc: %s\n\n", err);
		usage(stderr);
		config_free(&cfg);
		return 2;
	}
	if (cfg.theme && ui_set_theme(cfg.theme) < 0) {
		fprintf(stderr, "asciirc: unknown theme '%s', available:", cfg.theme);
		for (size_t i = 0; ui_theme_at(i); i++)
			fprintf(stderr, " %s", ui_theme_at(i));
		fputc('\n', stderr);
		config_free(&cfg);
		return 2;
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_IGN;
	sigaction(SIGPIPE, &sa, NULL);
	sa.sa_handler = on_term;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);

	App app;
	app_init(&app);
	app.show_usernames = cfg.show_usernames;
	app.gfx = gfx_detect(cfg.images);
	app.preview_rows = cfg.previews ? atoi(cfg.previews) : 8;
	app.sidebar = cfg.sidebar;
	app.notify = !cfg.no_notify;
	if (cfg.sidebar_width > 0)
		app.sidebar_width = cfg.sidebar_width;
	app.downloads = downloads_dir(cfg.downloads);
	const char *env_logs = getenv("ASCIIRC_LOGS");
	const char *env_backfill = getenv("ASCIIRC_BACKFILL");
	char *logs = logs_dir(env_logs ? env_logs : cfg.logs);
	app.backfill = env_backfill ? strcmp(env_backfill, "1") == 0 || strcmp(env_backfill, "on") == 0 : cfg.backfill;
	const char *env_limit = getenv("ASCIIRC_BACKFILL_LIMIT");
	app.backfill_all = env_limit ? strcmp(env_limit, "all") == 0 : cfg.backfill_all;
	if (cfg.backfill_delay > 0)
		app.backfill_delay = cfg.backfill_delay * 1000LL;
	char **failed = xcalloc(cfg.nservers, sizeof(*failed));
	size_t nfailed = 0;
	for (size_t i = 0; i < cfg.nservers; i++) {
		ServerConfig *sc = &cfg.servers[i];
		ChatLog log;
		memset(&log, 0, sizeof(log));
		int lk = logs ? chatlog_open(&log, logs, sc->name, err, sizeof(err)) : 0;
		if (lk == CHATLOG_LOCKED) {
			Buf b;
			buf_init(&b);
			buf_printf(&b, "Not connecting to %s, its local history is %s", sc->name, err);
			failed[nfailed++] = buf_steal(&b);
			continue;
		}
		char log_err[256] = "";
		if (lk < 0)
			snprintf(log_err, sizeof(log_err), "%s", err);
		Rc rc;
		char *pw;
		int lr = login(sc, cfg.nservers > 1, &rc, &pw, err, sizeof(err));
		if (lr == RC_REFUSED) {
			Buf b;
			buf_init(&b);
			buf_printf(&b, cfg.nservers > 1 ? "Login failed for %s: %s" : "%.0sLogin failed: %s", sc->name, err);
			failed[nfailed++] = buf_steal(&b);
			rc_free(&rc);
			chatlog_free(&log);
			continue;
		}
		Server *srv = app_add_server(&app, sc->name, &rc);
		srv->log = log;
		if (log_err[0])
			app_error(&app, NULL, "No local history for %s: %s", srv->name, log_err);
		if (lr == RC_UNREACHABLE) {
			srv->down_err = xstrdup(err);
			srv->password = pw;
			srv->login_user = sc->username ? xstrdup(sc->username) : NULL;
		}
		for (size_t k = 0; k < cfg.nhighlights; k++)
			app_add_highlight(srv, cfg.highlights[k]);
		for (size_t k = 0; k < sc->nhighlights; k++)
			app_add_highlight(srv, sc->highlights[k]);
		if (!srv->rc.username)
			srv->rc.username = chatlog_user(&srv->log);
		if (!srv->rc.username && sc->username && !strchr(sc->username, '@'))
			srv->rc.username = xstrdup(sc->username);
	}
	free(logs);
	int rc = 1;
	if (app.nservers == 0) {
		for (size_t i = 0; i < nfailed; i++)
			fprintf(stderr, "asciirc: %s\n", failed[i]);
	} else if (ui_init() < 0) {
		fputs("asciirc: stdin and stdout must be a terminal\n", stderr);
	} else {
		atexit(ui_shutdown);
		for (size_t i = 0; i < nfailed; i++)
			app_error(&app, NULL, "%s", failed[i]);
		app_start(&app);
		rc = run(&app) < 0 ? 1 : 0;
		ui_shutdown();
	}
	for (size_t i = 0; i < nfailed; i++)
		free(failed[i]);
	free(failed);
	app_free(&app);
	config_free(&cfg);
	return rc;
}
