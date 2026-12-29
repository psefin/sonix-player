#include "src/system/net/linkstats.h"
#include "roon_native.h"
#include "roon_diag.h"
#include "sq_protocol.h"
#include "src/system/audio/audio.h"
#include "src/system/audio/usbdac.h"
#include "src/system/bluetooth/btreceiver.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"
#include "src/system/remote/airplay.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef SONIX_SQ_EMBED
__asm__(".pushsection .rodata.sq,\"a\"\n"
		"sq_start: .incbin \"build_target/sonix-squeezelite\"\n"
		"sq_end: .popsection\n");
extern const unsigned char sq_start[], sq_end[];

static bool prepare(char *path) {
	strcpy(path, "/tmp/sonix-sq-XXXXXX");
	int fd = mkstemp(path);
	if (fd < 0) return false;
	size_t size = (uintptr_t)sq_end - (uintptr_t)sq_start;
	size_t written = 0;
	while (written < size) {
		ssize_t n = write(fd, sq_start + written, size - written);
		if (n < 0 && errno == EINTR) continue;
		if (n <= 0) break;
		written += n;
	}
	bool ok = written == size && !fchmod(fd, 0700);
	if (close(fd) || !ok) {
		unlink(path);
		return false;
	}
	return true;
}
bool sq_available(void) { return true; }
#else
#ifdef HOST_BUILD
#define CLIENT "./sonix-squeezelite"
#else
#define CLIENT "/usr/bin/sonix-squeezelite"
#endif
static bool prepare(char *path) {
	strcpy(path, CLIENT);
	return sq_available();
}
bool sq_available(void) { return access(CLIENT, X_OK) == 0; }
#endif

// Only the receiver thread opens/closes the external PCM. The control
// connection can time out independently without starving the audio pipe.
static atomic_bool enabled, busy;
static atomic_int rate, profile;

sq_mode_t sq_mode(void) { return profile; }
static atomic_uint stage, reserve_ms;
static _Atomic(const char *) api = "Roon Remote";

const char *sq_api_status(void) { return api; }

static void report(unsigned event) {
	unsigned old = atomic_exchange(&stage, event);
	if ((old >> 16) != (event >> 16) || (old != event && (event >> 16) < 0x8000u + SQ_PRIMING)) {
		fprintf(stderr, "sonix-sq: stage=%u detail=%u\n", (event >> 16) & 0x7fff, event & 65535);
	}
}

int sq_buffer_ms(void) {
	unsigned event = stage;
	unsigned code = (event >> 16) & 0x7fff;
	if (!enabled) return -1;
	if (code == SQ_REFILL || code == SQ_PRIMING) return (int)(event & 65535);
	return rate && code == SQ_READY ? (int)reserve_ms : -1;
}

void sq_audio_status(char *out, size_t size) {
	unsigned event = stage;
	unsigned value = event & 65535;
	int hz = rate;
	unsigned code = (event >> 16) & 0x7fff;
	if (!enabled && code != SQ_DAC_ERROR && code != SQ_WRITE_ERROR && code != SQ_EXITED && code != SQ_BUSY) {
		snprintf(out, size, "Roon  ·  Squeezebox");
		return;
	}
	if (enabled && (code == SQ_PRIMING || code == SQ_REFILL)) {
		snprintf(out, size, "%s · %u ms", code == SQ_REFILL ? "Rebuffering" : "Preparing", value);
		return;
	}
	if (hz) {
		snprintf(out, size, "PCM %d Hz · %u ms · Refill %u", hz, (unsigned)reserve_ms, linkstats_get().refills);
		return;
	}
	const char *label;
	switch (code) {
	case SQ_DISCOVERY: label = "Finding Squeezebox server"; break;
	case SQ_CONNECTED: label = "Connected · Waiting for play"; break;
	case SQ_CONNECTING: snprintf(out, size, "Connecting · TCP %u", value); return;
	case SQ_HEADERS: snprintf(out, size, "Waiting for HTTP · TCP %u", value); return;
	case SQ_BUFFERING: snprintf(out, size, "Buffering · TCP %u", value); return;
	case SQ_READY: label = "Audio stream received"; break;
	case SQ_DECODING: snprintf(out, size, "Waiting for samples · %c", (int)value); return;
	case SQ_WAIT_START: snprintf(out, size, "Waiting for server start · %c", (int)value); return;
	case SQ_PREBUFFER: snprintf(out, size, "Buffered %u frames", value); return;
	case SQ_SCHEDULED: snprintf(out, size, "Scheduled start · %c", (int)value); return;
	case SQ_DECODE_ERROR: snprintf(out, size, "Decode error · %c", (int)value); return;
	case SQ_INVALID_PCM: label = "Invalid PCM parameters"; break;
	case SQ_TCP_ERROR: snprintf(out, size, "Audio connection failed · TCP %u", value); return;
	case SQ_HTTP_ERROR: snprintf(out, size, "Audio HTTP error · %u", value); return;
	case SQ_EMPTY: label = "Empty audio stream"; break;
	case SQ_CODEC: snprintf(out, size, "Unsupported codec · %c", (int)value); return;
	case SQ_DISCONNECTED: label = "Server disconnected"; break;
	case SQ_DAC_ERROR: label = "DAC open failed"; break;
	case SQ_WRITE_ERROR: label = "DAC write failed"; break;
	case SQ_EXITED: label = "Squeezelite stopped unexpectedly"; break;
	case SQ_BUSY: label = "Audio busy"; break;
	case SQ_IDLE: label = "Connected · Idle"; break;
	default: label = "Squeezebox"; break;
	}
	snprintf(out, size, "%s", label);
}
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static sq_track_t track;
static char config[1024], commands[8][32], art_key[128];
static unsigned queued;
static char *art;
static size_t art_len;

bool sq_enabled(void) { return enabled; }
int sq_rate(void) { return rate; }

// A local track started while the receiver was idle keeps its own controls.
bool sq_transport(void) {
	return enabled && (rate || audio_get_status() != AUDIO_STATUS_PLAYING);
}

void sq_track(sq_track_t *out) {
	pthread_mutex_lock(&lock);
	*out = track;
	pthread_mutex_unlock(&lock);
}

bool sq_command(const char *action) {
	pthread_mutex_lock(&lock);
	bool ok = enabled && track.online && queued < 8;
	if (ok) snprintf(commands[queued++], sizeof(commands[0]), "%s", action);
	pthread_mutex_unlock(&lock);
	return ok;
}

bool sq_take_art(void **data, size_t *len, char key[128]) {
	pthread_mutex_lock(&lock);
	*data = art;
	*len = art_len;
	memcpy(key, art_key, sizeof(art_key));
	art = NULL;
	pthread_mutex_unlock(&lock);
	return *data != NULL;
}

bool sq_pop(char action[32]) {
	pthread_mutex_lock(&lock);
	bool ok = queued != 0;
	if (ok) {
		memcpy(action, commands[0], 32);
		queued--;
		memmove(commands, commands + 1, queued * sizeof(commands[0]));
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

void sq_publish(const sq_track_t *t, const char *status) {
	pthread_mutex_lock(&lock);
	track = *t;
	if (!t->online) queued = 0;
	api = status;
	pthread_mutex_unlock(&lock);
}

void sq_publish_art(const char *key, char *data, size_t len) {
	pthread_mutex_lock(&lock);
	free(art);
	art = data;
	art_len = len;
	strcpy(art_key, key);
	pthread_mutex_unlock(&lock);
}

static bool request(const char *url, const char *headers, const char *body, char **out, size_t *len) {
	http_req_t req = {.method = "POST", .extra_headers = headers, .body = body, .content_type = "text/plain"};
	int code = 0;
	bool cover = !strcmp(body, "cover");
	bool ok = http_request(url, &req, out, len, cover ? 512 * 1024 : 8192, 2, &code);
	if (!cover && !ok) api = code == 403 ? "Bridge · Check token" : "Bridge unreachable · TCP 9339";
	return ok;
}

static void *control(void *unused) {
	(void)unused;
	char ip[16], token[65], url[80], headers[112], last[128] = "";
	struct in_addr addr;
	FILE *f = fopen(config, "r");
	if (!f) {
		roon_native_run();
		return NULL;
	}
	int fields = fscanf(f, "%15s %64[0-9a-fA-F]", ip, token);
	fclose(f);
	if (fields != 2 || strlen(token) != 64 || inet_pton(AF_INET, ip, &addr) != 1) {
		api = "Invalid sonix-roon.txt";
		return NULL;
	}
	snprintf(url, sizeof(url), "http://%s:9339/sonix", ip);
	snprintf(headers, sizeof(headers), "Authorization: Bearer %s\r\n", token);
	while (enabled) {
		char action[32] = "status";
		sq_pop(action);
		sq_track_t t = {0};
		char *body = NULL;
		json_doc_t doc;
		if (request(url, headers, action, &body, NULL) && json_parse(body, &doc)) {
			int obj = json_root(&doc);
			t.online = json_obj_bool(&doc, obj, "online", false);
			api = t.online ? "Roon API connected" : "Bridge · Check pairing / output";
			t.playing = json_obj_bool(&doc, obj, "playing", false);
			t.seekable = json_obj_bool(&doc, obj, "seekable", false);
			t.position = json_obj_long(&doc, obj, "position", 0);
			t.duration = json_obj_long(&doc, obj, "duration", 0);
			json_obj_str(&doc, obj, "title", t.title, sizeof(t.title));
			json_obj_str(&doc, obj, "artist", t.artist, sizeof(t.artist));
			json_obj_str(&doc, obj, "album", t.album, sizeof(t.album));
			json_obj_str(&doc, obj, "art", t.art, sizeof(t.art));
			json_free(&doc);
		}
		free(body);
		pthread_mutex_lock(&lock);
		track = t;
		if (!t.online) queued = 0;
		pthread_mutex_unlock(&lock);
		if (!t.art[0]) last[0] = 0;
		if (enabled && strcmp(last, t.art)) {
			char *bytes = NULL;
			size_t n;
			if (request(url, headers, "cover", &bytes, &n)) {
				sq_publish_art(t.art, bytes, n);
				strcpy(last, t.art);
			}
		}
		for (int i = 0; enabled && i < 10; ++i) {
			pthread_mutex_lock(&lock);
			bool pending = queued != 0;
			pthread_mutex_unlock(&lock);
			if (pending) break;
			usleep(100000);
		}
	}
	return NULL;
}

static bool receive(int fd, void *buf, size_t n) {
	while (enabled && n) {
		struct pollfd p = {.fd = fd, .events = POLLIN};
		int ready = poll(&p, 1, 100);
		if (!ready || (ready < 0 && errno == EINTR)) continue;
		if (ready < 0) return false;
		ssize_t got = read(fd, buf, n);
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) return false;
		buf = (char *)buf + got;
		n -= got;
	}
	return n == 0 && enabled;
}

static void playback(int fd) {
	uint32_t header[2], samples[2048 * 2];
	unsigned idle = 0, previous = 0;
	bool played = false;
	while (receive(fd, header, sizeof(header))) {
		unsigned hz = header[0], frames = header[1] & 0xffffu;
		if (frames) reserve_ms = header[1] >> 16;
		if (!frames && (hz & 0x80000000u)) {
			unsigned event = (hz >> 16) & 0x7fff;
			if (event == SQ_GAP_START || event == SQ_GAP_UPDATE) {
				linkstats_gap(event == SQ_GAP_START, hz & 65535);
				continue;
			}
			if (previous != hz) {
				if (((hz >> 16) & 0x7fff) == SQ_REFILL && ((previous >> 16) & 0x7fff) != SQ_REFILL)
					linkstats_refill();
				previous = hz;
				played = false;
				report(hz);
			}
			hz = rate ? (unsigned)rate : 44100;
		}
		if (hz < 8000 || hz > 192000 || frames > 2048) break;
		if (rate && (audio_external_wanted() || usbdac_is_active() || btreceiver_is_active())) {
			enabled = false;
			break;
		}
		if (!frames) {
			// Keep the DAC through a brief refill. For a pause or EOF let
			// the 240 ms ALSA buffer drain before closing it.
			bool filling = ((previous >> 16) & 0x7fff) == SQ_REFILL;
			if (rate && ++idle > (filling ? 100u : hz / 2048 / 4 + 2)) {
				audio_external_end();
				rate = 0;
				if (played || ((previous >> 16) & 0x7fff) == SQ_DECODING) report(SQ_EVENT(SQ_IDLE, 0));
			}
			continue;
		}
		idle = 0;
		if (!played) {
			previous = 0;
			report(SQ_EVENT(SQ_READY, 0));
		}
		if (!receive(fd, samples, frames * 8)) break;
		if (rate != (int)hz) {
			if (rate) {
				audio_external_end();
				rate = 0;
			}
			if (airplay_get_enabled() || airplay_running() || usbdac_is_active() || btreceiver_is_active()) {
				report(SQ_EVENT(SQ_BUSY, 0));
				break;
			}
			if (audio_get_status() == AUDIO_STATUS_PLAYING) audio_pause();
			if (!audio_external_begin_yielding(hz, 2, 32, 240)) {
				report(SQ_EVENT(SQ_DAC_ERROR, 0));
				break;
			}
			fprintf(stderr, "sonix-sq: PCM %u Hz, DAC open\n", hz);
			rate = hz;
		}
		if (audio_external_write(samples, frames) != (int)frames) {
			report(SQ_EVENT(SQ_WRITE_ERROR, 0));
			break;
		}
		played = true;
	}
	if (rate) audio_external_end();
	rate = 0;
}

static void *receiver(void *unused) {
	(void)unused;
	int fd[2];
	pid_t parent = getpid();
	long limit = sysconf(_SC_OPEN_MAX);
	if (limit < 0) limit = 1024;
	char path[64];
	if (!prepare(path)) {
		report(SQ_EVENT(SQ_EXITED, 0));
		goto done;
	}
	if (pipe(fd)) {
		report(SQ_EVENT(SQ_EXITED, 0));
		goto cleanup;
	}
	static const char *const formats[] = {"32", "32:high", "32:max"};
	// At 192 kHz stereo S32 the five-second reserve needs 7,680,000 bytes.
	static const char *const buffers[] = {"1024:3072", "1024:5120", "1024:8192"};
	sq_mode_t mode = sq_mode();
	pid_t pid = fork();
	if (!pid) {
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (getppid() != parent || dup2(fd[1], STDOUT_FILENO) < 0) _exit(127);
		// Do not keep the SD card, local PCM or other services open.
		for (int i = 3; i < limit; i++) close(i);
		execl(path, "sonix-squeezelite", "-n", "Sonix R3 Pro II", "-o", "-", "-a", formats[mode],
			  "-c", "pcm,flac", "-r", "44100,48000,88200,96000,176400,192000", "-b", buffers[mode], (char *)NULL);
		_exit(127);
	}
	close(fd[1]);
	if (pid < 0) report(SQ_EVENT(SQ_EXITED, 0));
	if (pid > 0) {
		pthread_t thread;
		bool started = !pthread_create(&thread, NULL, control, NULL);
		roon_diag_start();
		playback(fd[0]);
		unsigned last = (stage >> 16) & 0x7fff;
		if (enabled && last != SQ_DAC_ERROR && last != SQ_WRITE_ERROR && last != SQ_BUSY)
			report(SQ_EVENT(SQ_EXITED, 0));
		enabled = false;
		kill(pid, SIGKILL);
		roon_diag_stop();
		while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
		if (started) pthread_join(thread, NULL);
	}
	close(fd[0]);
cleanup:
#ifdef SONIX_SQ_EMBED
	unlink(path);
#else
	(void)path;
#endif
done:
	pthread_mutex_lock(&lock);
	track = (sq_track_t){0};
	free(art);
	art = NULL;
	queued = 0;
	pthread_mutex_unlock(&lock);
	enabled = false;
	linkstats_end();
	busy = false;
	return NULL;
}

bool sq_enable(bool on, const char *root, sq_mode_t mode) {
	if (!on) {
		enabled = false;
		return true;
	}
	if ((unsigned)mode >= SQ_MODES || !sq_available() || airplay_get_enabled() || airplay_running() || usbdac_is_active() || btreceiver_is_active() ||
		atomic_exchange(&busy, true)) return false;
	snprintf(config, sizeof(config), "%s/sonix-roon.txt", root ? root : "");
	api = "Roon Remote · Audio only";
	stage = SQ_EVENT(SQ_DISCOVERY, 0);
	reserve_ms = 0;
	profile = mode;
	linkstats_begin();
	enabled = true;
	pthread_t thread;
	if (pthread_create(&thread, NULL, receiver, NULL)) {
		enabled = false;
		linkstats_end();
		busy = false;
		return false;
	}
	pthread_detach(thread);
	return true;
}
