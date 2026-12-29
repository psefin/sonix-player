#pragma once

#include "wifi.h"
#include "wifips.h"

typedef struct {
	wifi_state_t state;
	bool has_ip;
	int rssi, mhz, mbps;
	const char *module;
} link_sample_t;

typedef struct {
	link_sample_t link;
	unsigned refills, reconnects, gaps, max_gap_ms;
	unsigned last_gap_ms, gap_tick, refill_tick;
	wifi_ps_t power;
	int weakest, refill_rssi;
	bool stale;
} link_stats_t;

void linkstats_sample(link_sample_t sample, bool disconnected);
void linkstats_begin(void);
void linkstats_end(void);
void linkstats_refill(void);
link_stats_t linkstats_get(void);
void linkstats_gap(bool start, unsigned duration);
void linkstats_power(wifi_ps_t power);
