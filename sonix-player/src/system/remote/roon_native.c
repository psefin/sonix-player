// Local Roon extension. Audio stays on the independent SlimProto connection.
#include "roon_native.h"
#include "../core/json.h"
#include <stdio.h>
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
	unsigned serial, refresh, image, queue_id;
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
		"\"display_version\":\"0.8.0\",\"publisher\":\"Sonix Player\",\"email\":\"\","
		"\"required_services\":[\"com.roonlabs.transport:2\",\"com.roonlabs.image:1\"],"
		"\"optional_services\":[],\"provided_services\":[\"com.roonlabs.ping:1\"]%s}", auth);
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
		if (!select_pending(&s) || !sync_queue(&s)) break;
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
