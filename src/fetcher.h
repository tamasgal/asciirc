#ifndef ASCIIRC_FETCHER_H
#define ASCIIRC_FETCHER_H

#include "app.h"

void fetch_tick(App *app);
int fetch_fd(const App *app);
void fetch_readable(App *app);
long long fetch_timer(const App *app);
void fetch_stop(App *app);

#endif
