#ifndef DAVMEDIA_H
#define DAVMEDIA_H
#include "webdav.h"
typedef struct {
	char **paths;
	int count;
} dav_queue_t;
typedef struct {
	int *ids, count;
} dav_view_t;
typedef struct {
	bool active, offline;
	int current, count, percent;
} dav_transfer_t;

typedef void (*dav_ready_fn)(const char *path, bool ok);
void dav_media_init(dav_ready_fn ready, int limit_mb);
void dav_stop_pin(void);
void dav_media_release(void);
bool dav_media_busy(void);
bool dav_owned(const char *path);
bool dav_playable(const char *path);
bool dav_fetch(const char *path, bool urgent);
bool dav_pin(int album);
bool dav_unpin(int album);
bool dav_star(int album, bool star);
bool dav_clear_cache(void);
void dav_protect(const char *path);
dav_transfer_t dav_transfer(void);
bool dav_queue(int album, dav_queue_t *q);
void dav_queue_free(dav_queue_t *q);
bool dav_view(const char *search, int filter, int order, dav_view_t *view);
bool dav_details(int album, dav_album_t *out);
int dav_titles(int album, int first, int limit, char names[][256]);
bool dav_picture(int album, char **data, size_t *size);
#endif
