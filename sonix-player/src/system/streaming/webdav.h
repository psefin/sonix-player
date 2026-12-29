#ifndef WEBDAV_H
#define WEBDAV_H

#include <stdbool.h>
#include <stddef.h>

typedef struct {
	char server[128], user[128], password[128], folder[128];
} dav_account_t;

typedef struct {
	char title[256], parent[256], art_key[33];
	bool pinned, starred;
	int year;
	int tracks;
	bool cover;
} dav_album_t;

typedef struct {
	bool running;
	int folders, albums, status;
	unsigned revision;
	const char *message;
} dav_state_t;

void dav_configure(const dav_account_t *account);
bool dav_start(bool test);
#define DAV_DIR_PAGE 16
typedef struct {
	char path[128], names[DAV_DIR_PAGE][128];
	int start, count;
} dav_dirs_t;
bool dav_browse(const dav_account_t *a, const char *folder, int first);
bool dav_browse_result(dav_dirs_t *dirs);
void dav_cancel(void);
dav_state_t dav_state(void);
bool dav_busy(void);
void dav_card_release(void);
int dav_count(void);
int dav_albums(int first, int limit, dav_album_t *out);
int dav_tracks(int album, int first, int limit, char names[][256]);
bool dav_cover(int album, char **data, size_t *size, bool cached_only);

#endif
