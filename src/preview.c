#include "preview.h"
#include "files.h"
#include "image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void preview_free(Preview *p)
{
	free(p->link);
	buf_free(&p->data);
	free(p);
}

#define PREVIEW_CACHE 32
#define PREVIEW_MAX_SIZE (16LL << 20)

/* the cached preview of an image attachment, created as pending when it is not known yet */
Preview *preview_get(App *app, Server *srv, const Attachment *at)
{
	if (app->gfx == GFX_NONE || app->preview_rows <= 0 || !srv)
		return NULL;
	if (at->mime && strcmp(at->mime, "image/svg+xml") == 0)
		return NULL;
	if (!at->thumb && !(at->mime && strncmp(at->mime, "image/", 6) == 0))
		return NULL;
	if (!at->thumb && at->size > PREVIEW_MAX_SIZE)
		return NULL;
	const char *link = at->thumb ? at->thumb : at->link;
	for (size_t i = 0; i < app->npreviews; i++) {
		Preview *p = app->previews[i];
		if (p->srv == srv && strcmp(p->link, link) == 0) {
			p->used = app->preview_frame;
			return p;
		}
	}
	if (app->npreviews >= PREVIEW_CACHE) {
		size_t old = 0;
		for (size_t i = 1; i < app->npreviews; i++)
			if (app->previews[i]->used < app->previews[old]->used)
				old = i;
		if (app->previews[old]->used == app->preview_frame)
			return NULL;
		if (app->previews[old]->sent)
			app->preview_flush = 1;
		preview_free(app->previews[old]);
		app->previews[old] = app->previews[--app->npreviews];
	} else {
		app->previews = xrealloc(app->previews, (app->npreviews + 1) * sizeof(*app->previews));
	}
	Preview *p = xcalloc(1, sizeof(*p));
	p->srv = srv;
	p->link = xstrdup(link);
	p->state = PREVIEW_PENDING;
	buf_init(&p->data);
	p->width = at->width;
	p->height = at->height;
	p->used = app->preview_frame;
	app->previews[app->npreviews++] = p;
	return p;
}

static Preview *next_pending(const App *app)
{
	for (size_t i = 0; i < app->npreviews; i++) {
		Preview *p = app->previews[i];
		if (p->state == PREVIEW_PENDING && p->used == app->preview_frame)
			return p;
	}
	return NULL;
}

int preview_pending(const App *app)
{
	return next_pending(app) != NULL;
}

/* downloads one preview that the last frame wanted, blocking like every REST call */
void preview_fetch(App *app)
{
	Preview *p = next_pending(app);
	if (!p)
		return;
	app->dirty = 1;
	p->state = PREVIEW_FAILED;
	char err[256];
	Buf data;
	buf_init(&data);
	char *local = chatlog_file(&p->srv->log, p->link);
	FILE *f = local ? fopen(local, "rb") : NULL;
	free(local);
	if (f) {
		char tmp[65536];
		size_t n;
		while ((n = fread(tmp, 1, sizeof(tmp), f)) > 0 && data.len <= PREVIEW_MAX_SIZE)
			buf_append(&data, tmp, n);
		fclose(f);
		if (data.len > PREVIEW_MAX_SIZE) {
			buf_free(&data);
			return;
		}
	} else if (rc_fetch(&p->srv->rc, p->link, &data, err, sizeof(err)) < 0) {
		buf_free(&data);
		return;
	}
	if (app->gfx == GFX_KITTY && (data.len < 8 || memcmp(data.data, "\x89PNG", 4) != 0)) {
		Buf png;
		int r = convert_png(&data, &png);
		buf_free(&data);
		if (r < 0)
			return;
		data = png;
	}
	int w, h;
	if (image_size((const unsigned char *)data.data, data.len, &w, &h) < 0 || w <= 0 || h <= 0) {
		buf_free(&data);
		return;
	}
	p->data = data;
	p->width = w;
	p->height = h;
	p->id = ++app->preview_ids;
	p->state = PREVIEW_READY;
}
