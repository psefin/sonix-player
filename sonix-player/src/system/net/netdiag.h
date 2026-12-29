#pragma once

#include <stdbool.h>
#include <stdint.h>

// Absolute Linux counters. WLAN covers wlan0 only. TCP covers the whole
// network namespace and InCsumErrors may be absent on older kernels.
typedef struct {
	uint64_t rx_bytes, rx_errors, rx_dropped;
	uint64_t tcp_csum, tcp_errors, tcp_retrans;
	bool has_wlan, has_tcp, has_csum;
} netdiag_t;

// Replaces the snapshot, including availability flags. Call on a worker.
void netdiag_read(netdiag_t *out);
