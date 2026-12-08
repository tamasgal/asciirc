#ifndef ASCIIRC_CONFIG_H
#define ASCIIRC_CONFIG_H

#include <stddef.h>

#define SIDEBAR_MIN 8
#define SIDEBAR_MAX 60
#define SIDEBAR_WIDTH 20

typedef struct {
	char *name;
	char *server;
	char *user_id;
	char *token;
	char *username;
	int insecure;
	char **highlights;
	size_t nhighlights;
} ServerConfig;

typedef struct {
	char *theme;
	char *downloads;
	char *images;
	char *previews;
	char *logs;
	int backfill;
	int backfill_all;
	int backfill_delay;
	int show_usernames;
	int sidebar;
	int sidebar_width;
	int no_notify;
	char **highlights;
	size_t nhighlights;
	ServerConfig *servers;
	size_t nservers;
} Config;

void config_set(char **dst, const char *v);
void config_parse(Config *cfg, const char *text, const char *path);
int config_load(Config *cfg, const char *path, int required);
int config_apply(Config *cfg, const char *select, const ServerConfig *ov, char *err, size_t errlen);
void config_free(Config *cfg);

#endif
