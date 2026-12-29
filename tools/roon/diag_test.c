// From sonix-player, link with src/system/{remote/roon_diag,net/linkstats}.c
// and -I. -pthread. Run in an empty temporary directory.
#include "src/system/remote/roon_diag.h"
#include "src/system/remote/squeezelite.h"
#include "src/system/net/linkstats.h"
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static atomic_bool mounted, writable;
static atomic_uint count;
void thread_be_background(const char *name) { (void)name; }
bool storage_sd_ready(void) { return mounted; }
bool storage_sd_writable(void) { return writable; }
const char *storage_sd_root(void) { return "."; }
bool power_screen_is_on(void) { return false; }
sq_mode_t sq_mode(void) { return SQ_HIGH; }
int sq_rate(void) { return 96000; }
int sq_buffer_ms(void) { return 1800; }
log_sdio_t log_sdio_stats(void) {
	return (log_sdio_t){.available = true, .seq = 100 + count};
}
void netdiag_read(netdiag_t *out) {
	unsigned n = count;
	*out = (netdiag_t){.has_wlan = true, .has_tcp = true, .has_csum = true,
					   .rx_bytes = 40000 + n * 10000, .rx_dropped = 500 + n, .rx_errors = 300 + n,
					   .tcp_csum = 900 + n, .tcp_errors = 950 + n, .tcp_retrans = 50 + n};
}

static off_t length(const char *path) {
	struct stat st;
	assert(!stat(path, &st));
	return st.st_size;
}

static void wait_state(roon_log_state_t state) {
	for (int i = 0; i < 400 && roon_log_state() != state; i++) usleep(10000);
	assert(roon_log_state() == state);
}

static const char *file = "roon-wifi.csv";
int main(void) {
	assert(access(file, F_OK) && access("roon-wifi-prev.csv", F_OK));
	assert(roon_log_state() == ROON_LOG_OFF);
	roon_log_set(true);
	wait_state(ROON_LOG_CARD);
	mounted = true;
	roon_log_set(true);
	wait_state(ROON_LOG_CARD);
	assert(access(file, F_OK));
	writable = true;
	roon_log_set(false);
	linkstats_sample((link_sample_t){.module = "AP6212A", .state = WIFI_STATE_CONNECTED,
					 .has_ip = true, .rssi = -65, .mhz = 2412, .mbps = 7}, false);
	linkstats_begin();
	roon_diag_start();
	for (int i = 0; i < 300 && !roon_diag_get().net.has_wlan; i++) usleep(10000);
	assert(roon_diag_get().net.has_wlan && access(file, F_OK));
	assert(!roon_diag_get().net.tcp_csum && !roon_diag_get().sdio.seq);
	roon_log_set(true);
	linkstats_gap(true, 730);
	linkstats_refill();
	count = 7;
	wait_state(ROON_LOG_WRITING);
	roon_diag_t d = roon_diag_get();
	assert(d.sdio.seq == 7 && d.net.tcp_csum == 7 && d.net.rx_dropped == 7);
	assert(d.net.rx_errors == 7 && d.net.tcp_errors == 7 && d.net.tcp_retrans == 7 && d.kbps > 0);
	roon_diag_stop();
	wait_state(ROON_LOG_ARMED);
	assert(length(file) > 400);
	// Model an export followed by remount. Logging stays off until rearmed.
	roon_diag_start();
	wait_state(ROON_LOG_WRITING);
	mounted = false;
	roon_log_release();
	wait_state(ROON_LOG_CARD);
	off_t saved = length(file);
	mounted = true;
	roon_diag_stop();
	assert(length(file) == saved);
	assert(!rename(file, "example.csv"));

	// A foreign file and a link must never receive CSV data.
	FILE *f = fopen(file, "wx");
	assert(f && fputs("untouched", f) >= 0 && !fclose(f));
	roon_log_set(true);
	roon_diag_start();
	wait_state(ROON_LOG_FAILED);
	roon_diag_stop();
	assert(length(file) == 9);
	assert(!rename(file, "foreign"));
	assert(!symlink("foreign", file));
	roon_log_set(true);
	roon_diag_start();
	wait_state(ROON_LOG_FAILED);
	roon_diag_stop();
	assert(length("foreign") == 9 && !unlink(file));

	// A full log rotates once, with the header repeated in the new file.
	roon_log_set(true);
	roon_diag_start();
	wait_state(ROON_LOG_WRITING);
	roon_diag_stop();
	assert(!truncate(file, 2 * 1024 * 1024));
	roon_diag_start();
	wait_state(ROON_LOG_WRITING);
	assert(length("roon-wifi-prev.csv") == 2 * 1024 * 1024 && length(file) < 1024);
	roon_log_set(false);
	saved = length(file);
	roon_diag_stop();
	assert(length(file) == saved);
	puts("Session totals, card checks, opt-in, detach, file protection and rotation OK");
}
