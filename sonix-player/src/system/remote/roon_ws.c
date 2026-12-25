// IPv4 SOOD discovery and RFC 6455 transport for the local Roon extension.
#include "roon_native.h"
#include "../core/sha1.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SERVICE "00720724-5143-4a9b-abac-0e50cba674bb"

static bool random_bytes(void *data, size_t n) {
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0) return false;
	ssize_t count = read(fd, data, n);
	close(fd);
	return count == (ssize_t)n;
}

static int ready(int fd, short events, int ms) {
	struct pollfd p = {fd, events, 0};
	while (sq_enabled() && ms > 0) {
		int n = poll(&p, 1, ms > 100 ? 100 : ms);
		if (n > 0) return p.revents & events ? 1 : -1;
		if (n < 0 && errno != EINTR) return -1;
		ms -= 100;
	}
	return sq_enabled() ? 0 : -1;
}

int roon_ready(int fd, int ms) { return ready(fd, POLLIN, ms); }

static int service_port(unsigned char *p, size_t n) {
	if (n < 6 || memcmp(p, "SOOD\2", 5)) return 0;
	bool service = false, unique = false;
	unsigned port = 0;
	for (size_t i = 6; i < n;) {
		unsigned k = p[i++];
		if (!k || i + k + 2 > n) return 0;
		unsigned char *name = p + i;
		i += k;
		unsigned v = p[i] * 256 + p[i + 1];
		i += 2;
		if (v == 65535) continue;
		if (i + v > n) return 0;
		if (k == 10 && !memcmp(name, "service_id", k) && v == 36 && !memcmp(p+i, SERVICE, v)) service = true;
		if (k == 9 && !memcmp(name, "unique_id", k) && v) unique = true;
		if (k == 9 && !memcmp(name, "http_port", k) && v <= 5) {
			port = 0;
			for (unsigned j = 0; j < v; j++) {
				unsigned digit = p[i+j] - '0';
				if (digit > 9) return 0;
				port = port * 10 + digit;
			}
		}
		i += v;
	}
	return service && unique && port <= 65535 ? port : 0;
}

static bool discover(int fd, struct sockaddr_in *addr) {
	char query[] = "SOOD\2Q\20query_service_id\0\44" SERVICE "\4_tid\0\44xxxxxxxx-xxxx-4xxx-8xxx-xxxxxxxxxxxx";
	unsigned char bytes[36];
	if (!random_bytes(bytes, sizeof(bytes))) return false;
	char *id = query + sizeof(query) - 37;
	for (int i = 0; i < 36; i++)
		if (id[i] == 'x') id[i] = "0123456789abcdef"[bytes[i] & 15];
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	*addr = (struct sockaddr_in){.sin_family = AF_INET, .sin_port = htons(9003)};
	const char *dest[] = {"239.255.90.90", "255.255.255.255"};
#ifdef HOST_BUILD
	const char *test = getenv("SONIX_TEST_SOOD_PORT");
	if (test) {
		dest[0] = "127.0.0.1";
		addr->sin_port = htons(atoi(test));
		dest[1] = NULL;
	}
#endif
	for (int i = 0; i < 2 && dest[i]; i++) {
		inet_pton(AF_INET, dest[i], &addr->sin_addr);
		sendto(fd, query, sizeof(query)-1, 0, (struct sockaddr *)addr, sizeof(*addr));
	}
	for (int i = 0; i < 20 && roon_ready(fd, 1500) == 1; i++) {
		unsigned char packet[4096];
		socklen_t len = sizeof(*addr);
		ssize_t n = recvfrom(fd, packet, sizeof(packet), MSG_DONTWAIT, (struct sockaddr *)addr, &len);
		int port = n > 0 ? service_port(packet, n) : 0;
		if (port) {
			addr->sin_port = htons(port);
			return true;
		}
	}
	return false;
}

static bool transfer(int fd, void *buf, size_t n, bool writing) {
	char *p = buf;
	while (n && sq_enabled()) {
		if (ready(fd, writing ? POLLOUT : POLLIN, 3500) != 1) return false;
		ssize_t r = writing ? send(fd, p, n, MSG_NOSIGNAL) : recv(fd, p, n, 0);
		if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
		if (r <= 0) return false;
		p += r;
		n -= r;
	}
	return !n;
}

static void encode(const unsigned char *p, size_t n, char *out) {
	const char *table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	for (size_t i = 0; i < n; i += 3) {
		unsigned x = p[i] << 16;
		if (i+1 < n) x |= p[i+1] << 8;
		if (i+2 < n) x |= p[i+2];
		*out++ = table[x >> 18];
		*out++ = table[(x >> 12) & 63];
		*out++ = i+1 < n ? table[(x >> 6) & 63] : '=';
		*out++ = i+2 < n ? table[x & 63] : '=';
	}
	*out = 0;
}

static bool upgrade(int fd, struct sockaddr_in addr) {
	int error = 0;
	socklen_t len = sizeof(error);
	if (fcntl(fd, F_SETFL, O_NONBLOCK) ||
		(connect(fd, (struct sockaddr *)&addr, sizeof(addr)) && errno != EINPROGRESS) ||
		ready(fd, POLLOUT, 3000) != 1 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error) return false;
	unsigned char bytes[20];
	char key[80], accept[32], buf[4096], ip[16];
	if (!random_bytes(bytes, 16)) return false;
	encode(bytes, 16, key);
	int n = snprintf(buf, sizeof(buf), "GET /api HTTP/1.1\r\nHost: %s:%d\r\nUpgrade: websocket\r\n"
		"Connection: Upgrade\r\nSec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n",
		inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip)), ntohs(addr.sin_port), key);
	if (!transfer(fd, buf, n, true)) return false;
	strcat(key, "258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
	sha1(key, strlen(key), bytes);
	encode(bytes, 20, accept);
	bool valid = false;
	for (size_t i = 0; i < sizeof(buf)-1; i++) {
		if (!transfer(fd, buf+i, 1, false)) return false;
		if (i < 3 || memcmp(buf+i-3, "\r\n\r\n", 4)) continue;
		buf[i+1] = 0;
		if (strncmp(buf, "HTTP/1.1 101 ", 13)) return false;
		char *save;
		for (char *s = strtok_r(buf, "\r\n", &save); s; s = strtok_r(NULL, "\r\n", &save))
			if (!strncasecmp(s, "Sec-WebSocket-Accept:", 21))
				valid = !strcmp(s+21+strspn(s+21, " \t"), accept);
		return valid;
	}
	return false;
}

int roon_connect(void) {
	struct sockaddr_in addr;
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) return -1;
	bool found = discover(fd, &addr);
	close(fd);
	if (!found) return -1;
	fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0 || upgrade(fd, addr)) return fd;
	close(fd);
	return -1;
}

bool roon_send(int fd, unsigned opcode, const void *data, size_t n) {
	unsigned char frame[4104], mask[4];
	if (n > 4096 || !random_bytes(mask, 4)) return false;
	frame[0] = 128 | opcode;
	frame[1] = 128 | (n < 126 ? n : 126);
	size_t i = 2;
	if (n >= 126) {
		frame[i++] = n >> 8;
		frame[i++] = n;
	}
	memcpy(frame+i, mask, 4);
	i += 4;
	for (size_t j = 0; j < n; j++) frame[i++] = ((const unsigned char *)data)[j] ^ mask[j%4];
	return transfer(fd, frame, i, true);
}

// Caller frees *data on all paths. A standalone ping/pong yields a null message.
bool roon_receive(int fd, char **data, size_t *len) {
	*data = NULL;
	*len = 0;
	for (;;) {
		unsigned char h[8];
		if (!transfer(fd, h, 2, false) || (h[0] & 112) || (h[1] & 128)) return false;
		int op = h[0] & 15;
		bool fin = h[0] & 128;
		uint64_t n = h[1];
		if (n >= 126) {
			int count = n == 126 ? 2 : 8;
			if (!transfer(fd, h, count, false)) return false;
			n = 0;
			for (int i = 0; i < count; i++) n = n * 256 + h[i];
		}
		if (op == 9 || op == 10) {
			char ctrl[125];
			if (!fin || n > 125 || !transfer(fd, ctrl, n, false)) return false;
			if (op == 9 && !roon_send(fd, 10, ctrl, n)) return false;
			if (!*data) return true;
			continue;
		}
		if ((*data ? op != 0 : (op != 1 && op != 2)) || n > 524288 - *len) return false;
		char *next = realloc(*data, *len+n+1);
		if (!next) return false;
		*data = next;
		if (!transfer(fd, next + *len, n, false)) return false;
		*len += n;
		next[*len] = 0;
		if (fin) return true;
	}
}
