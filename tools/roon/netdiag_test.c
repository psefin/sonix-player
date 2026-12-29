// From the repository root:
// cc -I. tools/roon/netdiag_test.c sonix-player/src/system/net/netdiag.c -Wl,--wrap=fopen -o /tmp/netdiag_test
#include "sonix-player/src/system/net/netdiag.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const char *dev, *snmp;

FILE *__wrap_fopen(const char *path, const char *mode) {
	assert(*mode == 'r');
	assert(!strcmp(path, "/proc/net/dev") || !strcmp(path, "/proc/net/snmp"));
	const char *data = !strcmp(path, "/proc/net/dev") ? dev : snmp;
	return data ? fmemopen((void *)data, strlen(data), "r") : NULL;
}

int main(void) {
	netdiag_t n;
	dev = "Inter-| Receive | Transmit\n"
		  " face |bytes packets errs drop fifo frame compressed multicast|bytes packets errs drop\n"
		  "wlan01: 111 222 333 444 0 0 0 0 0 0 0 0\n"
		  " wlan0: 4294967297 42 7 11 0 0 0 0 999 888 777 666\n"
		  " wlan1: 33 22 11 0 0 0 0 0 0 0 0 0\n";
	snmp = "Udp: InCsumErrors InErrs\nUdp: 80 90\n"
		   "Tcp: MaxConn InCsumErrors NewCounter RetransSegs InErrs\n"
		   "Tcp: -1 4 5 9000000000 17\n";
	netdiag_read(&n);
	assert(n.has_wlan && n.rx_bytes == 4294967297ULL && n.rx_errors == 7 && n.rx_dropped == 11);
	assert(n.has_tcp && n.tcp_retrans == 9000000000ULL && n.tcp_errors == 17);
	assert(n.has_csum && n.tcp_csum == 4);

	dev = "Inter-|Receive|Transmit\nface |drop errs bytes|bytes errs drop\n\twlan0:0 1 2 3 4 5\n";
	snmp = "Tcp: InErrs RetransSegs\nTcp: 0 0\n";
	netdiag_read(&n);
	assert(n.has_wlan && n.rx_bytes == 2 && n.rx_errors == 1 && n.rx_dropped == 0);
	assert(n.has_tcp && !n.tcp_retrans && !n.tcp_errors);
	assert(!n.has_csum && !n.tcp_csum);

	dev = "Inter-|Receive|Transmit\nface |bytes errs drop|bytes errs drop\neth0: 4 5 6 7 8 9\n";
	snmp = "Tcp: InCsumErrors InErrs RetransSegs\nTcp: 7 3\n";
	netdiag_read(&n);
	assert(!n.has_wlan && !n.rx_bytes && !n.has_tcp && n.has_csum && n.tcp_csum == 7);

	dev = "Inter-|Receive|Transmit\nface |bytes errs drop|bytes\nwlan0: 18446744073709551616 1 0 2\n";
	snmp = "Tcp: InErrs RetransSegs InCsumErrors\nTcp: -1 2 3x\n";
	netdiag_read(&n);
	assert(!n.has_wlan && !n.has_tcp && !n.has_csum);

	dev = NULL;
	snmp = "Tcp: InErrs RetransSegs InCsumErrors\nUdp: 1 2 3\n";
	netdiag_read(&n);
	assert(!n.has_wlan && !n.has_tcp && !n.has_csum);
	snmp = NULL;
	netdiag_read(&n);
	assert(!n.has_wlan && !n.has_tcp && !n.has_csum);
	puts("Network counter tests passed");
}
