#include "netdiag.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
	const char *name;
	uint64_t value;
	bool valid;
} counter_t;

// Walk the heading and values together. Ignore unrelated counters, some of
// which can legitimately be negative (e.g. Tcp MaxConn).
static void counters(char *names, char *values, counter_t fields[3]) {
	const char *space = " \t\r\n";
	char *a, *b;
	char *key = strtok_r(names, space, &a);
	char *token = strtok_r(values, space, &b);
	while (key && token) {
		for (int i = 0; i < 3; i++) {
			if (strcmp(key, fields[i].name)) continue;
			if (*token < '0' || *token > '9') break;
			char *end;
			errno = 0;
			uint64_t value = strtoull(token, &end, 10);
			if (!errno && !*end) {
				fields[i].value = value;
				fields[i].valid = true;
			}
			break;
		}
		key = strtok_r(NULL, space, &a);
		token = strtok_r(NULL, space, &b);
	}
}

static void read_wlan(FILE *file, netdiag_t *out) {
	char header[512], row[512];
	if (!fgets(header, sizeof(header), file) || !fgets(header, sizeof(header), file)) return;
	// The transmit heading repeats the same names. Only use the receive side.
	char *rx = strchr(header, '|');
	if (!rx) return;
	char *tx = strchr(++rx, '|');
	if (!tx) return;
	*tx = '\0';
	while (fgets(row, sizeof(row), file)) {
		char *iface = row + strspn(row, " \t");
		if (strncmp(iface, "wlan0:", 6)) continue;
		counter_t fields[] = {{.name = "bytes"}, {.name = "errs"}, {.name = "drop"}};
		counters(rx, iface + 6, fields);
		if (fields[0].valid && fields[1].valid && fields[2].valid) {
			out->rx_bytes = fields[0].value;
			out->rx_errors = fields[1].value;
			out->rx_dropped = fields[2].value;
			out->has_wlan = true;
		}
		break;
	}
}

static void read_tcp(FILE *file, netdiag_t *out) {
	char header[1024], row[1024];
	while (fgets(header, sizeof(header), file)) {
		if (strncmp(header, "Tcp:", 4)) continue;
		if (!fgets(row, sizeof(row), file) || strncmp(row, "Tcp:", 4)) return;
		counter_t fields[] = {{.name = "InErrs"}, {.name = "RetransSegs"}, {.name = "InCsumErrors"}};
		counters(header + 4, row + 4, fields);
		if (fields[0].valid && fields[1].valid) {
			out->tcp_errors = fields[0].value;
			out->tcp_retrans = fields[1].value;
			out->has_tcp = true;
		}
		if (fields[2].valid) {
			out->tcp_csum = fields[2].value;
			out->has_csum = true;
		}
		return;
	}
}

void netdiag_read(netdiag_t *out) {
	*out = (netdiag_t){0};
	FILE *file = fopen("/proc/net/dev", "re");
	if (file) {
		read_wlan(file, out);
		fclose(file);
	}
	file = fopen("/proc/net/snmp", "re");
	if (file) {
		read_tcp(file, out);
		fclose(file);
	}
}
