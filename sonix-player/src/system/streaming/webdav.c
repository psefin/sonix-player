#include "webdav.h"
#include "src/system/core/md5.h"
#include "src/system/core/utils.h"
#include "src/system/db/sqlite3.h"
#include "src/system/device/system.h"
#include "src/system/playback/playlist.h"
#include "webdav_client.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t io = PTHREAD_MUTEX_INITIALIZER;
static dav_client_t client;
static char source[MD5_HEX_LEN];
static dav_state_t state;
static bool cancelled, fetching;
static sqlite3 *stage;

static bool available(void) { return storage_sd_ready() && storage_sd_writable(); }

void dav_configure(const dav_account_t *a) {
	pthread_mutex_lock(&lock);
	if (!state.running) {
		char key[512];
		snprintf(key, sizeof(key), "%s\n%s\n%s", a->server, a->folder, a->user);
		md5_hex(key, strlen(key), source);
		memset(&client, 0, sizeof(client));
		if (!dav_client_init(&client, a))
			client.origin[0] = 0;
		state = (dav_state_t){.revision = state.revision + 1};
	}
	pthread_mutex_unlock(&lock);
}

dav_state_t dav_state(void) {
	pthread_mutex_lock(&lock);
	dav_state_t s = state;
	pthread_mutex_unlock(&lock);
	return s;
}

bool dav_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = state.running || fetching;
	pthread_mutex_unlock(&lock);
	return busy;
}

void dav_cancel(void) {
	pthread_mutex_lock(&lock);
	cancelled = true;
	pthread_mutex_unlock(&lock);
}

static bool stopped(void) {
	pthread_mutex_lock(&lock);
	bool stop = cancelled;
	pthread_mutex_unlock(&lock);
	return stop;
}

void dav_card_release(void) {
	dav_cancel();
	pthread_mutex_lock(&io);
	sqlite3_close(stage);
	stage = NULL;
	pthread_mutex_lock(&lock);
	state.revision++;
	pthread_mutex_unlock(&lock);
	pthread_mutex_unlock(&io);
}

static bool exec(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK; }
static sqlite3_stmt *prepare(sqlite3 *db, const char *sql) {
	sqlite3_stmt *s = NULL;
	if (db)
		sqlite3_prepare_v2(db, sql, -1, &s, NULL);
	return s;
}

static bool insert(sqlite3_stmt *s, const char *name) {
	if (!s)
		return false;
	sqlite3_reset(s);
	return sqlite3_bind_text(s, 1, name, -1, SQLITE_TRANSIENT) == SQLITE_OK && sqlite3_step(s) == SQLITE_DONE;
}

typedef struct {
	sqlite3_stmt *folders, *songs;
	int count, rank;
	char cover[DAV_PATH];
} directory_t;

static bool entry(void *data, const char *path, bool dir, const char *etag) {
	directory_t *d = data;
	if (stopped())
		return false;
	const char *name = strrchr(path, '/') + 1;
	if (*name == '.')
		return true;
	if (dir) {
		sqlite3_reset(d->folders);
		sqlite3_bind_text(d->folders, 2, etag, -1, SQLITE_TRANSIENT);
		return insert(d->folders, path);
	}
	if (playlist_is_playable_file(name)) {
		d->count++;
		return insert(d->songs, name);
	}
	const char *ext = strrchr(name, '.');
	if (!ext || (strcasecmp(ext, ".jpg") && strcasecmp(ext, ".jpeg") && strcasecmp(ext, ".png")))
		return true;
	const char *names[] = {"cover", "folder", "front", "album"};
	int rank = 1;
	for (int i = 0; i < 4; i++)
		if ((size_t)(ext - name) == strlen(names[i]) && !strncasecmp(name, names[i], ext - name))
			rank = 5 - i;
	if (rank > d->rank) {
		d->rank = rank;
		strcpy(d->cover, path);
	}
	return true;
}

// Consecutive IDs let a jump to the last screen seek directly into the
// B-tree. The pending directory queue stays on the card, even for a flat root.
static bool index_dir(const char *path, const char *xml, int album) {
	directory_t d = {0};
	d.folders = prepare(stage, "INSERT OR IGNORE INTO folders(path,etag) VALUES(?,?)");
	d.songs = prepare(stage, "INSERT INTO tracks(name,album) VALUES(?,?)");
	if (d.songs)
		sqlite3_bind_int(d.songs, 2, album);
	bool ok = d.folders && d.songs && dav_parse(&client, path, xml, entry, &d);
	sqlite3_finalize(d.folders);
	sqlite3_finalize(d.songs);
	if (!ok)
		return false;
	if (!d.count)
		return true;
	sqlite3_stmt *s = prepare(stage, "INSERT INTO albums(id,path,cover,tracks) VALUES(?,?,?,?)");
	if (!s)
		return false;
	sqlite3_bind_int(s, 1, album);
	sqlite3_bind_text(s, 2, path, -1, SQLITE_STATIC);
	sqlite3_bind_text(s, 3, d.cover, -1, SQLITE_STATIC);
	sqlite3_bind_int(s, 4, d.count);
	ok = sqlite3_step(s) == SQLITE_DONE;
	sqlite3_finalize(s);
	if (ok) {
		pthread_mutex_lock(&lock);
		state.albums++;
		pthread_mutex_unlock(&lock);
	}
	return ok;
}

static bool db_path(char *out, size_t size) {
	if (!storage_sd_ready())
		return false;
	pthread_mutex_lock(&lock);
	int n = snprintf(out, size, "%s/.local/webdav-%s.db", storage_sd_root(), source);
	pthread_mutex_unlock(&lock);
	return n > 0 && (size_t)n < size;
}

bool dav_session(dav_client_t *c, char id[33], char db[640]) {
	if (!db_path(db, 640))
		return false;
	pthread_mutex_lock(&lock);
	*c = client;
	strcpy(id, source);
	pthread_mutex_unlock(&lock);
	return id[0] != 0;
}

static bool previous;
static bool begin_scan(const char *temp, const char *db) {
	if (!available() || stopped())
		return false;
	char dir[640];
	if (snprintf(dir, sizeof(dir), "%s/.local", storage_sd_root()) >= (int)sizeof(dir))
		return false;
	mkdir(dir, 0755);
	unlink(temp);
	if (sqlite3_open(temp, &stage) != SQLITE_OK)
		return false;
	previous = false;
	if (access(db, R_OK) == 0) {
		sqlite3_stmt *att = prepare(stage, "ATTACH DATABASE ? AS old");
		if (insert(att, db)) {
			sqlite3_stmt *check = prepare(stage, "SELECT etag,added FROM old.folders,old.albums LIMIT 0");
			previous = check != NULL;
			sqlite3_finalize(check);
		}
		sqlite3_finalize(att);
	}
	if (!exec(stage, "PRAGMA journal_mode=OFF;PRAGMA synchronous=OFF;PRAGMA cache_size=-256;"
					 "BEGIN;CREATE TABLE folders(path TEXT UNIQUE,etag TEXT);"
					 "CREATE TABLE albums(id INTEGER PRIMARY KEY,path TEXT UNIQUE,cover TEXT,tracks INTEGER,added INT DEFAULT (strftime('%s','now')));"
					 "CREATE TABLE tracks(album INTEGER,name TEXT);"
					 "CREATE INDEX by_album ON tracks(album,name COLLATE NOCASE);"))
		return false;
	sqlite3_stmt *s = prepare(stage, "INSERT INTO folders VALUES(?,'')");
	bool ok = insert(s, client.root);
	sqlite3_finalize(s);
	return ok;
}

// A matching collection validator allows its direct entries to be copied.
// Descendants are still visited. A server without validators gets a full scan.
static bool reuse_dir(const char *path, int id) {
	if (!previous || !strcmp(path, client.root))
		return false;
	sqlite3_stmt *s = prepare(stage, "SELECT 1 FROM folders f JOIN old.folders o ON o.path=f.path WHERE f.path=? AND f.etag<>'' AND f.etag=o.etag AND NOT EXISTS(SELECT 1 FROM old.folders WHERE path>=?||'/' AND path<?||'0')");
	if (!s)
		return false;
	for (int i = 1; i <= 3; i++)
		sqlite3_bind_text(s, i, path, -1, SQLITE_STATIC);
	bool reuse = sqlite3_step(s) == SQLITE_ROW;
	sqlite3_finalize(s);
	if (!reuse)
		return false;
	s = prepare(stage, "INSERT INTO albums SELECT ?,path,cover,tracks,added FROM old.albums WHERE path=?");
	if (!s)
		return false;
	sqlite3_bind_int(s, 1, id);
	sqlite3_bind_text(s, 2, path, -1, SQLITE_STATIC);
	bool ok = sqlite3_step(s) == SQLITE_DONE;
	sqlite3_finalize(s);
	if (!ok)
		return false;
	if (!sqlite3_changes(stage))
		return true;
	s = prepare(stage, "INSERT INTO tracks SELECT ?,name FROM old.tracks WHERE album=(SELECT id FROM old.albums WHERE path=?)");
	if (!s)
		return false;
	sqlite3_bind_int(s, 1, id);
	sqlite3_bind_text(s, 2, path, -1, SQLITE_STATIC);
	ok = sqlite3_step(s) == SQLITE_DONE;
	sqlite3_finalize(s);
	if (ok) {
		pthread_mutex_lock(&lock);
		state.albums++;
		pthread_mutex_unlock(&lock);
	}
	return ok;
}

static bool next_folder(int last, char *path) {
	sqlite3_stmt *s = prepare(stage, "SELECT path FROM folders WHERE rowid>? ORDER BY rowid LIMIT 1");
	if (!s)
		return false;
	sqlite3_bind_int(s, 1, last);
	int rc = sqlite3_step(s);
	if (rc == SQLITE_ROW)
		snprintf(path, DAV_PATH, "%s", sqlite3_column_text(s, 0));
	else
		path[0] = 0;
	sqlite3_finalize(s);
	return rc == SQLITE_ROW || rc == SQLITE_DONE;
}

static dav_dirs_t dirs;
static dav_client_t browsing;
static bool collect_dir(void *ctx, const char *path, bool dir, const char *etag) {
	if (stopped())
		return false;
	if (!dir)
		return true;
	const char *name = strrchr(path, '/') + 1;
	if (name[0] == '.')
		return true;
	int i = dirs.count++ - dirs.start;
	if (i >= 0 && i < DAV_DIR_PAGE) {
		if (strlen(name) >= sizeof(dirs.names[i]))
			return false;
		strcpy(dirs.names[i], name);
	}
	return true;
}
static void *browse_worker(void *arg) {
	thread_be_background("dav folders");
	char *body = NULL;
	size_t n = 0;
	int status = 0;
	bool ok = dav_request(&browsing, browsing.root, true, &body, &n, &status) && dav_parse(&browsing, browsing.root, body, collect_dir, NULL);
	free(body);
	pthread_mutex_lock(&lock);
	state.running = false;
	state.status = status;
	state.message = ok && !cancelled ? "connected" : "dav_failed";
	pthread_mutex_unlock(&lock);
	return NULL;
}
bool dav_browse(const dav_account_t *a, const char *folder, int first) {
	if (strlen(folder) >= sizeof(dirs.path))
		return false;
	dav_account_t copy = *a;
	strcpy(copy.folder, folder);
	pthread_mutex_lock(&lock);
	bool ok = false;
	if (!state.running && dav_client_init(&browsing, &copy)) {
		dirs = (dav_dirs_t){.start = first};
		strcpy(dirs.path, folder);
		cancelled = false;
		pthread_t t;
		if (!pthread_create(&t, NULL, browse_worker, NULL)) {
			state = (dav_state_t){.running = true, .revision = state.revision};
			pthread_detach(t);
			ok = true;
		}
	}
	pthread_mutex_unlock(&lock);
	return ok;
}
bool dav_browse_result(dav_dirs_t *out) {
	pthread_mutex_lock(&lock);
	bool ok = !state.running && state.message && !strcmp(state.message, "connected");
	if (ok)
		*out = dirs;
	pthread_mutex_unlock(&lock);
	return ok;
}

static bool ignore_entry(void *ctx, const char *path, bool dir, const char *etag) { return !stopped(); }

static void *scan(void *arg) {
	thread_be_background("webdav");
	bool test = arg != NULL, complete = false;
	char db[640], temp[660] = "", path[DAV_PATH];
	strcpy(path, client.root);
	const char *message = "card_write_failed";
	int status = 0;
	if (!test) {
		pthread_mutex_lock(&io);
		bool ok = db_path(db, sizeof(db));
		if (ok) {
			snprintf(temp, sizeof(temp), "%s.part", db);
			ok = begin_scan(temp, db);
		}
		pthread_mutex_unlock(&io);
		if (!ok)
			goto finish;
	}
	for (int i = 1; !stopped(); i++) {
		char *body = NULL;
		size_t len = 0;
		status = 0;
		bool ok = false;
		if (!test) {
			pthread_mutex_lock(&io);
			ok = stage && available() && !stopped() && reuse_dir(path, dav_state().albums + 1);
			pthread_mutex_unlock(&io);
		}
		for (int attempt = 0; !ok && attempt < 3 && !stopped(); attempt++) {
			status = 0;
			ok = dav_request(&client, path, true, &body, &len, &status);
			if (ok || test || attempt == 2 || (status >= 300 && status < 500 && status != 429))
				break;
			free(body);
			body = NULL;
			for (int wait = 0; wait < (10 << attempt) && !stopped(); wait++)
				usleep(100000);
		}
		if (!ok) {
			free(body);
			message = status == 401 || status == 403 ? "dav_credentials" : "dav_failed";
			break;
		}
		if (test) {
			message = dav_parse(&client, path, body, ignore_entry, NULL) ? "connected" : "dav_failed";
			free(body);
			break;
		}
		pthread_mutex_lock(&io);
		if (!stopped() && stage && available()) {
			ok = !body || index_dir(path, body, dav_state().albums + 1);
			if (!ok)
				message = sqlite3_errcode(stage) == SQLITE_OK ? "dav_failed" : "card_write_failed";
			if (ok)
				ok = next_folder(i, path);
			if (ok) {
				pthread_mutex_lock(&lock);
				state.folders = i;
				pthread_mutex_unlock(&lock);
			}
		} else
			ok = false;
		free(body);
		pthread_mutex_unlock(&io);
		if (!ok)
			break;
		if (!path[0]) {
			complete = true;
			break;
		}
	}
finish:
	pthread_mutex_lock(&io);
	if (stage) {
		bool done = complete && !stopped() && available();
		if (done && previous)
			done = exec(stage, "UPDATE albums SET added=coalesce((SELECT added FROM old.albums a WHERE a.path=albums.path),added)");
		done = done && !stopped() && available() && exec(stage, "COMMIT;");
		if (previous)
			exec(stage, "DETACH DATABASE old");
		if (sqlite3_close(stage) != SQLITE_OK)
			done = false;
		stage = NULL;
		if (done && available() && !stopped() && rename(temp, db) == 0) {
			message = "done";
			pthread_mutex_lock(&lock);
			state.revision++;
			pthread_mutex_unlock(&lock);
		} else if (available())
			unlink(temp);
	}
	pthread_mutex_unlock(&io);
	pthread_mutex_lock(&lock);
	state.running = false;
	state.message = cancelled ? "libraryscan_check_stopped" : message;
	state.status = status;
	pthread_mutex_unlock(&lock);
	return NULL;
}

bool dav_start(bool test) {
	pthread_mutex_lock(&lock);
	if (state.running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	state = (dav_state_t){.revision = state.revision};
	cancelled = false;
	pthread_t thread;
	if (!client.origin[0])
		state.message = "dav_credentials";
	else if (!test && !available())
		state.message = "card_write_failed";
	else if (pthread_create(&thread, NULL, scan, test ? &state : NULL))
		state.message = "dav_failed";
	else {
		state.running = true;
		pthread_detach(thread);
	}
	bool ok = state.running;
	pthread_mutex_unlock(&lock);
	return ok;
}

// Readers hold no descriptors between pages. A rescan replaces the index
// atomically and a failed scan leaves the last complete one untouched.
static sqlite3 *reader(void) {
	char path[640];
	sqlite3 *db = NULL;
	if (db_path(path, sizeof(path)) && sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK)
		return db;
	sqlite3_close(db);
	return NULL;
}

int dav_count(void) {
	sqlite3 *db = reader();
	sqlite3_stmt *s = prepare(db, "SELECT max(id) FROM albums");
	int n = s && sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int(s, 0) : 0;
	sqlite3_finalize(s);
	sqlite3_close(db);
	return n;
}

int dav_albums(int first, int limit, dav_album_t *out) {
	sqlite3 *db = reader();
	char account[MD5_HEX_LEN];
	pthread_mutex_lock(&lock);
	strcpy(account, source);
	pthread_mutex_unlock(&lock);
	sqlite3_stmt *s = prepare(db, "SELECT a.path,a.tracks,a.cover,coalesce(f.etag,'') FROM albums a LEFT JOIN folders f ON f.path=a.path WHERE a.id>=? ORDER BY a.id LIMIT ?");
	// The first index format has no folder validators.
	if (!s)
		s = prepare(db, "SELECT path,tracks,cover,'' FROM albums WHERE id>=? ORDER BY id LIMIT ?");
	int n = 0;
	if (s) {
		sqlite3_bind_int(s, 1, first + 1);
		sqlite3_bind_int(s, 2, limit);
		while (n < limit && sqlite3_step(s) == SQLITE_ROW) {
			char path[DAV_PATH];
			snprintf(path, sizeof(path), "%s", sqlite3_column_text(s, 0));
			char *base = strrchr(path, '/');
			if (!base)
				break;
			dav_album_t *a = &out[n++];
			char material[2 * DAV_PATH + 320];
			snprintf(material, sizeof(material), "%s\n%s\n%s\n%s", account, path, sqlite3_column_text(s, 2), sqlite3_column_text(s, 3));
			md5_hex(material, strlen(material), a->art_key);
			*base++ = 0;
			snprintf(a->title, sizeof(a->title), "%s", *base ? base : "/");
			char *parent = strrchr(path, '/');
			snprintf(a->parent, sizeof(a->parent), "%s", parent ? parent + 1 : "");
			a->tracks = sqlite3_column_int(s, 1);
			a->cover = sqlite3_column_bytes(s, 2) > 0;
		}
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return n;
}

int dav_tracks(int album, int first, int limit, char names[][256]) {
	sqlite3 *db = reader();
	sqlite3_stmt *s = prepare(db, "SELECT name FROM tracks WHERE album=? ORDER BY name COLLATE NOCASE LIMIT ? OFFSET ?");
	int n = 0;
	if (s) {
		sqlite3_bind_int(s, 1, album + 1);
		sqlite3_bind_int(s, 2, limit);
		sqlite3_bind_int(s, 3, first);
		while (n < limit && sqlite3_step(s) == SQLITE_ROW)
			snprintf(names[n++], 256, "%s", sqlite3_column_text(s, 0));
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return n;
}

// A direct-mapped cache has a fixed upper bound and needs no directory scan.
// The full key inside each slot distinguishes collisions and account changes.
bool dav_cover(int album, char **data, size_t *size, bool cached_only) {
	*data = NULL;
	*size = 0;
	pthread_mutex_lock(&lock);
	dav_client_t c = client;
	unsigned rev = state.revision;
	char account[MD5_HEX_LEN];
	strcpy(account, source);
	fetching = true;
	pthread_mutex_unlock(&lock);
	bool ok = false;
	char path[DAV_PATH] = "";
	sqlite3 *db = reader();
	sqlite3_stmt *s = prepare(db, "SELECT cover FROM albums WHERE id=?");
	if (s) {
		sqlite3_bind_int(s, 1, album + 1);
		if (sqlite3_step(s) == SQLITE_ROW)
			snprintf(path, sizeof(path), "%s", sqlite3_column_text(s, 0));
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	if (path[0] != '/' || !c.origin[0] || rev != dav_state().revision)
		goto end;
	char hash[MD5_HEX_LEN], key[DAV_PATH + 48], file[640];
	snprintf(key, sizeof(key), "%s%s", account, path);
	md5_hex(key, strlen(key), hash);
	pthread_mutex_lock(&io);
	if (!storage_sd_ready() || snprintf(file, sizeof(file), "%s/.local/dav-%.2s.img", storage_sd_root(), hash) >= (int)sizeof(file)) {
		pthread_mutex_unlock(&io);
		goto end;
	}
	FILE *f = fopen(file, "rb");
	if (f) {
		char id[MD5_HEX_LEN];
		unsigned n;
		if (fread(id, 1, sizeof(id), f) == sizeof(id) && !memcmp(id, hash, sizeof(id)) && fread(&n, sizeof(n), 1, f) == 1 && n && n <= 512 * 1024) {
			*data = malloc(n);
			if (*data && fread(*data, 1, n, f) == n) {
				ok = true;
				*size = n;
			} else {
				free(*data);
				*data = NULL;
			}
		}
		fclose(f);
	}
	pthread_mutex_unlock(&io);
	if (ok || cached_only || rev != dav_state().revision)
		goto end;
	int status = 0;
	ok = dav_request(&c, path, false, data, size, &status);
	pthread_mutex_lock(&io);
	if (ok && *size <= 512 * 1024 && rev == dav_state().revision && available()) {
		f = fopen(file, "wb");
		if (f) {
			unsigned n = *size;
			if (fwrite(hash, 1, sizeof(hash), f) == sizeof(hash) && fwrite(&n, sizeof(n), 1, f) == 1)
				fwrite(*data, 1, n, f);
			fclose(f);
		}
	}
	pthread_mutex_unlock(&io);
end:
	pthread_mutex_lock(&lock);
	fetching = false;
	pthread_mutex_unlock(&lock);
	return ok;
}
