// Offline integration test. The HTTP boundary is the only network fixture.
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/net/http.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/webdav_client.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *root;
static bool mounted = true;
static int fault;
static int art_requests;
bool storage_sd_ready(void) { return mounted; }
bool storage_sd_writable(void) { return mounted; }
const char *storage_sd_root(void) { return root; }
void thread_be_background(const char *name) {}
bool playlist_is_playable_file(const char *name) { return strstr(name, ".flac") || strstr(name, ".dsf"); }

static void resource(FILE *f, const char *path, bool dir) {
	fprintf(f,
			"<d:response><d:href>%s</d:href><d:propstat><d:prop><d:resourcetype>%s</d:resourcetype></d:prop>"
			"<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>",
			path, dir ? "<d:collection/>" : "");
}

bool http_request(const char *url, const http_req_t *req, char **out, size_t *len, size_t limit, int timeout, int *status) {
	assert(req->private_headers && strstr(req->extra_headers, "Basic dTpw\r\n"));
	if (!strcmp(req->method, "GET")) {
		assert(strstr(url, "/COVER.JPG"));
		art_requests++;
		*status = 200;
		*out = strdup("image");
		*len = 5;
		return true;
	}
	assert(!strcmp(req->method, "PROPFIND") && strstr(req->extra_headers, "Depth: 1"));
	assert(strstr(url, "https://fixture.test/Music%20%26%20DSD/") == url);
	const char *path = url + strlen("https://fixture.test");
	FILE *f = open_memstream(out, len);
	*status = 207;
	fprintf(f, "<d:multistatus xmlns:d=\"DAV:\">");
	resource(f, path, true);
	char item[512];
	if (!strcmp(path, "/Music%20%26%20DSD/")) {
		for (int i = 0; i < 10000; i++) {
			snprintf(item, sizeof(item), "%s%%E4%%B8%%93%%E8%%BE%%91%%20%05d/", path, i);
			resource(f, item, true);
		}
	} else {
		if (fault == 1) {
			*status = 401;
			fclose(f);
			return false;
		}
		if (fault == 2)
			dav_cancel();
		if (fault == 3)
			dav_card_release();
		for (int i = 0; i < 12; i++) {
			snprintf(item, sizeof(item), "%s%02d.%s", path, i, i ? "flac" : "dsf");
			resource(f, item, false);
		}
		snprintf(item, sizeof(item), "%sother.png", path);
		resource(f, item, false);
		snprintf(item, sizeof(item), "%sCOVER.JPG", path);
		resource(f, item, false);
	}
	if (fault != 4)
		fprintf(f, "</d:multistatus>");
	fclose(f);
	return *len < limit;
}
static void run(bool test) {
	assert(dav_start(test));
	for (int i = 0; i < 60000 && dav_state().running; i++)
		usleep(1000);
	assert(!dav_state().running);
}
int main(int argc, char **argv) {
	assert(argc == 2);
	root = argv[1];
	dav_account_t a = {"https://fixture.test", "u", "p", "/Music & DSD"};
	dav_client_t c;
	assert(dav_client_init(&c, &a));
	assert(!dav_parse(&c, "/", "<multistatus><response><href>/</href><collection/></response><response><href>https://else.test/item</href></response></multistatus>", NULL, NULL));
	dav_configure(&a);
	run(true);
	assert(!strcmp(dav_state().message, "connected"));
	run(false);
	assert(dav_count() == 10000);
	assert(dav_state().folders == 10001);
	dav_album_t items[12];
	for (int i = 0; i < 10000; i += 12) {
		int n = dav_albums(i, 12, items);
		assert(n == (10000 - i > 12 ? 12 : 10000 - i));
		for (int j = 0; j < n; j++)
			assert(items[j].tracks == 12 && items[j].cover);
	}
	assert(strstr(items[3].title, "09999"));
	char names[12][256];
	assert(dav_tracks(9999, 0, 12, names) == 12 && !strcmp(names[0], "00.dsf"));
	for (int i = 0; i < 2; i++) {
		char *data = NULL;
		size_t len;
		assert(dav_cover(9999, &data, &len) && len == 5);
		free(data);
	}
	assert(art_requests == 1);
	for (fault = 1; fault <= 4; fault++) {
		run(false);
		assert(strcmp(dav_state().message, "done") && dav_count() == 10000);
	}
	mounted = false;
	assert(!dav_start(false));
	mounted = true;
	strcpy(a.user, "another");
	dav_configure(&a);
	assert(dav_count() == 0);
	puts("PASS 10000 albums, 120000 tracks, paging, cover cache, auth errors, cancellation, eject, truncated XML, account isolation");
}
