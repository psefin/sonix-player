#include "webdav_client.h"
#include "src/system/ebook/epub_xml.h"
#include "src/system/net/http.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>

// Paths in the index are decoded. Encode exactly once, preserving separators.
static bool path_decode(char *out, const char *s) {
	size_t n = 0;
	while (*s) {
		unsigned char ch = *s++;
		if (ch == '%') {
			unsigned v;
			if (!isxdigit((unsigned char)s[0]) || !isxdigit((unsigned char)s[1]) || sscanf(s, "%2x", &v) != 1 || v == '/')
				return false;
			ch = v;
			s += 2;
		}
		if (ch < 32 || ch == 127 || ch == '\\' || n >= DAV_PATH - 2)
			return false;
		if (ch == '/' && n && out[n - 1] == '/')
			continue;
		out[n++] = ch;
	}
	if (n > 1 && out[n - 1] == '/')
		n--;
	out[n] = 0;
	return n && *out == '/' && !strstr(out, "/../") && !strstr(out, "/./") && strcmp(strrchr(out, '/'), "/..") && strcmp(strrchr(out, '/'), "/.");
}

bool dav_client_init(dav_client_t *c, const dav_account_t *a) {
	if (strncmp(a->server, "https://", 8) || !a->user[0] || !a->password[0] || strchr(a->user, ':') || strpbrk(a->server, "@?# \t\r\n\\"))
		return false;
	size_t n = strcspn(a->server + 8, "/");
	if (!n)
		return false;
	snprintf(c->origin, sizeof(c->origin), "%.*s", (int)n + 8, a->server);
	char root[264];
	snprintf(root, sizeof(root), "%s/%s", a->server + 8 + n, a->folder);
	if (!path_decode(c->root, root))
		return false;
	char raw[256];
	int count = snprintf(raw, sizeof(raw), "%s:%s", a->user, a->password);
	static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	char *p = c->auth;
	for (int i = 0; i < count; i += 3) {
		unsigned v = (unsigned char)raw[i] << 16;
		if (i + 1 < count)
			v |= (unsigned char)raw[i + 1] << 8;
		if (i + 2 < count)
			v |= (unsigned char)raw[i + 2];
		*p++ = table[v >> 18];
		*p++ = table[(v >> 12) & 63];
		*p++ = i + 1 < count ? table[(v >> 6) & 63] : '=';
		*p++ = i + 2 < count ? table[v & 63] : '=';
	}
	*p = 0;
	return true;
}

static bool encode_url(const dav_client_t *c, const char *path, bool list, char url[2048]) {
	if (!path || *path != '/' || !c->origin[0])
		return false;
	size_t pos = snprintf(url, 2048, "%s", c->origin);
	for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
		if (pos + 5 >= 2048)
			return false;
		if (isalnum(*p) || strchr("/-_.~", *p))
			url[pos++] = *p;
		else
			pos += snprintf(url + pos, 4, "%%%02X", *p);
	}
	if (list && url[pos - 1] != '/')
		url[pos++] = '/';
	url[pos] = 0;
	return true;
}

bool dav_stream(const dav_client_t *c, const char *path, http_stream_t *stream, long offset) {
	char url[2048], headers[480];
	snprintf(headers, sizeof(headers), "Authorization: Basic %s\r\nAccept-Encoding: identity\r\n", c->auth);
	return encode_url(c, path, false, url) && http_file_open(stream, url, 18, headers, offset);
}

bool dav_request(const dav_client_t *c, const char *path, bool list, char **body, size_t *len, int *status) {
	static const char query[] = "<D:propfind xmlns:D=\"DAV:\"><D:prop><D:resourcetype/><D:getetag/></D:prop></D:propfind>";
	char url[2048], headers[480];
	if (!encode_url(c, path, list, url))
		return false;
	snprintf(headers, sizeof(headers), "Authorization: Basic %s\r\n%s", c->auth, list ? "Depth: 1\r\n" : "");
	http_req_t req = {.method = list ? "PROPFIND" : "GET", .body = list ? query : NULL, .content_type = "application/xml; charset=utf-8", .extra_headers = headers, .allow_empty_body = true, .private_headers = true};
	return http_request(url, &req, body, len, list ? 8 * 1024 * 1024 : 4 * 1024 * 1024, 20, status) && *status == (list ? 207 : 200) && *len > 0;
}

// A Depth: 1 response must describe the requested collection and its direct
// children only. Never follow a foreign href or enqueue the parent again.
bool dav_parse(const dav_client_t *c, const char *dir, const char *xml, dav_entry_fn visit, void *ctx) {
	epub_xml_t x;
	epub_xml_init(&x, xml);
	bool tag = false, status = false, multi = false, record = false, href = false, collection = false, self = false, closed = false;
	char etag[192] = "", raw[2 * DAV_PATH], path[DAV_PATH];
	while (epub_xml_next(&x)) {
		if (x.event == EPUB_XML_OPEN) {
			if (epub_xml_is(&x, "multistatus"))
				multi = true;
			if (epub_xml_is(&x, "response")) {
				if (record || !multi || closed)
					return false;
				record = true;
				collection = false;
				raw[0] = 0;
				etag[0] = 0;
			}
			if (record && epub_xml_is(&x, "getetag"))
				tag = !x.self_closing;
			if (record && epub_xml_is(&x, "href"))
				href = true;
			if (record && epub_xml_is(&x, "status"))
				status = true;
			if (record && epub_xml_is(&x, "collection"))
				collection = true;
		} else if (x.event == EPUB_XML_TEXT && tag) {
			if (x.text_len < sizeof(etag))
				epub_xml_unescape(etag, sizeof(etag), x.text, x.text_len);
		} else if (x.event == EPUB_XML_TEXT && status) {
			// A multi-status can contain individual access errors. Never publish a
			// partial scan as a successful replacement for the previous library.
			int code;
			if (sscanf(x.text, " HTTP/%*s %d", &code) != 1 || code < 200 || (code >= 300 && code != 404))
				return false;
		} else if (x.event == EPUB_XML_TEXT && href) {
			if (x.text_len >= sizeof(raw))
				return false;
			epub_xml_unescape(raw, sizeof(raw), x.text, x.text_len);
		} else if (x.event == EPUB_XML_CLOSE) {
			if (epub_xml_is(&x, "getetag"))
				tag = false;
			if (epub_xml_is(&x, "href"))
				href = false;
			if (epub_xml_is(&x, "status"))
				status = false;
			if (epub_xml_is(&x, "multistatus"))
				closed = true;
			if (!epub_xml_is(&x, "response"))
				continue;
			if (!record)
				return false;
			record = false;
			const char *s = raw;
			size_t origin = strlen(c->origin);
			if (!strncasecmp(s, c->origin, origin) && s[origin] == '/')
				s += origin;
			if (!path_decode(path, s))
				return false;
			if (!strcmp(path, dir)) {
				self = collection;
				continue;
			}
			size_t prefix = !strcmp(dir, "/") ? 0 : strlen(dir);
			if (strncmp(path, dir, prefix) || path[prefix] != '/' || strchr(path + prefix + 1, '/'))
				return false;
			if (!visit || !visit(ctx, path, collection, etag))
				return false;
		}
	}
	return self && closed && !record;
}
