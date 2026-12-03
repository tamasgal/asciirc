#include "fetcher.h"
#include "files.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define FETCH_TRIES 3

/* runs in the forked child: downloads to <path>.part, renames it when complete, reports "status error" on failure */
static void child(Server *srv, const char *link, const char *path, int wfd)
{
	signal(SIGTERM, SIG_DFL);
	signal(SIGHUP, SIG_DFL);
	signal(SIGINT, SIG_DFL);
	char err[512] = "";
	int status = 0;
	char *dir = xstrdup(path);
	char *slash = strrchr(dir, '/');
	if (slash)
		*slash = '\0';
	Buf part;
	buf_init(&part);
	buf_printf(&part, "%s.part", path);
	if (mkdir_p(dir) < 0) {
		snprintf(err, sizeof(err), "cannot create %s: %s", dir, strerror(errno));
	} else {
		int fd = open(part.data, O_WRONLY | O_CREAT | O_TRUNC, 0600);
		if (fd < 0) {
			snprintf(err, sizeof(err), "cannot write %s: %s", part.data, strerror(errno));
		} else {
			int r = rc_fetch_fd(&srv->rc, link, fd, &status, err, sizeof(err));
			if (close(fd) != 0 && r == 0) {
				snprintf(err, sizeof(err), "write failed: %s", strerror(errno));
				r = -1;
			}
			if (r == 0 && rename(part.data, path) < 0) {
				snprintf(err, sizeof(err), "cannot rename: %s", strerror(errno));
				r = -1;
			}
			if (r < 0) {
				if (!err[0])
					snprintf(err, sizeof(err), "download failed");
				unlink(part.data);
			}
		}
	}
	if (err[0]) {
		char msg[600];
		int n = snprintf(msg, sizeof(msg), "%d %s", status, err);
		if (write(wfd, msg, (size_t)n) < 0) {
		}
	}
	_exit(err[0] ? 1 : 0);
}

static void start(App *app, Server *srv, LogFile *f)
{
	Fetch *ft = &app->fetch;
	int p[2];
	if (pipe(p) < 0) {
		f->failed = 1;
		return;
	}
	pid_t pid = fork();
	if (pid < 0) {
		close(p[0]);
		close(p[1]);
		f->failed = 1;
		return;
	}
	if (pid == 0) {
		close(p[0]);
		child(srv, f->link, f->path, p[1]);
	}
	close(p[1]);
	fcntl(p[0], F_SETFD, FD_CLOEXEC);
	ft->pid = pid;
	ft->fd = p[0];
	ft->srv = srv;
	ft->link = xstrdup(f->link);
	ft->path = xstrdup(f->path);
	ft->backfill = f->backfill;
	buf_free(&ft->msg);
	buf_init(&ft->msg);
	app->dirty = 1;
}

void fetch_tick(App *app)
{
	if (app->fetch.pid > 0)
		return;
	int backfill_ok = now_ms() >= app->fetch.back_at;
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		if (!srv->log.dir || srv->rc.state != DDP_READY)
			continue;
		LogFile *f = chatlog_next_file(&srv->log, backfill_ok);
		if (f) {
			start(app, srv, f);
			return;
		}
	}
}

int fetch_fd(const App *app)
{
	return app->fetch.pid > 0 ? app->fetch.fd : -1;
}

static LogFile *queued(ChatLog *log, const char *link)
{
	for (size_t i = 0; i < log->nfiles; i++)
		if (strcmp(log->files[i].link, link) == 0)
			return &log->files[i];
	return NULL;
}

static void finish(App *app)
{
	Fetch *ft = &app->fetch;
	close(ft->fd);
	int st = 0;
	while (waitpid(ft->pid, &st, 0) < 0 && errno == EINTR)
		;
	ft->pid = 0;
	ft->fd = -1;
	ChatLog *log = &ft->srv->log;
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	int status = ft->msg.data ? atoi(ft->msg.data) : 0;
	const char *why = ft->msg.data ? strchr(ft->msg.data, ' ') : NULL;
	why = why ? why + 1 : "download failed";
	const char *name = path_base(ft->path);
	if (ok) {
		chatlog_file_done(log, ft->link);
	} else if (status == 404 || status == 403 || status == 410) {
		app_error(app, NULL, "[%s] Could not download %s: %s, skipped", ft->srv->name, name, why);
		chatlog_file_done(log, ft->link);
	} else if (status >= 200 && status < 300) {
		/* the server answered but broke off the body, which tends to repeat for the same file */
		if (chatlog_file_partial(log, ft->link) >= FETCH_TRIES) {
			app_error(app, NULL, "[%s] Could not download %s: %s %d times, given up (listed in files.failed)",
				  ft->srv->name, name, why, FETCH_TRIES);
			chatlog_file_give_up(log, ft->link);
		}
	} else {
		LogFile *f = queued(log, ft->link);
		if (f)
			f->failed = 1;
		app_error(app, NULL, "[%s] Could not download %s: %s, retrying after the next reconnect", ft->srv->name, name,
			  why);
	}
	if (ft->backfill)
		ft->back_at = now_ms() + app->backfill_delay;
	free(ft->link);
	free(ft->path);
	ft->link = ft->path = NULL;
	buf_free(&ft->msg);
	app->dirty = 1;
}

void fetch_readable(App *app)
{
	char tmp[512];
	ssize_t n = read(app->fetch.fd, tmp, sizeof(tmp));
	if (n < 0 && errno == EINTR)
		return;
	if (n > 0 && app->fetch.msg.len < 4096) {
		buf_append(&app->fetch.msg, tmp, (size_t)n);
		return;
	}
	if (n > 0)
		return;
	finish(app);
}

/* when a throttled download of a backfilled message's file can start */
long long fetch_timer(const App *app)
{
	if (app->fetch.pid > 0)
		return -1;
	for (size_t i = 0; i < app->nservers; i++) {
		Server *srv = app->servers[i];
		if (!srv->log.dir || srv->rc.state != DDP_READY)
			continue;
		if (chatlog_next_file(&srv->log, 1))
			return app->fetch.back_at;
	}
	return -1;
}

void fetch_stop(App *app)
{
	Fetch *ft = &app->fetch;
	if (ft->pid > 0) {
		kill(ft->pid, SIGTERM);
		while (waitpid(ft->pid, NULL, 0) < 0 && errno == EINTR)
			;
		close(ft->fd);
		ft->pid = 0;
		ft->fd = -1;
	}
	free(ft->link);
	free(ft->path);
	ft->link = ft->path = NULL;
	buf_free(&ft->msg);
}
