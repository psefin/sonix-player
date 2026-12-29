// Run by receiver.test.js against the real Sonix HTTP client and receiver.
#include "src/system/remote/squeezelite.h"
#include "src/system/audio/audio.h"
#include <assert.h>
#include "src/system/net/linkstats.h"
#include "src/system/remote/roon_diag.h"
#include "src/system/remote/sq_protocol.h"
#include <stdatomic.h>
#include <unistd.h>

static atomic_int opens, closes, writes;
static atomic_bool wanted;
static audio_status_t local = AUDIO_STATUS_PLAYING;

void thread_be_background(const char *name) {}
bool storage_sd_ready(void) { return false; }
bool storage_sd_writable(void) { return false; }
const char *storage_sd_root(void) { return NULL; }
bool power_screen_is_on(void) { return true; }
log_sdio_t log_sdio_stats(void) { return (log_sdio_t){0}; }

const char *tr(const char *s) { return s; }
const char *config_get(const char *s, const char *k, const char *fallback) { return fallback; }
bool airplay_running(void) { return false; }
bool airplay_get_enabled(void) { return false; }
bool usbdac_is_active(void) { return false; }
bool btreceiver_is_active(void) { return false; }
bool audio_external_wanted(void) { return wanted; }
audio_status_t audio_get_status(void) { return local; }
void audio_pause(void) { local = AUDIO_STATUS_PAUSED; }
bool audio_external_begin_yielding(int hz, int channels, int bits, int ms) {
	assert(local == AUDIO_STATUS_PAUSED && opens == closes);
	assert(hz == (opens ? 48000 : 44100) && channels == 2 && bits == 32 && ms == 240);
	opens++;
	return true;
}
void audio_external_end(void) { closes++; }
int audio_external_write(const void *samples, int count) {
	assert(count == 1 && opens == closes + 1);
	writes++;
	return count;
}

static void browse(sq_library_t *page, int command, const char *input) {
	assert(sq_browse(page->revision, command, input));
	assert(!sq_browse(page->revision, command, input));
	while (!sq_library_read(page) || page->busy) usleep(5000);
}

static void test_library(void) {
	sq_library_t page = {0};
	sq_library_read(&page);
	browse(&page, SQ_ROOT, NULL);
	if (atoi(getenv("SONIX_TEST_ROUND")) == 3) {
		assert(page.failed);
		return;
	}
	assert(page.count == 16 && page.total == 17 && !page.level);
	assert(!sq_browse(page.revision, 0, NULL));
	browse(&page, SQ_NEXT_PAGE, NULL);
	assert(page.offset == 16 && page.items[0].input);
	browse(&page, SQ_PREV_PAGE, NULL);
	assert(!page.offset);
	browse(&page, SQ_NEXT_PAGE, NULL);
	browse(&page, 0, "曲 \"A\"");
	assert(page.level == 1 && page.items[0].action);
	browse(&page, 0, NULL);
	assert(!strcmp(page.message, "Playing"));
	browse(&page, SQ_UP, NULL);
	assert(page.level == 0 && page.count == 16);
}

int main(int argc, char **argv) {
	if (argc > 1) {
		assert(!strcmp(argv[6], "32:high") && !strcmp(argv[12], "1024:5120"));
		// Emulate the helper. Even an all-zero music frame must play.
		uint32_t music[] = {44100, 1, 0, 0}, idle[] = {SQ_EVENT(SQ_READY, 0), 0};
		uint32_t blocked[] = {SQ_EVENT(SQ_TCP_ERROR, 12345), 0};
		write(1, blocked, sizeof(blocked));
		usleep(200000);
		write(1, music, sizeof(music));
		for (int i = 0; i < 20; i++) write(1, idle, sizeof(idle));
		music[0] = 48000;
		music[1] = SQ_BLOCK(1250, 1);
		write(1, music, sizeof(music));
		uint32_t filling[] = {SQ_EVENT(SQ_REFILL, 0), 0};
		for (unsigned i = 0; i < 20; i++) {
			filling[0] = SQ_EVENT(SQ_REFILL, i * 50);
			write(1, filling, sizeof(filling));
			uint32_t gap[] = {SQ_EVENT(i ? SQ_GAP_UPDATE : SQ_GAP_START, 500 + i * 50), 0};
			write(1, gap, sizeof(gap));
			usleep(10000);
		}
		for (;;) {
			write(1, music, sizeof(music));
			usleep(20000);
		}
	}
	alarm(7);
	link_sample_t connected = {.state = WIFI_STATE_CONNECTED, .rssi = -75, .has_ip = true};
	link_sample_t down = {.state = WIFI_STATE_ON};
	linkstats_begin();
	linkstats_refill();
	linkstats_end();
	linkstats_sample(connected, false);
	assert(sq_enable(true, ".", SQ_HIGH));
	assert(sq_mode() == SQ_HIGH);
	assert(!linkstats_get().refills && !linkstats_get().reconnects);
	linkstats_sample(down, false);
	connected.has_ip = false;
	linkstats_sample(connected, false);
	assert(!linkstats_get().reconnects);
	linkstats_sample(down, true);
	linkstats_sample(down, true);
	connected.rssi = -58;
	connected.has_ip = true;
	linkstats_sample(connected, false);
	linkstats_sample(connected, false);
	assert(linkstats_get().reconnects == 1 && linkstats_get().weakest == -75);
	char status[96];
	do {
		usleep(5000);
		sq_audio_status(status, sizeof(status));
	} while (!strstr(status, "TCP 12345"));
	sq_track_t track;
	if (getenv("SONIX_TEST_ROUND") && atoi(getenv("SONIX_TEST_ROUND")) == 2) {
		sq_outputs_t list = {0};
		while (!sq_outputs(&list) || list.count != 2) usleep(5000);
		assert(list.missing && !list.items[0].selected && !list.items[1].selected);
		assert(!strcmp(list.items[1].name, "我的海贝"));
		assert(!sq_command("next"));
		assert(!sq_select_output(list.revision - 1, 1));
		assert(sq_select_output(list.revision, 1));
		free(list.items);
	}
	do {
		usleep(20000);
		sq_track(&track);
	} while (!track.online || opens < 2);
	assert(!strcmp(track.title, "曲目") && track.duration == 120);
	do {
		usleep(5000);
		sq_audio_status(status, sizeof(status));
	} while (!strstr(status, "Rebuffering"));
	do {
		usleep(5000);
		sq_audio_status(status, sizeof(status));
	} while (!strstr(status, "1250 ms"));
	assert(strstr(status, "Refill 1") && opens == 2 && closes == 1);
	assert(linkstats_get().gaps == 1 && linkstats_get().max_gap_ms == 1450);
	assert(sq_buffer_ms() == 1250 && linkstats_get().refill_rssi == -58);
	if (getenv("SONIX_TEST_SOOD_PORT")) {
		assert(track.position == 17 && track.seekable);
		sq_queue_t queue = {0};
		sq_queue_show(true);
		while (!sq_queue_read(&queue) || queue.count != 1) usleep(10000);
		assert(!strcmp(queue.items[0].title, "曲目") && !strcmp(queue.items[0].artist, "Sonix"));
		while (!sq_queue_read(&queue) || queue.count != 0) usleep(10000);
		sq_queue_show(false);
		test_library();
		assert(sq_command("playpause"));
		assert(sq_command("previous"));
		assert(sq_command("seek 22"));
	}
	assert(sq_command("next"));
	char key[128];
	void *bytes;
	size_t n;
	while (!sq_take_art(&bytes, &n, key)) usleep(10000);
	assert(!strcmp(key, "image") && n == 4 && !memcmp(bytes, "jpeg", 4));
	free(bytes);
	do {
		usleep(20000);
		sq_track(&track);
	} while (strcmp(track.title, "Next"));
	wanted = true;
	while (sq_enabled()) usleep(10000);
	assert(opens == 2 && closes == 2 && writes >= 2 && !sq_rate());
	return 0;
}
