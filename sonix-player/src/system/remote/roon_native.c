// Local Roon extension. Audio stays on the independent SlimProto connection.
#include "roon_native.h"
#include "../core/json.h"
#include <stdio.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifdef HOST_BUILD
#define AUTH ".sonix-roon.auth"
#else
#define AUTH "/usr/data/sonix-roon.auth"
#endif
#define BINDING AUTH ".output"
#define REG "com.roonlabs.registry:1/"
#define TRANSPORT "com.roonlabs.transport:2/"
#define IMAGE "com.roonlabs.image:1/get_image"
#define OUTPUT "Sonix R3 Pro II"

typedef struct {
	int fd;
	unsigned serial, refresh, image, queue_id, browse_id;
	long browse_start;
	bool loading;
	bool queue_dirty, queue_failed;
	char core[128], zone[128], token[512], output[128];
	bool unsaved;
	sq_track_t track;
} session_t;

// Only opaque identifiers go back into JSON, never user-visible metadata.
static bool identifier(const char *s) {
	if (!*s) return false;
	for (; *s; s++) if (*s <= ' ' || *s > '~' || *s == '"' || *s == '\\') return false;
	return true;
}

static void save_token(session_t *s, const char *token) {
	if (!identifier(token) || !strcmp(s->token, token)) return;
	char path[] = AUTH ".XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) return;
	int n = dprintf(fd, "%s\n%s\n", s->core, token);
	if (close(fd) || n < 0 || rename(path, AUTH)) unlink(path);
}

static bool request(session_t *s, const char *method, const char *body) {
	char msg[4096], headers[128] = "";
	if (body) snprintf(headers, sizeof(headers), "Content-Length: %zu\nContent-Type: application/json\n", strlen(body));
	int n = snprintf(msg, sizeof(msg), "MOO/1 REQUEST %s\nRequest-Id: %u\n%s\n%s",
					 method, ++s->serial, headers, body ? body : "");
	return n > 0 && n < (int)sizeof(msg) && roon_send(s->fd, 2, msg, n);
}

// Roon owns the navigation stack. Only keep one page and one outstanding
// request. The UI never handles server keys or writes to the socket.
#define BROWSE "com.roonlabs.browse:1/"
static pthread_mutex_t library_lock = PTHREAD_MUTEX_INITIALIZER;
static sq_library_t library;
static char keys[SQ_PAGE_SIZE][768], browse_args[2048];
static bool load_page;
static long now_sec(void);

bool sq_library_read(sq_library_t *out) {
	pthread_mutex_lock(&library_lock);
	bool changed = out->revision != library.revision;
	if (changed) *out = library;
	pthread_mutex_unlock(&library_lock);
	return changed;
}

static void page_args(int offset) {
	load_page = true;
	snprintf(browse_args, sizeof(browse_args),
		"\"offset\":%d,\"count\":%d,\"set_display_offset\":%d", offset, SQ_PAGE_SIZE, offset);
}

bool sq_browse(unsigned revision, int command, const char *input) {
	char escaped[768];
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)input; p && *p; p++) {
		if (*p < 32 || n + 2 >= sizeof(escaped)) return false;
		if (*p == '"' || *p == '\\') escaped[n++] = '\\';
		escaped[n++] = *p;
	}
	escaped[n] = 0;
	pthread_mutex_lock(&library_lock);
	bool ok = false;
	if (!sq_enabled() || library.busy || revision != library.revision) goto done;
	load_page = false;
	if (command == SQ_ROOT) strcpy(browse_args, "\"pop_all\":true");
	else if (command == SQ_UP && library.level > 0) strcpy(browse_args, "\"pop_levels\":1");
	else if (command == SQ_PREV_PAGE && library.offset > 0)
		page_args(library.offset > SQ_PAGE_SIZE ? library.offset - SQ_PAGE_SIZE : 0);
	else if (command == SQ_NEXT_PAGE && library.count && library.count < library.total - library.offset)
		page_args(library.offset + library.count);
	else if (command >= 0 && command < library.count && library.items[command].selectable &&
			 library.items[command].input == (n != 0)) {
		snprintf(browse_args, sizeof(browse_args), "\"item_key\":\"%s\",\"set_display_offset\":%d%s%s%s",
			keys[command], library.offset, n ? ",\"input\":\"" : "", escaped, n ? "\"" : "");
	} else goto done;
	library.busy = true;
	library.failed = false;
	library.message[0] = 0;
	library.revision++;
	ok = true;
done:
	pthread_mutex_unlock(&library_lock);
	return ok;
}

static void library_reset(session_t *s) {
	pthread_mutex_lock(&library_lock);
	s->browse_id = 0;
	browse_args[0] = 0;
	library = (sq_library_t){.revision = library.revision + 1, .failed = true};
	pthread_mutex_unlock(&library_lock);
}

static bool sync_library(session_t *s) {
	if (s->browse_id) {
		if (now_sec() - s->browse_start > 12) library_reset(s);
		return true;
	}
	char body[2400];
	pthread_mutex_lock(&library_lock);
	if (!browse_args[0]) {
		pthread_mutex_unlock(&library_lock);
		return true;
	}
	s->loading = load_page;
	if (s->loading)
		snprintf(body, sizeof(body), "{\"hierarchy\":\"browse\",%s}", browse_args);
	else
		snprintf(body, sizeof(body), "{\"hierarchy\":\"browse\",\"zone_or_output_id\":\"%s\",%s}",
			s->output, browse_args);
	browse_args[0] = 0;
	pthread_mutex_unlock(&library_lock);
	if (!s->track.online) {
		library_reset(s);
		return true;
	}
	s->browse_id = s->serial + 1;
	s->browse_start = now_sec();
	return request(s, s->loading ? BROWSE "load" : BROWSE "browse", body);
}

static bool library_page(json_doc_t *d, int root) {
	int list = json_get(d, root, "list"), rows = json_get(d, root, "items");
	long offset = json_obj_long(d, root, "offset", 0), total = json_obj_long(d, list, "count", -1);
	int count = json_len(d, rows);
	if (rows < 0 || d->toks[rows].type != JSON_ARRAY || count > SQ_PAGE_SIZE ||
		offset < 0 || total < offset || total > INT_MAX || count > total - offset || (!count && offset < total)) return false;
	library.count = count;
	library.offset = offset;
	library.total = total;
	library.level = json_obj_long(d, list, "level", 0);
	json_obj_str(d, list, "title", library.title, sizeof(library.title));
	for (int i = 0; i < count; i++) {
		int row = json_at(d, rows, i), key = json_get(d, row, "item_key");
		int prompt = json_get(d, row, "input_prompt");
		char hint[32];
		json_obj_str(d, row, "hint", hint, sizeof(hint));
		json_obj_str(d, row, "title", library.items[i].title, sizeof(library.items[i].title));
		json_obj_str(d, row, "subtitle", library.items[i].subtitle, sizeof(library.items[i].subtitle));
		library.items[i].action = !strcmp(hint, "action");
		library.items[i].input = prompt >= 0 && d->toks[prompt].type == JSON_OBJECT;
		library.items[i].selectable = false;
		if (key < 0 || d->toks[key].type != JSON_STRING || !strcmp(hint, "header") ||
			json_obj_bool(d, prompt, "is_password", false)) continue;
		// Retain the JSON string's original escaping, never truncate an opaque key.
		int len = d->toks[key].end - d->toks[key].start;
		if (len <= 0 || len >= (int)sizeof(keys[i])) continue;
		memcpy(keys[i], d->text + d->toks[key].start, len);
		keys[i][len] = 0;
		library.items[i].selectable = true;
	}
	return true;
}

static void library_message(session_t *s, const char *name, char *body) {
	s->browse_id = 0;
	json_doc_t d;
	if (strcmp(name, "Success") || !json_parse(body, &d)) {
		library_reset(s);
		return;
	}
	int root = json_root(&d);
	pthread_mutex_lock(&library_lock);
	library.busy = false;
	if (s->loading) {
		library.failed = !library_page(&d, root);
	} else {
		char action[32];
		json_obj_str(&d, root, "action", action, sizeof(action));
		if (!strcmp(action, "list")) {
			int list = json_get(&d, root, "list");
			long offset = json_obj_long(&d, list, "display_offset", 0);
			if (offset < 0 || offset >= json_obj_long(&d, list, "count", 0)) offset = 0;
			page_args(offset <= INT_MAX ? offset : 0);
			library.busy = true;
		} else if (!strcmp(action, "replace_item") || !strcmp(action, "remove_item")) {
			page_args(library.offset);
			library.busy = true;
		} else if (!strcmp(action, "message") || !strcmp(action, "none")) {
			json_obj_str(&d, root, "message", library.message, sizeof(library.message));
			library.failed = json_obj_bool(&d, root, "is_error", false);
		} else library.failed = true;
	}
	if (library.failed) library.count = library.level = library.total = library.offset = 0;
	library.revision++;
	pthread_mutex_unlock(&library_lock);
	json_free(&d);
}

static atomic_bool queue_visible;
static sq_queue_t queue = {.count = -1};
static pthread_mutex_t queue_lock = PTHREAD_MUTEX_INITIALIZER;

void sq_queue_show(bool visible) {
	queue_visible = visible;
}

bool sq_queue_read(sq_queue_t *snapshot) {
	pthread_mutex_lock(&queue_lock);
	bool changed = snapshot->revision != queue.revision;
	if (changed) *snapshot = queue;
	pthread_mutex_unlock(&queue_lock);
	return changed;
}

static void publish_queue(json_doc_t *doc, int state) {
	pthread_mutex_lock(&queue_lock);
	queue.count = state;
	if (doc) {
		int list = json_get(doc, json_root(doc), "items");
		queue.count = list < 0 ? -2 : json_len(doc, list);
		if (queue.count > SQ_QUEUE_LIMIT) queue.count = SQ_QUEUE_LIMIT;
		for (int i = 0; i < queue.count; i++) {
			int item = json_at(doc, list, i);
			int lines = json_get(doc, item, "two_line");
			if (lines < 0) lines = json_get(doc, item, "three_line");
			if (lines < 0) lines = json_get(doc, item, "one_line");
			json_obj_str(doc, lines, "line1", queue.items[i].title, sizeof(queue.items[i].title));
			json_obj_str(doc, lines, "line2", queue.items[i].artist, sizeof(queue.items[i].artist));
		}
	}
	queue.revision++;
	pthread_mutex_unlock(&queue_lock);
}

// Re-subscribe on structural changes to obtain a consistent bounded snapshot.
// Keep queue failures separate from the transport and cover subscriptions.
static bool sync_queue(session_t *s) {
	bool wanted = queue_visible && s->track.online;
	char body[320];
	if (!wanted || s->queue_dirty) {
		if (s->queue_id) {
			snprintf(body, sizeof(body), "{\"subscription_key\":%u}", s->queue_id);
			if (!request(s, TRANSPORT "unsubscribe_queue", body)) return false;
		}
		if (!wanted && (s->queue_id || s->queue_failed)) publish_queue(NULL, -1);
		s->queue_id = 0;
		s->queue_failed = s->queue_dirty = false;
	}
	if (!wanted || s->queue_id || s->queue_failed) return true;
	s->queue_id = s->serial + 1;
	snprintf(body, sizeof(body), "{\"subscription_key\":%u,\"zone_or_output_id\":\"%s\",\"max_item_count\":%d}",
		s->queue_id, s->output, SQ_QUEUE_LIMIT);
	return request(s, TRANSPORT "subscribe_queue", body);
}

static void queue_message(session_t *s, const char *name, char *body) {
	if (!strcmp(name, "Changed")) {
		s->queue_dirty = true;
		return;
	}
	json_doc_t d;
	if (!strcmp(name, "Subscribed") && json_parse(body, &d)) {
		publish_queue(&d, 0);
		json_free(&d);
	} else {
		s->queue_id = 0;
		s->queue_failed = true;
		publish_queue(NULL, -2);
	}
}

static bool register_client(session_t *s, json_doc_t *d) {
	json_obj_str(d, json_root(d), "core_id", s->core, sizeof(s->core));
	if (!identifier(s->core)) return false;
	FILE *f = fopen(AUTH, "r");
	char auth[544] = "";
	if (f) {
		char core[128];
		if (fscanf(f, "%127s %511s", core, s->token) == 2 && !strcmp(core, s->core) && identifier(s->token))
			snprintf(auth, sizeof(auth), ",\"token\":\"%s\"", s->token);
		else s->token[0] = 0;
		fclose(f);
	}
	char body[1536];
	snprintf(body, sizeof(body),
		"{\"extension_id\":\"org.sonix.r3proii.native\",\"display_name\":\"" OUTPUT "\","
		"\"display_version\":\"0.10.2\",\"publisher\":\"Sonix Player\",\"email\":\"\","
		"\"required_services\":[\"com.roonlabs.transport:2\",\"com.roonlabs.image:1\"],"
		"\"optional_services\":[\"com.roonlabs.browse:1\"],\"provided_services\":[\"com.roonlabs.ping:1\"]%s}", auth);
	sq_publish(&s->track, "Enable in Roon > Extensions");
	return request(s, REG "register", body);
}

// The network worker owns the binding. UI requests refer to an immutable
// snapshot generation, never to an index in a newly received zone list.
static pthread_mutex_t output_lock = PTHREAD_MUTEX_INITIALIZER;
static sq_outputs_t published;
static char pending[128];

bool sq_outputs(sq_outputs_t *snapshot) {
	pthread_mutex_lock(&output_lock);
	bool changed = snapshot->revision != published.revision;
	if (changed) {
		size_t size = published.count * sizeof(sq_output_t);
		sq_output_t *copy = size ? malloc(size) : NULL;
		if (copy || !size) {
			if (size) memcpy(copy, published.items, size);
			free(snapshot->items);
			*snapshot = published;
			snapshot->items = copy;
		} else changed = false;
	}
	pthread_mutex_unlock(&output_lock);
	return changed;
}

bool sq_select_output(unsigned revision, int index) {
	pthread_mutex_lock(&output_lock);
	bool valid = sq_enabled() && revision == published.revision && index >= 0 && index < published.count;
	if (valid) strcpy(pending, published.items[index].id);
	pthread_mutex_unlock(&output_lock);
	return valid;
}

static void publish_outputs(sq_output_t *items, int count, bool missing, bool unsaved) {
	pthread_mutex_lock(&output_lock);
	if (published.count != count || published.missing != missing || published.unsaved != unsaved ||
		(count && memcmp(items, published.items, count * sizeof(*items)))) {
		free(published.items);
		published = (sq_outputs_t){published.revision + 1, count, missing, unsaved, items};
	} else free(items);
	if (!count) pending[0] = 0;
	pthread_mutex_unlock(&output_lock);
}

static bool save_binding(session_t *s) {
	char path[] = BINDING ".XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) return false;
	int n = dprintf(fd, "%s\n%s\n", s->core, s->output);
	if (close(fd) || n < 0 || rename(path, BINDING)) {
		unlink(path);
		return false;
	}
	return true;
}

static void load_binding(session_t *s) {
	FILE *file = fopen(BINDING, "r");
	if (!file) return;
	char core[128], id[128];
	if (fscanf(file, "%127s %127s", core, id) == 2 && !strcmp(core, s->core) && identifier(id))
		strcpy(s->output, id);
	fclose(file);
}

static void reset_track(session_t *s, const char *status) {
	library_reset(s);
	s->queue_dirty = true;
	s->track = (sq_track_t){0};
	s->image = 0;
	s->zone[0] = 0;
	sq_publish(&s->track, status);
}

static bool select_pending(session_t *s) {
	char id[128];
	pthread_mutex_lock(&output_lock);
	strcpy(id, pending);
	pending[0] = 0;
	pthread_mutex_unlock(&output_lock);
	if (!*id) return true;
	reset_track(s, "Connecting output");
	strcpy(s->output, id);
	s->unsaved = !save_binding(s);
	if (!request(s, TRANSPORT "get_zones", NULL)) return false;
	s->refresh = s->serial;
	return true;
}

static bool zones(session_t *s, json_doc_t *d) {
	int list = json_get(d, json_root(d), "zones"), count = 0, match = -1, candidate = -1, defaults = 0;
	int total = 0, n = json_len(d, list);
	for (int i = 0; i < n; i++) {
		int outputs = json_get(d, json_at(d, list, i), "outputs");
		if (outputs >= 0) total += json_len(d, outputs);
	}
	sq_output_t *items = total > 0 ? calloc(total, sizeof(*items)) : NULL;
	if (total > 0 && !items) return false;
	int candidate_zone = -1;
	for (int i = 0; i < n; i++) {
		int z = json_at(d, list, i), outputs = json_get(d, z, "outputs");
		for (int j = 0; j < json_len(d, outputs); j++) {
			int o = json_at(d, outputs, j), key = json_get(d, o, "output_id");
			sq_output_t item = {0};
			if (key < 0 || d->toks[key].end - d->toks[key].start >= (int)sizeof(item.id) ||
				!json_str(d, key, item.id, sizeof(item.id)) || !identifier(item.id)) continue;
			json_obj_str(d, o, "display_name", item.name, sizeof(item.name));
			if (!*item.name) strcpy(item.name, item.id);
			if (!strcmp(item.id, s->output)) {
				item.selected = true;
				match = z;
			}
			if (!strcmp(item.name, OUTPUT)) {
				candidate = count;
				candidate_zone = z;
				defaults++;
			}
			items[count++] = item;
		}
	}
	// Never fall back to a namesake when the user's preferred device disappears.
	if (!*s->output && defaults == 1) {
		match = candidate_zone;
		items[candidate].selected = true;
		strcpy(s->output, items[candidate].id);
		s->unsaved = !save_binding(s);
	}
	publish_outputs(items, count, *s->output && match < 0, s->unsaved);
	char zone[128] = "";
	if (match >= 0) json_obj_str(d, match, "zone_id", zone, sizeof(zone));
	if (!identifier(zone)) {
		reset_track(s, *s->output ? "Output offline" : "Select output");
		return true;
	}
	if (strcmp(s->zone, zone)) {
		reset_track(s, "Connecting output");
		strcpy(s->zone, zone);
	}
	char state[32];
	json_obj_str(d, match, "state", state, sizeof(state));
	int now = json_get(d, match, "now_playing");
	sq_track_t t = {.online = true, .playing = !strcmp(state, "playing"),
		.seekable = json_obj_bool(d, match, "is_seek_allowed", false),
		.position = json_obj_long(d, now, "seek_position", 0), .duration = json_obj_long(d, now, "length", 0)};
	int lines = json_get(d, now, "three_line");
	if (lines < 0) lines = json_get(d, now, "two_line");
	if (lines < 0) lines = json_get(d, now, "one_line");
	json_obj_str(d, lines, "line1", t.title, sizeof(t.title));
	json_obj_str(d, lines, "line2", t.artist, sizeof(t.artist));
	json_obj_str(d, lines, "line3", t.album, sizeof(t.album));
	json_obj_str(d, now, "image_key", t.art, sizeof(t.art));
	if (!identifier(t.art)) t.art[0] = 0;
	if (strcmp(t.art, s->track.art)) {
		s->image = 0;
		if (*t.art) {
			char body[320];
			snprintf(body, sizeof(body), "{\"image_key\":\"%s\",\"scale\":\"fill\","
				"\"width\":480,\"height\":480,\"format\":\"image/jpeg\"}", t.art);
			if (!request(s, IMAGE, body)) return false;
			s->image = s->serial;
		}
	}
	s->track = t;
	sq_publish(&t, "Roon API connected");
	return true;
}

static bool update(session_t *s, unsigned id, const char *name, json_doc_t *d) {
	int root = json_root(d);
	if (id == 1) return register_client(s, d);
	if (id == 2) {
		char token[512], core[128];
		json_obj_str(d, root, "core_id", core, sizeof(core));
		if (strcmp(name, "Registered") || strcmp(core, s->core)) return false;
		json_obj_str(d, root, "token", token, sizeof(token));
		save_token(s, token);
		load_binding(s);
		return request(s, TRANSPORT "subscribe_zones", "{\"subscription_key\":0}");
	}
	if (id == s->refresh || (id == 3 && !strcmp(name, "Subscribed"))) {
		s->refresh = 0;
		return zones(s, d);
	}
	if (id != 3 || strcmp(name, "Changed")) return false;
	// Structural updates need the complete list to detect duplicate output names.
	if (json_get(d, root, "zones_changed") >= 0 || json_get(d, root, "zones_added") >= 0 ||
		json_get(d, root, "zones_removed") >= 0) {
		if (!request(s, TRANSPORT "get_zones", NULL)) return false;
		s->refresh = s->serial;
		return true;
	}
	int positions = json_get(d, root, "zones_seek_changed");
	for (int i = 0; s->track.online && i < json_len(d, positions); i++) {
		char zone[128];
		int z = json_at(d, positions, i);
		json_obj_str(d, z, "zone_id", zone, sizeof(zone));
		if (strcmp(zone, s->zone)) continue;
		s->track.position = json_obj_long(d, z, "seek_position", s->track.position);
		sq_publish(&s->track, "Roon API connected");
	}
	return true;
}

static bool message(session_t *s, char *msg, size_t n) {
	char *body = strstr(msg, "\n\n"), verb[16], name[128];
	if (!body) return false;
	*body = 0;
	body += 2;
	size_t len = n - (body - msg);
	char *header = strstr(msg, "\nRequest-Id:");
	unsigned id;
	if (!header || sscanf(header, "\nRequest-Id: %u", &id) != 1 ||
		sscanf(msg, "MOO/1 %15s %127s", verb, name) != 2) return false;
	if (!strcmp(verb, "REQUEST")) {
		char reply[128];
		int size = snprintf(reply, sizeof(reply), "MOO/1 COMPLETE %s\nRequest-Id: %u\n\n",
			!strcmp(name, "com.roonlabs.ping:1/ping") ? "Success" : "InvalidRequest", id);
		return roon_send(s->fd, 2, reply, size);
	}
	if (!id) return false;
	if (id == s->browse_id) {
		library_message(s, name, body);
		return true;
	}
	if (id == s->queue_id) {
		queue_message(s, name, body);
		return true;
	}
	if (id == s->image) {
		s->image = 0;
		if (!strcmp(name, "Success") && len && strstr(msg, "\nContent-Type: image/jpeg")) {
			char *data = malloc(len);
			if (data) {
				memcpy(data, body, len);
				sq_publish_art(s->track.art, data, len);
			}
		}
		return true;
	}
	if (id > 3 && id != s->refresh) return true;
	if (id == 2 && strcmp(name, "Registered") && !strcmp(verb, "CONTINUE")) return true;
	json_doc_t d;
	if (!json_parse(body, &d)) return false;
	bool ok = update(s, id, name, &d);
	json_free(&d);
	return ok;
}

static bool control(session_t *s, const char *cmd) {
	char body[320];
	int seconds;
	if (sscanf(cmd, "seek %d", &seconds) == 1) {
		if (!s->track.seekable || seconds < 0 || seconds > s->track.duration) return true;
		snprintf(body, sizeof(body), "{\"zone_or_output_id\":\"%s\",\"how\":\"absolute\",\"seconds\":%d}", s->output, seconds);
		return request(s, TRANSPORT "seek", body);
	}
	if (strcmp(cmd, "playpause") && strcmp(cmd, "next") && strcmp(cmd, "previous")) return true;
	snprintf(body, sizeof(body), "{\"zone_or_output_id\":\"%s\",\"control\":\"%s\"}", s->output, cmd);
	return request(s, TRANSPORT "control", body);
}

static long now_sec(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec;
}

static void session(int fd) {
	session_t s = {.fd = fd};
	if (!request(&s, REG "info", NULL)) return;
	long last = now_sec(), ping = last;
	while (sq_enabled()) {
		char action[32];
		if (!select_pending(&s) || !sync_queue(&s) || !sync_library(&s)) break;
		if (s.track.online && sq_pop(action) && !control(&s, action)) break;
		int ready = roon_ready(fd, 100);
		if (ready < 0) break;
		if (ready) {
			char *data;
			size_t len;
			bool ok = roon_receive(fd, &data, &len) && (!data || message(&s, data, len));
			free(data);
			if (!ok) break;
			last = now_sec();
		}
		long now = now_sec();
		if (now - last > 25) break;
		if (now - ping >= 10) {
			if (!roon_send(fd, 9, "", 0)) break;
			ping = now;
		}
	}
	library_reset(&s);
}

void roon_native_run(void) {
	while (sq_enabled()) {
		sq_publish(&(sq_track_t){0}, "Finding Roon API");
		int fd = roon_connect();
		if (fd >= 0) {
			session(fd);
			publish_queue(NULL, -1);
			publish_outputs(NULL, 0, false, false);
			close(fd);
			sq_publish(&(sq_track_t){0}, "Roon API reconnecting");
		}
		for (int i = 0; i < 25 && sq_enabled(); i++) usleep(100000);
	}
}
