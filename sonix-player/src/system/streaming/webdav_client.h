#ifndef WEBDAV_CLIENT_H
#define WEBDAV_CLIENT_H
#include "webdav.h"

#define DAV_PATH 1536
typedef struct {
	char origin[136], root[DAV_PATH], auth[400];
} dav_client_t;

bool dav_client_init(dav_client_t *client, const dav_account_t *account);
bool dav_request(const dav_client_t *client, const char *path, bool list, char **body, size_t *len, int *status);
typedef bool (*dav_entry_fn)(void *ctx, const char *path, bool dir);
bool dav_parse(const dav_client_t *client, const char *dir, const char *xml, dav_entry_fn visit, void *ctx);
#endif
