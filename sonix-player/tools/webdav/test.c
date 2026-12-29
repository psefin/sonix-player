// Offline integration test. The HTTP boundary is the only network fixture.
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/library/albumart.h"
#include "src/system/library/metadata.h"
#include "src/system/net/http.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/davmedia.h"
#include "src/system/streaming/webdav_client.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char *root;
static bool mounted = true;
static int fault;
static int quick, received, first_ready;
static unsigned char sample[512 * 1024];
static int art_requests, requests, streams, resumed, played;
bool storage_sd_ready(void) { return mounted; }
bool storage_sd_writable(void) { return mounted; }
const char *storage_sd_root(void) { return root; }
void thread_be_background(const char *name) {}
bool playlist_is_playable_file(const char *name) { return strstr(name, ".mp3") || strstr(name, ".flac") || strstr(name, ".dsf"); }

static void resource(FILE *f, const char *path, bool dir) {
	fprintf(f,
			"<d:response><d:href>%s</d:href><d:propstat><d:prop><d:resourcetype>%s</d:resourcetype><d:getetag>%s</d:getetag></d:prop>"
			"<d:status>HTTP/1.1 200 OK</d:status></d:propstat></d:response>",
			path, dir ? "<d:collection/>" : "", fault ? "v2" : "v1");
}

bool http_file_open(http_stream_t *st, const char *url, int timeout, const char *auth, long offset) {
	assert(strstr(auth, "Basic dTpw"));
	memset(st, 0, sizeof(*st));
	st->content_length = (quick ? (long)sizeof(sample) : 65536) - offset;
	streams++;
	if (offset)
		resumed++;
	return true;
}
int http_stream_read(http_stream_t *st, void *buf, int n) {
	if (streams == 1 && st->lead_pos)
		return -1;
	if (quick) {
		if (received < 48)
			n = 1;
		if (n > (int)sizeof(sample) - received)
			n = sizeof(sample) - received;
		memcpy(buf, sample + received, n);
		received += n;
		return n;
	}
	memset(buf, 1, n);
	st->lead_pos += n;
	return n;
}
void http_stream_close(http_stream_t *st) {}
void http_stream_wake(http_stream_t *st) {}
bool has_extension(const char *name, const char *ext) { return strstr(name, ext) != NULL; }
void metadata_read(const char *path, song_metadata_t *m) { *m = (song_metadata_t){.year = 2026, .title = "Test track", .album = "Test album", .artist = "Example"}; }
bool albumart_load_for_file(const char *p, albumart_t *a) { return false; }
bool albumart_load_candidate(const char *p, int i, albumart_t *a) { return false; }
bool albumart_faulted(const albumart_t *a) { return false; }
void albumart_free(albumart_t *a) {}
static void ready(const char *path, bool ok) {
	assert(ok);
	if (quick) {
		assert(!first_ready);
		first_ready = received;
	}
	played++;
}
static void wait_media(void) {
	for (int i = 0; i < 5000 && dav_media_busy(); i++)
		usleep(1000);
	assert(!dav_media_busy());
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
	requests++;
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
			snprintf(item, sizeof(item), "%s%02d.%s", path, i, i == 2 ? "mp3" : i ? "flac" : "dsf");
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
	dav_dirs_t dirs;
	assert(dav_browse(&a, a.folder, 16));
	for (int i = 0; i < 60000 && dav_state().running; i++)
		usleep(1000);
	assert(dav_browse_result(&dirs) && dirs.count == 10000 && strstr(dirs.names[0], "00016"));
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
		assert(dav_cover(9999, &data, &len, i != 0) && len == 5);
		free(data);
	}
	assert(art_requests == 1);
	requests = 0;
	run(false);
	assert(requests == 1 && dav_count() == 10000 && dav_state().albums == 10000);
	dav_media_init(ready, 512);
	dav_queue_t q;
	assert(dav_queue(9999, &q) && q.count == 12);
	assert(!dav_playable(q.paths[0]));
	assert(dav_fetch(q.paths[0], true));
	wait_media();
	assert(played == 1 && resumed == 1 && dav_playable(q.paths[0]));
	// The second FLAC block carries 128 KiB of artwork. Deliver the
	// headers byte by byte to exercise split reads.
	quick = 1;
	memcpy(sample, "fLaC", 4);
	sample[7] = 34;
	sample[42] = 0x86;
	sample[43] = 2;
	assert(dav_fetch(q.paths[1], true));
	wait_media();
	assert(first_ready >= 46 + 224 * 1024 && first_ready < 46 + 256 * 1024);
	received = first_ready = 0;
	memset(sample, 0, sizeof(sample));
	memcpy(sample, "ID3", 3);
	sample[7] = 8;
	assert(dav_fetch(q.paths[2], true));
	wait_media();
	assert(first_ready >= 10 + 176 * 1024 && first_ready < 10 + 208 * 1024);
	quick = 0;
	puts("PASS early FLAC and MP3 playback after large artwork and split headers");
	assert(dav_star(9999, true));
	dav_view_t view;
	assert(dav_view("Example", 1, 1, &view) && view.count == 1 && view.ids[0] == 9999);
	free(view.ids);
	assert(dav_pin(9999));
	wait_media();
	assert(dav_clear_cache());
	assert(dav_details(9999, &items[0]) && items[0].pinned && items[0].starred && items[0].year == 2026);
	assert(dav_titles(9999, 0, 12, names) == 12 && strstr(names[0], "Test track"));
	for (int i = 0; i < q.count; i++)
		assert(dav_playable(q.paths[i]));
	assert(dav_unpin(9999) && dav_clear_cache());
	assert(!dav_playable(q.paths[0]));
	dav_queue_free(&q);
	puts("PASS ETag reuse, queue, resume, metadata, search, favourite, offline pin and eviction");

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
