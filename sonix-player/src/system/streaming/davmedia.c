#include "davmedia.h"
#include "src/system/core/md5.h"
#include "src/system/core/utils.h"
#include "src/system/db/sqlite3.h"
#include "src/system/decode/growfile.h"
#include "src/system/device/system.h"
#include "src/system/library/albumart.h"
#include "src/system/library/metadata.h"
#include "webdav_client.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t disk = PTHREAD_MUTEX_INITIALIZER;
static unsigned generation;
static dav_transfer_t progress;
static char current[512], pending[512], playing[512], ready_path[512];
static bool worker, probing;
static http_stream_t *downloading;
static dav_queue_t offline;
static int cursor;
static long long quota;
static dav_ready_fn notify;

static bool writable(void) { return storage_sd_ready() && storage_sd_writable(); }
static sqlite3_stmt *query(sqlite3 *db, const char *sql) {
	sqlite3_stmt *s = NULL;
	if (db)
		sqlite3_prepare_v2(db, sql, -1, &s, NULL);
	return s;
}
static const char *col(sqlite3_stmt *s, int i) {
	const unsigned char *v = sqlite3_column_text(s, i);
	return v ? (const char *)v : "";
}
static bool execute(sqlite3 *db, const char *sql) { return sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK; }

// Keep playback state apart from the replaceable scan. Album IDs are only
// valid in one snapshot. The folder and filename survive a change of order.
static sqlite3 *catalog(bool index) {
	char path[640], id[33], file[660];
	dav_client_t c;
	if (!writable() || !dav_session(&c, id, path))
		return NULL;
	snprintf(file, sizeof(file), "%s.media", path);
	sqlite3 *db = NULL;
	if (sqlite3_open(file, &db) != SQLITE_OK)
		goto bad;
	sqlite3_busy_timeout(db, 500);
	if (!execute(db, "PRAGMA cache_size=-160;"
					 "CREATE TABLE IF NOT EXISTS files(local TEXT PRIMARY KEY,dir TEXT,name TEXT,bytes INTEGER DEFAULT 0,pin INTEGER DEFAULT 0,used INTEGER DEFAULT 0,title TEXT,artist TEXT,record TEXT,year INT,disc INT,num INT, UNIQUE(dir,name));"
					 "CREATE TABLE IF NOT EXISTS stars(path TEXT PRIMARY KEY);"))
		goto bad;
	if (index) {
		if (access(path, R_OK))
			goto bad;
		sqlite3_stmt *s = query(db, "ATTACH DATABASE ? AS idx");
		if (!s)
			goto bad;
		sqlite3_bind_text(s, 1, path, -1, SQLITE_STATIC);
		bool ok = sqlite3_step(s) == SQLITE_DONE;
		sqlite3_finalize(s);
		if (!ok)
			goto bad;
	}
	return db;
bad:
	sqlite3_close(db);
	return NULL;
}

static bool base_dir(char path[512]) {
	char db[640], id[33];
	dav_client_t c;
	return dav_session(&c, id, db) && snprintf(path, 512, "%s/.local/dav-%s", storage_sd_root(), id) < 440;
}
static bool local_name(const char *dir, const char *name, char out[512]) {
	char base[512], hash[33], file[256];
	if (!base_dir(base) || !dir[0] || dir[0] != '/' || !name[0] || name[0] == '.' || strpbrk(name, "/\\") || strlen(name) >= sizeof(file))
		return false;
	md5_hex(dir, strlen(dir), hash);
	strcpy(file, name);
	for (char *p = file; *p; p++)
		if (strchr(":*?\"<>|", *p))
			*p = '_';
	char suffix[33];
	md5_hex(name, strlen(name), suffix);
	return snprintf(out, 512, "%s/%s/%.12s-%s", base, hash, suffix, file) < 512;
}
bool dav_owned(const char *path) { return path && strstr(path, "/.local/dav-") != NULL; }
static bool safe_path(const char *path) {
	char prefix[512];
	if (!base_dir(prefix))
		return false;
	size_t n = strlen(prefix);
	if (strncmp(prefix, path, n) || path[n] != '/')
		return false;
	const char *dir = path + n + 1;
	return strspn(dir, "0123456789abcdef") == 32 && dir[32] == '/' && strspn(dir + 33, "0123456789abcdef") == 12 && dir[45] == '-' && !strpbrk(dir + 46, "/\\");
}
static bool ensure(const char *path) {
	char base[512], dir[512];
	if (!writable() || !safe_path(path) || !base_dir(base))
		return false;
	snprintf(dir, sizeof(dir), "%s", path);
	*strrchr(dir, '/') = 0;
	mkdir(base, 0755);
	mkdir(dir, 0755);
	struct stat st;
	return !lstat(base, &st) && S_ISDIR(st.st_mode) && !lstat(dir, &st) && S_ISDIR(st.st_mode);
}

#define TRACKS " FROM idx.tracks t JOIN idx.albums a ON a.id=t.album LEFT JOIN files f ON f.dir=a.path AND f.name=t.name WHERE t.album=? ORDER BY coalesce(f.disc,1),coalesce(nullif(f.num,0),cast(t.name as int)),t.name COLLATE NOCASE"
void dav_queue_free(dav_queue_t *q) {
	for (int i = 0; i < q->count; i++)
		free(q->paths[i]);
	free(q->paths);
	*q = (dav_queue_t){0};
}
bool dav_queue(int album, dav_queue_t *q) {
	*q = (dav_queue_t){0};
	sqlite3 *db = catalog(true);
	if (!db)
		return false;
	sqlite3_stmt *s = query(db, "SELECT a.path,t.name" TRACKS);
	sqlite3_stmt *add = query(db, "INSERT OR IGNORE INTO files(local,dir,name) VALUES(?,?,?)");
	bool ok = s && add && execute(db, "BEGIN");
	if (ok)
		sqlite3_bind_int(s, 1, album + 1);
	while (ok) {
		int rc = sqlite3_step(s);
		if (rc == SQLITE_DONE)
			break;
		char local[512];
		if (rc != SQLITE_ROW || !local_name(col(s, 0), col(s, 1), local)) {
			ok = false;
			break;
		}
		sqlite3_reset(add);
		sqlite3_bind_text(add, 1, local, -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(add, 2, col(s, 0), -1, SQLITE_TRANSIENT);
		sqlite3_bind_text(add, 3, col(s, 1), -1, SQLITE_TRANSIENT);
		if (sqlite3_step(add) != SQLITE_DONE) {
			ok = false;
			break;
		}
		if (q->count % 32 == 0) {
			char **p = realloc(q->paths, (q->count + 32) * sizeof(*p));
			if (!p) {
				ok = false;
				break;
			}
			q->paths = p;
		}
		if (!(q->paths[q->count] = strdup(local))) {
			ok = false;
			break;
		}
		q->count++;
	}
	sqlite3_finalize(s);
	sqlite3_finalize(add);
	ok = ok && q->count > 0 && writable() && execute(db, "COMMIT");
	sqlite3_close(db);
	if (!ok)
		dav_queue_free(q);
	return ok;
}

int dav_titles(int album, int first, int limit, char names[][256]) {
	sqlite3 *db = catalog(true);
	sqlite3_stmt *s = query(db, "SELECT coalesce(nullif(f.title,''),t.name),f.pin" TRACKS " LIMIT ? OFFSET ?");
	int n = 0;
	if (s) {
		sqlite3_bind_int(s, 1, album + 1);
		sqlite3_bind_int(s, 2, limit);
		sqlite3_bind_int(s, 3, first);
		while (n < limit && sqlite3_step(s) == SQLITE_ROW)
			snprintf(names[n++], 256, "%s%s", sqlite3_column_int(s, 1) ? "↓ " : "", col(s, 0));
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return n;
}

bool dav_details(int album, dav_album_t *out) {
	memset(out, 0, sizeof(*out));
	if (!dav_albums(album, 1, out))
		return false;
	sqlite3 *db = catalog(true);
	sqlite3_stmt *s = query(db, "SELECT max(record),max(artist),max(year),sum(pin),EXISTS(SELECT 1 FROM stars WHERE path=a.path) FROM idx.albums a LEFT JOIN files f ON f.dir=a.path WHERE a.id=? GROUP BY a.id");
	if (s) {
		sqlite3_bind_int(s, 1, album + 1);
		if (sqlite3_step(s) == SQLITE_ROW) {
			if (*col(s, 0))
				snprintf(out->title, 256, "%s", col(s, 0));
			if (*col(s, 1))
				snprintf(out->parent, 256, "%s", col(s, 1));
			out->year = sqlite3_column_int(s, 2);
			out->pinned = sqlite3_column_int(s, 3) >= out->tracks;
			out->starred = sqlite3_column_int(s, 4);
		}
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return true;
}

static bool change(int album, const char *sql) {
	sqlite3 *db = catalog(true);
	sqlite3_stmt *s = query(db, sql);
	bool ok = s && sqlite3_bind_int(s, 1, album + 1) == SQLITE_OK && sqlite3_step(s) == SQLITE_DONE;
	sqlite3_finalize(s);
	sqlite3_close(db);
	return ok;
}
bool dav_star(int album, bool star) { return change(album, star ? "INSERT OR IGNORE INTO stars SELECT path FROM idx.albums WHERE id=?" : "DELETE FROM stars WHERE path=(SELECT path FROM idx.albums WHERE id=?)"); }
bool dav_unpin(int album) { return change(album, "UPDATE files SET pin=0 WHERE dir=(SELECT path FROM idx.albums WHERE id=?)"); }

static void basename_sql(sqlite3_context *ctx, int argc, sqlite3_value **args) {
	const char *s = (const char *)sqlite3_value_text(args[0]);
	const char *slash = s ? strrchr(s, '/') : NULL;
	sqlite3_result_text(ctx, slash ? slash + 1 : s, -1, SQLITE_TRANSIENT);
}
bool dav_view(const char *search, int filter, int order, dav_view_t *v) {
	*v = (dav_view_t){0};
	sqlite3 *db = catalog(true);
	if (!db)
		return false;
	sqlite3_create_function(db, "basename", 1, SQLITE_UTF8, NULL, basename_sql, NULL, NULL);
	sqlite3_stmt *dated = query(db, "SELECT added FROM idx.albums LIMIT 0");
	bool has_date = dated != NULL;
	sqlite3_finalize(dated);
	const char *sort[] = {"a.id", "coalesce(max(nullif(f.record,'')),basename(a.path)) COLLATE NOCASE", "coalesce(max(nullif(f.artist,'')),a.path) COLLATE NOCASE", "max(f.year) DESC", has_date ? "a.added DESC" : "a.id DESC"};
	char sql[1024];
	snprintf(sql, sizeof(sql),
			 "SELECT a.id FROM idx.albums a LEFT JOIN files f ON f.dir=a.path WHERE "
			 "(?1='' OR instr(lower(a.path),lower(?1)) OR EXISTS(SELECT 1 FROM idx.tracks t WHERE t.album=a.id AND instr(lower(t.name),lower(?1))) OR EXISTS(SELECT 1 FROM files m WHERE m.dir=a.path AND instr(lower(m.title||' '||m.artist||' '||m.record),lower(?1)))) "
			 "AND (?2!=1 OR EXISTS(SELECT 1 FROM stars WHERE path=a.path)) GROUP BY a.id HAVING ?2!=2 OR sum(f.pin)>=a.tracks ORDER BY %s,a.id",
			 sort[order >= 0 && order < 5 ? order : 0]);
	sqlite3_stmt *s = query(db, sql);
	bool ok = s != NULL;
	if (s) {
		sqlite3_bind_text(s, 1, search, -1, SQLITE_STATIC);
		sqlite3_bind_int(s, 2, filter);
		for (;;) {
			int rc = sqlite3_step(s);
			if (rc == SQLITE_DONE)
				break;
			if (rc != SQLITE_ROW) {
				ok = false;
				break;
			}
			if (v->count % 512 == 0) {
				int *ids = realloc(v->ids, (v->count + 512) * sizeof(int));
				if (!ids) {
					ok = false;
					break;
				}
				v->ids = ids;
			}
			v->ids[v->count++] = sqlite3_column_int(s, 0) - 1;
		}
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return ok;
}

static bool lookup(const char *path, char remote[DAV_PATH], long *bytes, int *album) {
	sqlite3 *db = catalog(album != NULL);
	sqlite3_stmt *s = query(db, album ? "SELECT dir,name,bytes,(SELECT id FROM idx.albums WHERE path=dir) FROM files WHERE local=?" : "SELECT dir,name,bytes FROM files WHERE local=?");
	bool ok = false;
	if (s) {
		sqlite3_bind_text(s, 1, path, -1, SQLITE_STATIC);
		if (sqlite3_step(s) == SQLITE_ROW) {
			char local[512];
			ok = local_name(col(s, 0), col(s, 1), local) && !strcmp(local, path) && snprintf(remote, DAV_PATH, "%s/%s", !strcmp(col(s, 0), "/") ? "" : col(s, 0), col(s, 1)) < DAV_PATH;
			*bytes = sqlite3_column_int64(s, 2);
			if (album)
				*album = sqlite3_column_int(s, 3) - 1;
		}
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return ok;
}

static bool mark(const char *path, long bytes, bool pin, const song_metadata_t *m) {
	sqlite3 *db = catalog(false);
	sqlite3_stmt *s = query(db, m ? "UPDATE files SET used=?1,bytes=?2,pin=max(pin,?3),title=?5,artist=?6,record=?7,year=?8,disc=?9,num=?10 WHERE local=?4" : "UPDATE files SET used=?1,bytes=?2,pin=max(pin,?3) WHERE local=?4");
	bool ok = false;
	if (s) {
		sqlite3_bind_int64(s, 1, time(NULL));
		sqlite3_bind_int64(s, 2, bytes);
		sqlite3_bind_int(s, 3, pin);
		sqlite3_bind_text(s, 4, path, -1, SQLITE_STATIC);
		if (m) {
			sqlite3_bind_text(s, 5, m->title, -1, SQLITE_STATIC);
			sqlite3_bind_text(s, 6, *m->album_artist ? m->album_artist : m->artist, -1, SQLITE_STATIC);
			sqlite3_bind_text(s, 7, m->album, -1, SQLITE_STATIC);
			sqlite3_bind_int(s, 8, m->year);
			sqlite3_bind_int(s, 9, m->disc_number ? m->disc_number : 1);
			sqlite3_bind_int(s, 10, m->track_number);
		}
		ok = sqlite3_step(s) == SQLITE_DONE;
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return ok;
}

static bool trim(long long target) {
	sqlite3 *db = catalog(false);
	if (!db)
		return false;
	sqlite3_stmt *s = query(db, "SELECT sum(bytes) FROM files WHERE pin=0");
	long long total = s && sqlite3_step(s) == SQLITE_ROW ? sqlite3_column_int64(s, 0) : 0;
	sqlite3_finalize(s);
	s = query(db, "SELECT local,bytes FROM files WHERE bytes>0 AND pin=0 ORDER BY used");
	bool ok = s != NULL;
	while (s && total > target && writable() && sqlite3_step(s) == SQLITE_ROW) {
		const char *path = col(s, 0);
		pthread_mutex_lock(&guard);
		bool keep = !strcmp(current, path) || !strcmp(playing, path) || !strcmp(pending, path);
		pthread_mutex_unlock(&guard);
		if (keep || !safe_path(path) || growfile_is_growing(path))
			continue;
		if (!unlink(path) || access(path, F_OK)) {
			sqlite3_stmt *del = query(db, "UPDATE files SET bytes=0 WHERE local=?");
			if (del) {
				sqlite3_bind_text(del, 1, path, -1, SQLITE_TRANSIENT);
				ok = sqlite3_step(del) == SQLITE_DONE;
				sqlite3_finalize(del);
			}
			total -= sqlite3_column_int64(s, 1);
		}
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	return ok;
}
bool dav_clear_cache(void) { return !dav_media_busy() && trim(0); }

static void stop_locked(void) {
	generation++;
	if (downloading)
		http_stream_wake(downloading);
}
static bool valid(unsigned token) {
	pthread_mutex_lock(&guard);
	bool ok = generation == token;
	pthread_mutex_unlock(&guard);
	return ok && writable();
}

static void publish(const char *path) {
	pthread_mutex_lock(&guard);
	snprintf(ready_path, sizeof(ready_path), "%s", path);
	pthread_mutex_unlock(&guard);
	if (notify)
		notify(path, true);
}

// FLAC STREAMINFO contains the number of samples and sample rate. Estimate
// compressed bytes per second from these and the HTTP file size.
static long consumption(const unsigned char *p, long total) {
	if (memcmp(p, "fLaC", 4) || (p[4] & 127) != 0)
		return 0;
	unsigned rate = (p[18] << 12) | (p[19] << 4) | (p[20] >> 4);
	long long samples = p[21] & 15;
	for (int i = 22; i < 26; i++)
		samples = samples * 256 + p[i];
	if (!rate || !samples)
		return 0;
	return (long long)total * rate / samples;
}

// Skip tags and embedded artwork before counting buffered audio. Keep
// only the prefix and one block header even for multi-megabyte pictures.
typedef struct {
	unsigned char head[32], header[4];
	long block, audio;
	bool mp3;
} startup_t;

static bool buffered(startup_t *s, const unsigned char *buf, int n, long done, long total) {
	long start = done - n;
	if (start < 32)
		memcpy(s->head + start, buf, n < 32 - start ? n : 32 - start);
	if (s->mp3) {
		if (done < 10)
			return false;
		if (s->audio < 0) {
			s->audio = 0;
			if (!memcmp(s->head, "ID3", 3)) {
				s->audio = 10;
				for (int i = 6; i < 10; i++)
					s->audio += (long)(s->head[i] & 127) << (7 * (9 - i));
			}
		}
		return done - s->audio >= 48 * 1024;
	}
	if (done < 4)
		return false;
	if (memcmp(s->head, "fLaC", 4))
		s->audio = 0;
	while (s->audio < 0 && s->block < done) {
		// A header may span several HTTP reads.
		long from = start > s->block ? start : s->block;
		long have = done - s->block < 4 ? done - s->block : 4;
		memcpy(s->header + (from - s->block), buf + (from - start), s->block + have - from);
		if (have < 4)
			return false;
		long len = (s->header[1] << 16) | (s->header[2] << 8) | s->header[3];
		if (len > total - s->block - 4) {
			s->block = total;
			return false;
		}
		s->block += 4 + len;
		if (s->header[0] & 128)
			s->audio = s->block;
	}
	if (s->audio < 0 || done < 32)
		return false;
	long rate = consumption(s->head, total);
	long lead = rate < 96 * 1024 ? 96 * 1024 : rate > 256 * 1024 ? 256 * 1024 : rate;
	return done - s->audio >= lead;
}

static void save_art(const char *path, int album, unsigned token, bool cached_only) {
	char file[544];
	snprintf(file, sizeof(file), "%s", path);
	strcpy(strrchr(file, '/') + 1, "cover.jpg");
	if (!access(file, F_OK) || album < 0 || !valid(token))
		return;
	dav_album_t a;
	if (!dav_albums(album, 1, &a) || !a.cover)
		return;
	char *data = NULL;
	size_t size;
	if (dav_cover(album, &data, &size, cached_only)) {
		pthread_mutex_lock(&disk);
		if (valid(token)) {
			FILE *f = fopen(file, "wb");
			if (f) {
				bool ok = fwrite(data, 1, size, f) == size;
				if (fclose(f) || !ok)
					unlink(file);
			}
		}
		pthread_mutex_unlock(&disk);
	}
	free(data);
}

bool dav_playable(const char *path) {
	if (!path || !safe_path(path))
		return false;
	pthread_mutex_lock(&guard);
	bool ready = !strcmp(ready_path, path) && !strcmp(current, path);
	pthread_mutex_unlock(&guard);
	if (ready)
		return true;
	struct stat st;
	long bytes = 0;
	char remote[DAV_PATH];
	return !stat(path, &st) && st.st_size > 0 && lookup(path, remote, &bytes, NULL) && bytes == st.st_size;
}

static bool download(const char *path, bool pin, unsigned token) {
	char remote[DAV_PATH], db[640], id[33];
	long bytes = 0;
	int album;
	dav_client_t c;
	if (!valid(token) || !dav_session(&c, id, db) || !lookup(path, remote, &bytes, &album) || album < 0 || !valid(token))
		return false;
	struct stat st;
	if (bytes > 0 && !stat(path, &st) && st.st_size == bytes) {
		bool ok = mark(path, bytes, pin, NULL);
		if (ok) {
			publish(path);
			if (pin)
				save_art(path, album, token, false);
		}
		return ok;
	}
	if (!c.origin[0])
		return false;

	http_stream_t stream;
	if (!valid(token) || !dav_stream(&c, remote, &stream, 0))
		return false;
	long total = stream.content_length;
	if (total <= 0 || total >= 0x7fffffffL) {
		http_stream_close(&stream);
		return false;
	}
	pthread_mutex_lock(&disk);
	FILE *f = NULL;
	if (valid(token) && ensure(path) && mark(path, 0, false, NULL)) {
		unlink(path);
		f = fopen(path, "wb");
	}
	if (f)
		growfile_announce(path, total);
	pthread_mutex_unlock(&disk);
	if (!f) {
		http_stream_close(&stream);
		return false;
	}
	// Never wait for a cover request before opening the audio connection.
	save_art(path, album, token, true);
	unsigned char buf[32768];
	long done = 0;
	startup_t startup = {.block = 4, .audio = -1, .mp3 = has_extension(path, ".mp3")};
	bool streamable = startup.mp3 || has_extension(path, ".flac");
	bool started = false, ok = true;

	int retries = 0;
	while (done < total && valid(token)) {
		pthread_mutex_lock(&guard);
		if (token != generation) {
			pthread_mutex_unlock(&guard);
			break;
		}
		downloading = &stream;
		pthread_mutex_unlock(&guard);
		int n = http_stream_read(&stream, buf, sizeof(buf));
		pthread_mutex_lock(&guard);
		downloading = NULL;
		pthread_mutex_unlock(&guard);
		if (n <= 0) {
			http_stream_close(&stream);
			if (++retries > 3 || !valid(token) || !dav_stream(&c, remote, &stream, done) || stream.content_length != total - done) {
				ok = false;
				break;
			}
			continue;
		}
		if (n > total - done) {
			ok = false;
			break;
		}
		pthread_mutex_lock(&disk);
		ok = valid(token) && fwrite(buf, 1, n, f) == (size_t)n && fflush(f) == 0;
		pthread_mutex_unlock(&disk);
		if (!ok)
			break;
		done += n;
		growfile_progress(path, done);
		pthread_mutex_lock(&guard);
		progress.percent = (long long)done * 100 / total;
		pthread_mutex_unlock(&guard);
		if (!started && streamable && buffered(&startup, buf, n, done, total) && valid(token)) {
			started = true;
			publish(path);
		}
	}
	http_stream_close(&stream);
	pthread_mutex_lock(&disk);
	ok = fclose(f) == 0 && ok && done == total && valid(token);
	growfile_finish(path, ok);
	if (ok) {
		song_metadata_t meta = {0};
		metadata_read(path, &meta);
		ok = mark(path, total, pin, &meta);
	}
	if (!ok && writable() && safe_path(path) && !growfile_is_growing(path))
		unlink(path);
	pthread_mutex_unlock(&disk);
	if (ok && pin)
		save_art(path, album, token, false);
	if (ok && !started)
		publish(path);
	return ok;
}

static void *download_main(void *unused) {
	thread_be_background("webdav audio");
	pthread_mutex_lock(&guard);
	for (;;) {
		bool pin = false;
		current[0] = ready_path[0] = 0;
		if (pending[0]) {
			strcpy(current, pending);
			pending[0] = 0;
		} else if (cursor < offline.count) {
			pin = true;
			strcpy(current, offline.paths[cursor]);
		} else
			break;
		progress = (dav_transfer_t){true, pin, cursor + 1, offline.count, 0};
		unsigned token = generation;
		pthread_mutex_unlock(&guard);
		bool ok = download(current, pin, token);
		if (ok && valid(token)) {
			pthread_mutex_lock(&guard);
			long long limit = quota;
			pthread_mutex_unlock(&guard);
			pthread_mutex_lock(&disk);
			if (valid(token))
				trim(limit);
			pthread_mutex_unlock(&disk);
		}
		pthread_mutex_lock(&guard);
		if (token != generation)
			continue;
		if (pin && ok)
			cursor++;
		bool final = pin && cursor == offline.count;
		if (pin && !ok)
			cursor = offline.count;
		if ((!ok || final) && notify) {
			pthread_mutex_unlock(&guard);
			notify(pin ? NULL : current, ok);
			pthread_mutex_lock(&guard);
		}
	}
	dav_queue_free(&offline);
	cursor = 0;
	progress = (dav_transfer_t){0};
	worker = false;
	pthread_mutex_unlock(&guard);
	return NULL;
}

static bool start_worker(void) {
	if (worker)
		return true;
	pthread_t t;
	if (pthread_create(&t, NULL, download_main, NULL))
		return false;
	worker = true;
	pthread_detach(t);
	return true;
}
bool dav_fetch(const char *path, bool priority) {
	if (!path || !safe_path(path))
		return false;
	pthread_mutex_lock(&guard);
	bool ok = true;
	if (strcmp(current, path) && strcmp(pending, path)) {
		if (priority && current[0])
			stop_locked();
		if (priority || !pending[0]) {
			snprintf(pending, sizeof(pending), "%s", path);
			ok = start_worker();
			if (!ok)
				pending[0] = 0;
		}
	}
	pthread_mutex_unlock(&guard);
	return ok;
}

bool dav_pin(int album) {
	dav_queue_t q;
	if (!dav_queue(album, &q))
		return false;
	pthread_mutex_lock(&guard);
	bool ok = !offline.count && start_worker();
	if (ok) {
		offline = q;
		cursor = 0;
	} else
		dav_queue_free(&q);
	pthread_mutex_unlock(&guard);
	return ok;
}

void dav_stop_pin(void) {
	pthread_mutex_lock(&guard);
	if (progress.offline && strcmp(playing, current))
		stop_locked();
	cursor = offline.count;
	pthread_mutex_unlock(&guard);
}
void dav_media_release(void) {
	pthread_mutex_lock(&guard);
	stop_locked();
	pending[0] = playing[0] = ready_path[0] = 0;
	cursor = offline.count;
	pthread_mutex_unlock(&guard);
	pthread_mutex_lock(&disk);
	pthread_mutex_unlock(&disk);
}

void dav_protect(const char *path) {
	pthread_mutex_lock(&guard);
	snprintf(playing, sizeof(playing), "%s", path ? path : "");
	pthread_mutex_unlock(&guard);
}
dav_transfer_t dav_transfer(void) {
	pthread_mutex_lock(&guard);
	dav_transfer_t s = progress;
	pthread_mutex_unlock(&guard);
	return s;
}
bool dav_media_busy(void) {
	pthread_mutex_lock(&guard);
	bool b = worker || probing;
	pthread_mutex_unlock(&guard);
	return b;
}
void dav_media_init(dav_ready_fn ready, int limit_mb) {
	pthread_mutex_lock(&guard);
	if (!notify)
		notify = ready;
	quota = (long long)limit_mb * 1024 * 1024;
	pthread_mutex_unlock(&guard);
}

// Read just the metadata blocks. The compact DSF copy points to the ID3 tag
// immediately after the DSD header, leaving the sample payload on the server.
static bool read_part(http_stream_t *stream, void *out, int n, unsigned token) {
	unsigned char *p = out;
	while (n > 0 && valid(token)) {
		int got = http_stream_read(stream, p, n);
		if (got <= 0)
			return false;
		p += got;
		n -= got;
	}
	return !n;
}
static bool probe(const dav_client_t *c, const char *remote, const char *tmp, unsigned token) {
	http_stream_t s;
	if (!dav_stream(c, remote, &s, 0))
		return false;
	FILE *f = fopen(tmp, "wb");
	unsigned char buf[16384];
	bool ok = false;
	int remaining = 4 * 1024 * 1024;
	if (!f || !read_part(&s, buf, 4, token))
		goto end;
	if (!memcmp(buf, "DSD ", 4)) {
		if (!read_part(&s, buf + 4, 24, token))
			goto end;
		uint64_t at = 0;
		for (int i = 27; i >= 20; i--)
			at = (at << 8) | buf[i];
		if (!at || at >= s.content_length || s.content_length - at > remaining)
			goto end;
		memset(buf + 20, 0, 8);
		buf[20] = 28;
		if (fwrite(buf, 1, 28, f) != 28)
			goto end;
		http_stream_close(&s);
		if (!dav_stream(c, remote, &s, (long)at))
			goto end;
		remaining = s.content_length;
		if (remaining <= 0 || remaining > 4 * 1024 * 1024)
			goto end;
		while (remaining) {
			int n = remaining > 16384 ? 16384 : remaining;
			if (!read_part(&s, buf, n, token) || fwrite(buf, 1, n, f) != (size_t)n)
				goto end;
			remaining -= n;
		}
		ok = true;
	} else if (!memcmp(buf, "fLaC", 4)) {
		if (fwrite(buf, 1, 4, f) != 4)
			goto end;
		for (int block = 0; block < 128; block++) {
			if (!read_part(&s, buf, 4, token) || fwrite(buf, 1, 4, f) != 4)
				goto end;
			bool last = buf[0] & 128;
			int len = (buf[1] << 16) | (buf[2] << 8) | buf[3];
			if (len > remaining)
				goto end;
			remaining -= len;
			while (len) {
				int n = len > 16384 ? 16384 : len;
				if (!read_part(&s, buf, n, token) || fwrite(buf, 1, n, f) != (size_t)n)
					goto end;
				len -= n;
			}
			if (last) {
				ok = true;
				break;
			}
		}
	}
end:
	http_stream_close(&s);
	if (f && fclose(f))
		ok = false;
	return ok;
}

bool dav_picture(int album, char **data, size_t *size) {
	*data = NULL;
	*size = 0;
	dav_album_t a;
	if (!dav_albums(album, 1, &a))
		return false;
	if (a.cover && dav_cover(album, data, size, false))
		return true;
	free(*data);
	*data = NULL;
	char local[512] = "", remote[DAV_PATH] = "", file[544], tmp[96];
	dav_client_t c;
	char id[33], dbpath[640];
	if (!dav_session(&c, id, dbpath))
		return false;
	sqlite3 *db = catalog(true);
	sqlite3_stmt *s = query(db, "SELECT a.path,t.name FROM idx.tracks t JOIN idx.albums a ON a.id=t.album WHERE t.album=? AND (lower(t.name) LIKE '%.flac' OR lower(t.name) LIKE '%.dsf') ORDER BY t.name LIMIT 1");
	bool have = false;
	if (s) {
		sqlite3_bind_int(s, 1, album + 1);
		if (sqlite3_step(s) == SQLITE_ROW && local_name(col(s, 0), col(s, 1), local)) {
			snprintf(remote, sizeof(remote), "%s/%s", !strcmp(col(s, 0), "/") ? "" : col(s, 0), col(s, 1));
			sqlite3_stmt *add = query(db, "INSERT OR IGNORE INTO files(local,dir,name) VALUES(?,?,?)");
			if (add) {
				sqlite3_bind_text(add, 1, local, -1, SQLITE_STATIC);
				sqlite3_bind_text(add, 2, col(s, 0), -1, SQLITE_TRANSIENT);
				sqlite3_bind_text(add, 3, col(s, 1), -1, SQLITE_TRANSIENT);
				have = sqlite3_step(add) == SQLITE_DONE;
				sqlite3_finalize(add);
			}
		}
	}
	sqlite3_finalize(s);
	sqlite3_close(db);
	if (!have)
		return false;
	snprintf(file, sizeof(file), "%s", local);
	strcpy(strrchr(file, '/') + 1, "cover.jpg");
	albumart_t art = {0};
	pthread_mutex_lock(&guard);
	unsigned token = generation;
	probing = true;
	bool busy = worker;
	pthread_mutex_unlock(&guard);
	bool ok = albumart_load_for_file(file, &art);
	if (!ok) {
		bool cached = dav_playable(local);
		snprintf(tmp, sizeof(tmp), "/tmp/sonix-dav-%ld.%s", (long)getpid(), has_extension(local, ".dsf") ? "dsf" : "flac");
		if (cached || (!busy && valid(token) && probe(&c, remote, tmp, token))) {
			const char *from = cached ? local : tmp;
			if (!cached && valid(token)) {
				song_metadata_t m;
				metadata_read(from, &m);
				if (!dav_playable(local))
					mark(local, 0, false, &m);
			}
			ok = albumart_load_candidate(from, 0, &art);
			if (ok && valid(token) && art.size <= 1024 * 1024) {
				pthread_mutex_lock(&disk);
				if (valid(token) && ensure(local)) {
					FILE *f = fopen(file, "wb");
					if (f) {
						bool wrote = fwrite(art.data, 1, art.size, f) == art.size;
						if (fclose(f) || !wrote)
							unlink(file);
					}
				}
				pthread_mutex_unlock(&disk);
			}
		}
		unlink(tmp);
	}
	if (ok && !albumart_faulted(&art)) {
		*data = malloc(art.size);
		if (*data) {
			memcpy(*data, art.data, art.size);
			*size = art.size;
		}
	}
	albumart_free(&art);
	pthread_mutex_lock(&guard);
	probing = false;
	pthread_mutex_unlock(&guard);
	return *data != NULL;
}
