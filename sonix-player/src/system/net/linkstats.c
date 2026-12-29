#include "linkstats.h"
#include <pthread.h>
#include <time.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static link_stats_t stats;
static bool active, associated, lost;
static time_t sampled;

static bool stale(void) {
	// Allow for the ten-second screen-off polling interval.
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return stats.link.state != WIFI_STATE_OFF && now.tv_sec - sampled > 15;
}

static void observe(void) {
	if (stats.link.state == WIFI_STATE_CONNECTED) {
		if (lost) stats.reconnects++;
		associated = true;
		lost = false;
		if (stats.link.rssi < stats.weakest) stats.weakest = stats.link.rssi;
	}
}

void linkstats_sample(link_sample_t sample, bool disconnected) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	pthread_mutex_lock(&lock);
	sampled = now.tv_sec;
	stats.link = sample;
	if (active) {
		// A failed poll, a scan or a missing DHCP lease cannot prove link loss.
		if (disconnected && associated) lost = true;
		observe();
	}
	pthread_mutex_unlock(&lock);
}

void linkstats_begin(void) {
	pthread_mutex_lock(&lock);
	stats = (link_stats_t){.link = stats.link, .power = stats.power};
	active = true;
	associated = lost = false;
	if (!stale()) observe();
	pthread_mutex_unlock(&lock);
}

void linkstats_end(void) {
	pthread_mutex_lock(&lock);
	active = false;
	pthread_mutex_unlock(&lock);
}

static unsigned tick_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (unsigned)now.tv_sec * 1000u + now.tv_nsec / 1000000;
}

void linkstats_refill(void) {
	pthread_mutex_lock(&lock);
	stats.refills++;
	stats.refill_tick = tick_ms();
	stats.refill_rssi = stale() ? 0 : stats.link.rssi;
	pthread_mutex_unlock(&lock);
}

link_stats_t linkstats_get(void) {
	pthread_mutex_lock(&lock);
	link_stats_t result = stats;
	result.stale = stale();
	pthread_mutex_unlock(&lock);
	return result;
}

void linkstats_gap(bool start, unsigned duration) {
	pthread_mutex_lock(&lock);
	if (start) {
		stats.gaps++;
		stats.gap_tick = tick_ms() - duration;
	}
	stats.last_gap_ms = duration;
	if (duration > stats.max_gap_ms) stats.max_gap_ms = duration;
	pthread_mutex_unlock(&lock);
}

void linkstats_power(wifi_ps_t power) {
	pthread_mutex_lock(&lock);
	stats.power = power;
	pthread_mutex_unlock(&lock);
}
