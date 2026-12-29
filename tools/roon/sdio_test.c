// From sonix-player: gcc -O2 -DHOST_BUILD -I. -ffunction-sections -fdata-sections src/system/core/logging.c ../tools/roon/sdio_test.c -Wl,--gc-sections,--wrap=open,--wrap=read,--wrap=lseek -pthread -o /tmp/sonix-sdio-test
#include "src/system/core/logging.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

enum { MOCK_FD = 37 };
static unsigned step;

int __wrap_open(const char *path, int flags, ...) {
	assert(!strcmp(path, "/dev/kmsg") && (flags & O_NONBLOCK));
	return MOCK_FD;
}

off_t __wrap_lseek(int fd, off_t pos, int whence) {
	assert(fd == MOCK_FD && !pos && whence == SEEK_END);
	return 0;
}

ssize_t __wrap_read(int fd, void *out, size_t size) {
	assert(fd == MOCK_FD);
	const char *line;
	switch (step++) {
	case 0: errno = EINTR; return -1;
	case 1: errno = EPIPE; return -1;
	case 2: line = "3,2,1200,-;brcmfmac: brcmf_sdio_hdparse: HW header checksum error\n"; break;
	case 3: line = "3,3,1200,-;brcmfmac: brcmf_sdio_txfail: sdio error, abort command and terminate frame\n"; break;
	case 4: line = "3,4,1200,-;brcmfmac: brcmf_sdio_hdparse: seq 42: max tx seq number error\n"; break;
	case 5: line = "3,5,1200,-;another driver: HW header checksum error\n"; break;
	case 6: line = "11,6,1200,-;brcmfmac: brcmf_sdio_hdparse: HW header checksum error\n"; break;
	case 7: errno = EAGAIN; return -1;
	case 38: errno = EAGAIN; return -1;
	case 39: errno = EIO; return -1;
	case 40: errno = EAGAIN; return -1;
	default: line = "3,7,1500,-;brcmfmac: brcmf_sdio_hdparse: seq 76: sequence number error, expect 75\n"; break;
	}
	size_t len = strlen(line);
	assert(len < size);
	memcpy(out, line, len);
	return len;
}

int main(void) {
	assert(!log_sdio_stats().available);
	logging_follow_kernel();
	log_sdio_t stats = log_sdio_stats();
	assert(stats.available && stats.header == 1 && stats.bus == 1 && stats.overruns == 1 && stats.seq == 0);
	logging_follow_kernel();
	stats = log_sdio_stats();
	assert(stats.available && stats.seq == 30 && stats.overruns == 1);
	logging_follow_kernel();
	assert(!log_sdio_stats().available);
	logging_follow_kernel();
	assert(log_sdio_stats().available && log_sdio_stats().seq == 30);
}
