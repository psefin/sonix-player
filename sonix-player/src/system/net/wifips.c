#include "wifips.h"
#ifndef HOST_BUILD
#include <linux/genetlink.h>
#include <linux/nl80211.h>
#include <net/if.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

// The firmware has wpa_cli but no iw or libnl. Only two small requests
// are needed after resolving the nl80211 family.
struct request {
	struct nlmsghdr header;
	struct genlmsghdr gen;
	unsigned char attrs[32];
};

static void attr(struct request *r, int type, const void *data, size_t size) {
	struct nlattr a = {.nla_type = type, .nla_len = NLA_HDRLEN + size};
	unsigned char *dst = (unsigned char *)r + r->header.nlmsg_len;
	memcpy(dst, &a, sizeof(a));
	memcpy(dst + NLA_HDRLEN, data, size);
	r->header.nlmsg_len += NLA_ALIGN(a.nla_len);
}

static int query(int fd, unsigned family, unsigned cmd, unsigned index, int state) {
	struct request r = {
		.header = {.nlmsg_len = NLMSG_HDRLEN + GENL_HDRLEN, .nlmsg_type = family,
				   .nlmsg_flags = NLM_F_REQUEST, .nlmsg_seq = cmd},
		.gen = {.cmd = cmd, .version = 1},
	};
	bool resolve = family == GENL_ID_CTRL;
	if (resolve) {
		attr(&r, CTRL_ATTR_FAMILY_NAME, "nl80211", sizeof("nl80211"));
	} else {
		attr(&r, NL80211_ATTR_IFINDEX, &index, sizeof(index));
		if (state >= 0) {
			attr(&r, NL80211_ATTR_PS_STATE, &state, sizeof(state));
			r.header.nlmsg_flags |= NLM_F_ACK;
		}
	}
	struct sockaddr_nl kernel = {.nl_family = AF_NETLINK};
	if (sendto(fd, &r, r.header.nlmsg_len, 0, (struct sockaddr *)&kernel, sizeof(kernel)) < 0) return -1;
	uint32_t data[2048];
	struct sockaddr_nl from = {0};
	socklen_t len = sizeof(from);
	int n = recvfrom(fd, data, sizeof(data), 0, (struct sockaddr *)&from, &len);
	struct nlmsghdr *h = (void *)data;
	if (n < NLMSG_HDRLEN || from.nl_pid || !NLMSG_OK(h, n) || h->nlmsg_seq != cmd) return -1;
	if (h->nlmsg_type == NLMSG_ERROR) {
		struct nlmsgerr *err = NLMSG_DATA(h);
		return state >= 0 && h->nlmsg_len >= NLMSG_LENGTH(sizeof(*err)) && !err->error ? 0 : -1;
	}
	if (h->nlmsg_type != family || state >= 0) return -1;
	unsigned key = resolve ? CTRL_ATTR_FAMILY_ID : NL80211_ATTR_PS_STATE;
	unsigned size = resolve ? sizeof(uint16_t) : sizeof(uint32_t);
	for (unsigned pos = NLMSG_HDRLEN + GENL_HDRLEN; pos + NLA_HDRLEN <= h->nlmsg_len;) {
		struct nlattr *a = (void *)((char *)data + pos);
		if (a->nla_len < NLA_HDRLEN || pos + a->nla_len > h->nlmsg_len) break;
		if (a->nla_type == key && a->nla_len == NLA_HDRLEN + size) {
			uint32_t value = 0;
			memcpy(&value, (char *)a + NLA_HDRLEN, size);
			return value;
		}
		pos += NLA_ALIGN(a->nla_len);
	}
	return -1;
}

static int power_save(unsigned index, int set) {
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0) return -1;
	struct timeval timeout = {.tv_usec = 250000};
	int result = -1;
	if (!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout))) {
		int family = query(fd, GENL_ID_CTRL, CTRL_CMD_GETFAMILY, 0, -1);
		if (family > GENL_ID_CTRL && (set < 0 || !query(fd, family, NL80211_CMD_SET_POWER_SAVE, index, set)))
			result = query(fd, family, NL80211_CMD_GET_POWER_SAVE, index, -1);
	}
	close(fd);
	return result;
}
#endif

wifi_ps_t wifi_ps_update(const char *iface, bool protect) {
#ifdef HOST_BUILD
	(void)iface;
	return protect ? PS_UNAVAILABLE : PS_DEFAULT;
#else
	static unsigned saved, current;
	static wifi_ps_t status;
	if (!protect && !saved) return status = PS_DEFAULT;
	unsigned index = if_nametoindex(iface);
	if (!index) return saved ? PS_RESTORE_FAILED : PS_UNAVAILABLE;
	if (index != current) {
		// An interface recreated by the driver has its own default.
		current = index;
		saved = 0;
		status = PS_DEFAULT;
	}
	if (!protect) {
		if (saved && power_save(saved, NL80211_PS_ENABLED) != NL80211_PS_ENABLED)
			return status = PS_RESTORE_FAILED;
		saved = 0;
		return status = PS_DEFAULT;
	}
	if (status == PS_DISABLED || status == PS_UNAVAILABLE) return status;
	int original = power_save(index, -1);
	if (original == NL80211_PS_DISABLED) return status = PS_DISABLED;
	if (original != NL80211_PS_ENABLED) return status = PS_UNAVAILABLE;
	saved = index;
	if (power_save(index, NL80211_PS_DISABLED) == NL80211_PS_DISABLED) return status = PS_DISABLED;
	return status = PS_UNAVAILABLE;
#endif
}
