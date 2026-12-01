#ifndef ASCIIRC_PREVIEW_H
#define ASCIIRC_PREVIEW_H

#include "app.h"

Preview *preview_get(App *app, Server *srv, const Attachment *at);
int preview_pending(const App *app);
void preview_fetch(App *app);
void preview_free(Preview *p);

#endif
