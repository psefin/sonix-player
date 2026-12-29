#include "roon_diag.h"
#include "squeezelite.h"
#include "src/system/core/utils.h"
#include "src/system/device/power.h"
#include "src/system/device/system.h"
#include "src/system/net/linkstats.h"
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_NAME "roon-wifi.csv"
#define LOG_BACKUP "roon-wifi-prev.csv"
#define LOG_LIMIT (2 * 1024 * 1024)

static const char heading[] =
	"local_time,uptime_ms,event,mode,screen_on,module,driver,firmware,ps,wifi_state,has_ip,rssi_dbm,mhz,link_mbps,"
	"rx_kbps,hz,pcm_ms,refills,refill_tick_ms,refill_dbm,reconnects,gaps,gap_tick_ms,last_gap_ms,max_gap_ms,"
	"rx_errors,rx_dropped,tcp_csum,tcp_in_errors,tcp_retrans,sdio_seq,sdio_header,sdio_bus,kmsg_overruns\n";

static pthread_mutex_t file_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int log_state;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake;
static pthread_t thread;
static bool running, started;
static roon_diag_t snapshot = {.kbps = -1};

roon_diag_t roon_diag_get(void) {
	pthread_mutex_lock(&lock);
	roon_diag_t result = snapshot;
	pthread_mutex_unlock(&lock);
	return result;
}

roon_log_state_t roon_log_state(void) { return log_state; }

static bool requested(void) {
	int state = log_state;
	return state == ROON_LOG_ARMED || state == ROON_LOG_WRITING;
}

static bool writable(void) { return storage_sd_ready() && storage_sd_writable(); }

void roon_log_set(bool on) {
	if (!on) log_state = ROON_LOG_OFF;
	else if (log_state != ROON_LOG_WORKER) log_state = writable() ? ROON_LOG_ARMED : ROON_LOG_CARD;
}

void roon_log_release(void) {
	pthread_mutex_lock(&file_lock);
	if (requested()) log_state = ROON_LOG_CARD;
	pthread_mutex_unlock(&file_lock);
}

// Require the expected CSV heading before appending to or rotating a file.
// The mount point may itself be a symlink; the two log files may not.
static bool our_file(int fd, off_t *size) {
	struct stat st;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1) return false;
	*size = st.st_size;
	if (!*size) return true;
	char line[sizeof(heading) - 1];
	return pread(fd, line, sizeof(line), 0) == sizeof(line) && !memcmp(line, heading, sizeof(line));
}

static bool append_at(int dir, const char *row, bool sync) {
	int flags = O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC;
	int fd = openat(dir, LOG_NAME, flags | O_RDWR | O_APPEND | O_CREAT, 0600);
	if (fd < 0) return false;
	off_t size;
	bool ok = our_file(fd, &size);
	if (ok && size + (off_t)strlen(row) > LOG_LIMIT) {
		close(fd);
		int old = openat(dir, LOG_BACKUP, flags | O_RDONLY);
		if (old >= 0) {
			ok = our_file(old, &size) && size > 0;
			close(old);
			if (!ok) return false;
		} else if (errno != ENOENT) return false;
		if (renameat(dir, LOG_NAME, dir, LOG_BACKUP)) return false;
		fd = openat(dir, LOG_NAME, flags | O_WRONLY | O_EXCL | O_CREAT, 0600);
		if (fd < 0) return false;
		size = 0;
	}
	if (ok && !size) ok = write(fd, heading, sizeof(heading) - 1) == sizeof(heading) - 1;
	if (ok) ok = write(fd, row, strlen(row)) == (ssize_t)strlen(row);
	if (ok && sync) ok = fsync(fd) == 0;
	return close(fd) == 0 && ok;
}

static void append_sample(const char *row, bool sync) {
	pthread_mutex_lock(&file_lock);
	int expected = log_state;
	if (expected == ROON_LOG_ARMED || expected == ROON_LOG_WRITING) {
		int result = ROON_LOG_CARD;
		if (writable() && storage_sd_root()) {
			int dir = open(storage_sd_root(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
			if (dir >= 0) {
				if (writable()) result = append_at(dir, row, sync) ? ROON_LOG_WRITING : ROON_LOG_FAILED;
				close(dir);
			}
		}
		atomic_compare_exchange_strong(&log_state, &expected, result);
	}
	pthread_mutex_unlock(&file_lock);
}

// The standard loader links the selected image here. Only accept a
// numeric dotted version in its trailer; never log arbitrary file data.
static void identify(roon_diag_t *d) {
	d->brcm = access("/sys/module/brcmfmac", F_OK) == 0;
	FILE *file = d->brcm ? fopen("/tmp/brcmfmac/brcm/brcmfmac43430-sdio.bin", "re") : NULL;
	if (!file) return;
	unsigned char tail[1024];
	if (!fseek(file, -(long)sizeof(tail), SEEK_END) && fread(tail, 1, sizeof(tail), file) == sizeof(tail)) {
		const char tag[] = "Version: ";
		for (size_t i = 0; i + sizeof(tag) + sizeof(d->firmware) <= sizeof(tail); i++) {
			if (memcmp(tail + i, tag, sizeof(tag) - 1)) continue;
			const unsigned char *v = tail + i + sizeof(tag) - 1;
			size_t n = 0;
			while (n < sizeof(d->firmware) - 1 && (v[n] == '.' || (v[n] >= '0' && v[n] <= '9'))) n++;
			if (n && v[n] == ' ') {
				memcpy(d->firmware, v, n);
				d->firmware[n] = 0;
			}
		}
	}
	fclose(file);
}

static uint64_t delta(uint64_t value, uint64_t old) {
	// Interface counters can restart when wlan0 is recreated.
	return value >= old ? value - old : value;
}

static void sample(roon_diag_t *d, netdiag_t *previous, log_sdio_t base, uint32_t elapsed) {
	netdiag_t current;
	netdiag_read(&current);
	netdiag_t *sum = &d->net;
	d->kbps = -1;
	if (current.has_wlan && previous->has_wlan) {
		sum->rx_errors += delta(current.rx_errors, previous->rx_errors);
		sum->rx_dropped += delta(current.rx_dropped, previous->rx_dropped);
		if (elapsed && current.rx_bytes >= previous->rx_bytes)
			d->kbps = (int)((current.rx_bytes - previous->rx_bytes) * 8 / elapsed);
	}
	if (current.has_tcp && previous->has_tcp) {
		sum->tcp_errors += delta(current.tcp_errors, previous->tcp_errors);
		sum->tcp_retrans += delta(current.tcp_retrans, previous->tcp_retrans);
	}
	if (current.has_csum && previous->has_csum) sum->tcp_csum += delta(current.tcp_csum, previous->tcp_csum);
	sum->has_wlan = current.has_wlan;
	sum->has_tcp = current.has_tcp;
	sum->has_csum = current.has_csum;
	*previous = current;
	d->sdio = log_sdio_stats();
	d->sdio.seq -= base.seq;
	d->sdio.header -= base.header;
	d->sdio.bus -= base.bus;
	d->sdio.overruns -= base.overruns;
}

static void record(const roon_diag_t *d, uint32_t now, bool final, bool sync) {
	static const char *const modes[] = {"standard", "high", "max"};
	static const char *const ps[] = {"default", "off", "unverified", "restore_failed"};
	static const char *const states[] = {"off", "on", "connecting", "connected"};
	time_t ts = time(NULL);
	struct tm local;
	localtime_r(&ts, &local);
	char stamp[32], row[640];
	strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
	link_stats_t s = linkstats_get();
	link_sample_t w = s.stale ? (link_sample_t){0} : s.link;
	netdiag_t n = d->net;
	log_sdio_t k = d->sdio;
	const char *event = final ? "end" : roon_log_state() == ROON_LOG_ARMED ? "start" : "sample";
	int len = snprintf(row, sizeof(row),
		"%s,%u,%s,%s,%d,%s,%s,%s,%s,%s,%d,%d,%d,%d,%d,%d,%d,%u,%u,%d,%u,%u,%u,%u,%u,"
		"%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%d,%d,%d,%d\n",
		stamp, now, event, modes[sq_mode()], power_screen_is_on(), s.link.module ? s.link.module : "",
		d->brcm ? "brcmfmac" : "", d->firmware, ps[s.power], s.stale ? "stale" : states[w.state],
		w.has_ip, w.rssi, w.mhz, w.mbps, d->kbps, sq_rate(), sq_buffer_ms(), s.refills, s.refill_tick,
		s.refill_rssi, s.reconnects, s.gaps, s.gap_tick, s.last_gap_ms, s.max_gap_ms,
		n.has_wlan ? (int64_t)n.rx_errors : -1, n.has_wlan ? (int64_t)n.rx_dropped : -1,
		n.has_csum ? (int64_t)n.tcp_csum : -1, n.has_tcp ? (int64_t)n.tcp_errors : -1,
		n.has_tcp ? (int64_t)n.tcp_retrans : -1, k.available ? (int)k.seq : -1,
		k.available ? (int)k.header : -1, k.available ? (int)k.bus : -1, k.available ? (int)k.overruns : -1);
	if (len > 0 && (size_t)len < sizeof(row)) append_sample(row, sync || final);
	else log_state = ROON_LOG_FAILED;
}

static void *monitor(void *unused) {
	(void)unused;
	thread_be_background("roon-diag");
	roon_diag_t d = {.kbps = -1};
	netdiag_t prev = {0};
	log_sdio_t base = log_sdio_stats();
	uint32_t prior = 0;
	unsigned count = 0;
	identify(&d);
	for (;;) {
		struct timespec next;
		clock_gettime(CLOCK_MONOTONIC, &next);
		uint32_t now = (uint32_t)next.tv_sec * 1000u + next.tv_nsec / 1000000;
		sample(&d, &prev, base, now - prior);
		prior = now;
		pthread_mutex_lock(&lock);
		snapshot = d;
		bool final = !running;
		pthread_mutex_unlock(&lock);
		if (requested()) record(&d, now, final, count++ % 10 == 0);
		if (final) break;
		next.tv_sec++;
		pthread_mutex_lock(&lock);
		if (running) pthread_cond_timedwait(&wake, &lock, &next);
		pthread_mutex_unlock(&lock);
	}
	return NULL;
}

void roon_diag_start(void) {
	pthread_mutex_lock(&lock);
	snapshot = (roon_diag_t){.kbps = -1};
	if (log_state == ROON_LOG_WORKER) log_state = ROON_LOG_OFF;
	pthread_condattr_t attr;
	pthread_condattr_init(&attr);
	running = !pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) && !pthread_cond_init(&wake, &attr);
	pthread_condattr_destroy(&attr);
	started = running && !pthread_create(&thread, NULL, monitor, NULL);
	if (!started) {
		if (running) pthread_cond_destroy(&wake);
		running = false;
		log_state = ROON_LOG_WORKER;
	}
	pthread_mutex_unlock(&lock);
}

void roon_diag_stop(void) {
	if (!started) return;
	pthread_mutex_lock(&lock);
	running = false;
	pthread_cond_signal(&wake);
	pthread_mutex_unlock(&lock);
	pthread_join(thread, NULL);
	pthread_cond_destroy(&wake);
	started = false;
	int expected = ROON_LOG_WRITING;
	atomic_compare_exchange_strong(&log_state, &expected, ROON_LOG_ARMED);
}
