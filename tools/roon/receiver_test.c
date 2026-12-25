// Run by receiver.test.js against the real Sonix HTTP client and receiver.
#include "src/system/remote/squeezelite.h"
#include "src/system/audio/audio.h"
#include <assert.h>
#include "src/system/remote/sq_protocol.h"
#include <stdatomic.h>
#include <unistd.h>

static atomic_int opens, closes, writes;
static atomic_bool wanted;
static audio_status_t local = AUDIO_STATUS_PLAYING;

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

int main(int argc, char **argv) {
	if (argc > 1) {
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
			usleep(10000);
		}
		for (;;) {
			write(1, music, sizeof(music));
			usleep(20000);
		}
	}
	alarm(7);
	assert(sq_enable(true, "."));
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
	if (getenv("SONIX_TEST_SOOD_PORT")) {
		assert(track.position == 17 && track.seekable);
		sq_queue_t queue = {0};
		sq_queue_show(true);
		while (!sq_queue_read(&queue) || queue.count != 1) usleep(10000);
		assert(!strcmp(queue.items[0].title, "曲目") && !strcmp(queue.items[0].artist, "Sonix"));
		while (!sq_queue_read(&queue) || queue.count != 0) usleep(10000);
		sq_queue_show(false);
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
