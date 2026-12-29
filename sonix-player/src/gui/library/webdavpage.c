#include "webdavpage.h"
#include "medialist.h"
#include "playlistpage.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/davmedia.h"
#include "src/system/streaming/webdav.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SLOTS QOBUZART_SLOTS
#define TRACK_PAGE 24
static gui_config_t *cfg;
static lv_obj_t *wall, *grid, *extent, *caption, *empty, *settings, *status, *action, *edit, *field, *tracks, *list;
static keyboard_t *keyboard;
static dav_account_t account;
static char *const fields[] = {account.server, account.user, account.password, account.folder};
static const char *const keys[] = {"server", "user", "password", "folder"};
static const char *const labels[] = {"dav_server", "dav_user", "dav_password", "dav_folder"};
static lv_obj_t *values[4], *seek, *prev, *next, *lines[TRACK_PAGE], *test_row;
static int last_position = -1;
static lv_obj_t *star_row, *pin_row, *transfer, *options, *source_btn, *order_btn, *layout_btn, *quota_btn, *empty_label, *detail_image, *detail_info;
static cover_image_t detail_art;
static char detail_key[80];
static bool detail_pending;
static int mode = 1, sort, columns = 2, limit_mb;
static const char *const modes[] = {"podcast_filter_all", "dav_name", "system_sd_card", "favourites", "dav_offline"};
static const char *const sorts[] = {"bootlogo_default", "trackmenu_album", "trackmenu_artist", "trackmenu_year", "medialist_sort_added_new"};
static char search[128], waiting[512];
static library_index_t *local_index;
static dav_view_t cloud;
static int locals;
static unsigned request;
static bool indexing, reset_scroll;

static int editing, total, first = -1, side, stride, selected, offset, track_count;
static unsigned revision;
static bool refresh;
static lv_obj_t *folders, *folder_list, *use_dir, *folder_rows[DAV_DIR_PAGE], *parent_dir, *folder_prev, *folder_next;
static dav_dirs_t dirs;
static bool folder_pending, auto_sync;
static lv_obj_t *auto_switch;
static void folder_update(void);

static lv_timer_t *timer;
typedef struct {
	lv_obj_t *box, *art, *title, *sub;
	cover_image_t image;
	int id, album;
	char local[512], art_key[80];
	lv_obj_t *bg;
	bool pending;
} tile_t;
static tile_t tiles[SLOTS];

static void prefetch(void) {
	char path[512];
	if (playlist_peek_auto(path, sizeof(path)) && dav_owned(path) && !dav_playable(path))
		dav_fetch(path, false);
}

static bool prepare_track(const char *path) {
	waiting[0] = 0;
	dav_protect(path);
	if (!dav_owned(path))
		return true;
	if (dav_playable(path)) {
		prefetch();
		return true;
	}
	device_state_stop();
	if (dav_fetch(path, true)) {
		snprintf(waiting, sizeof(waiting), "%s", path);
	} else
		gui_notify_popup("download_failed");
	return false;
}

typedef struct {
	char path[512];
	bool ok;
} event_t;
static void downloaded(void *arg) {
	event_t *ev = arg;
	if (!ev->path[0]) {
		gui_notify_popup(ev->ok ? "done" : "download_failed");
		refresh = true;
	} else if (!ev->ok && strcmp(waiting, ev->path)) {
		device_state_t st;
		device_state_get(&st);
		if (!strcmp(st.current_file, ev->path))
			gui_notify_popup("download_failed");
	} else if (!strcmp(waiting, ev->path)) {
		waiting[0] = 0;
		char path[512];
		if (!ev->ok)
			gui_notify_popup("download_failed");
		else if (!wifitransfer_get_enabled() && playlist_current_path(path, sizeof(path)) && !strcmp(path, ev->path) && dav_playable(path)) {
			device_state_play_queue_index(playlist_current_index());
			player_refresh_now_playing();
			switch_screen(player_screen);
		}
	}
	free(ev);
}
static void notify_download(const char *path, bool ok) {
	event_t *e = calloc(1, sizeof(*e));
	if (!e)
		return;
	e->ok = ok;
	if (path)
		snprintf(e->path, sizeof(e->path), "%s", path);
	if (!gui_post(downloaded, e))
		free(e);
}
static void sync_tick(lv_timer_t *t) {
	static bool connected;
	if (!auto_sync || !account.user[0] || !account.password[0])
		return;
	wifi_status_t s;
	wifi_get_status(&s);
	if (s.state != WIFI_STATE_CONNECTED) {
		connected = false;
		return;
	}
	if (!connected && !dav_busy() && !dav_media_busy() && gui_card_available() && lv_screen_active() != edit && lv_screen_active() != folders) {
		connected = dav_start(false);
	}
}
static void sync_changed(lv_event_t *e) {
	auto_sync = lv_obj_has_state(auto_switch, LV_STATE_CHECKED);
	config_set_bool("webdav", "auto_sync", auto_sync);
	if (!config_save())
		gui_notify_popup("dav_save_failed");
}
void webdav_init(void) {
	auto_sync = config_get_bool("webdav", "auto_sync", false);
	lv_timer_create(sync_tick, 15000, NULL);
	for (int i = 0; i < 4; i++) {
		const char *def = i == 0 ? "https://webdav.123pan.cn/webdav" : i == 3 ? "/" : "";
		snprintf(fields[i], 128, "%s", config_get("webdav", keys[i], def));
	}
	limit_mb = config_get_int("webdav", "cache_mb", 4096);
	if (limit_mb < 512 || limit_mb > 16384)
		limit_mb = 4096;
	dav_configure(&account);
	dav_media_init(notify_download, limit_mb);
	device_state_add_prepare_cb(prepare_track);
}

static void play(lv_event_t *e) {
	if (revision != dav_state().revision || wifitransfer_get_enabled()) {
		gui_notify_popup("browser_open_failed");
		return;
	}
	dav_queue_t q;
	if (!dav_queue(selected, &q)) {
		gui_notify_popup("card_write_failed");
		return;
	}
	int i = (intptr_t)lv_event_get_user_data(e);
	if (i == -2) {
		playlistpage_add_tracks((const char *const *)q.paths, q.count);
		dav_queue_free(&q);
		return;
	}
	int start = i < 0 ? 0 : offset + i;
	if (start < q.count) {
		device_state_play_list((const char *const *)q.paths, q.count, start);
		if (!waiting[0] && dav_playable(q.paths[start])) {
			player_refresh_now_playing();
			switch_screen(player_screen);
		}
	}
	dav_queue_free(&q);
}
static void refresh_detail(void) {
	dav_album_t a;
	if (!dav_details(selected, &a))
		return;
	lv_label_set_text(settingsrow_name_label(star_row), tr(a.starred ? "remove_from_favourites" : "medialist_add_to_favourites"));
	lv_label_set_text(settingsrow_name_label(pin_row), tr(a.pinned ? "dav_unpin" : "podcast_download"));
	if (a.year)
		lv_label_set_text_fmt(detail_info, "%s  ·  %d  ·  %d", a.parent, a.year, a.tracks);
	else
		lv_label_set_text_fmt(detail_info, "%s  ·  %d", a.parent, a.tracks);
}
static void detail_action(lv_event_t *e) {
	dav_album_t a;
	if (revision != dav_state().revision || !dav_details(selected, &a)) {
		gui_notify_popup("browser_open_failed");
		return;
	}
	bool ok;
	if (lv_event_get_user_data(e)) {
		if (dav_transfer().offline) {
			dav_stop_pin();
			refresh_detail();
			return;
		}
		ok = a.pinned ? dav_unpin(selected) : dav_pin(selected);
		if (ok && !a.pinned)
			gui_notify_popup("downloading");
	} else
		ok = dav_star(selected, !a.starred);
	if (!ok)
		gui_notify_popup("download_failed");
	refresh_detail();
}
static void open_settings(lv_event_t *e) { switch_screen(settings); }

static void show_tracks(void);
static void move_page(lv_event_t *e) {
	offset += (intptr_t)lv_event_get_user_data(e);
	show_tracks();
}

static void show_tracks(void) {
	static char names[TRACK_PAGE][256];
	int n = dav_titles(selected, offset, TRACK_PAGE, names);
	lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
	lv_obj_set_hidden(prev, !offset);
	lv_obj_set_hidden(next, offset + n >= track_count || n != TRACK_PAGE);
	for (int i = 0; i < TRACK_PAGE; i++) {
		lv_obj_set_hidden(lines[i], i >= n);
		if (i < n)
			lv_label_set_text(lines[i], names[i]);
	}
	if (!n)
		gui_notify_popup("browser_open_failed");
}

static void pin_long(lv_event_t *e) {
	tile_t *t = lv_event_get_user_data(e);
	if (t->id < 0 || indexing || t->local[0] || revision != dav_state().revision)
		return;
	toast_plain(dav_pin(t->album) ? "downloading" : "download_failed");
}
static void select_album(lv_event_t *e) {
	tile_t *tile = lv_event_get_user_data(e);
	if (indexing || tile->id < 0 || revision != dav_state().revision || switcher_back_drag_active())
		return;
	if (tile->local[0]) {
		char title[256];
		library_album_title(tile->local, title, sizeof(title));
		medialist_open(title, LIBRARY_LIST_TRACKS, LIBRARY_FILTER_ALBUM, tile->local);
		return;
	}
	selected = tile->album;
	offset = 0;
	dav_album_t a;
	if (!dav_details(selected, &a)) {
		gui_notify_popup("browser_open_failed");
		return;
	}
	snprintf(detail_key, sizeof(detail_key), "%d:%u:%s", selected, revision, a.art_key);
	track_count = a.tracks;
	lv_label_set_text(settingsrow_page_title(tracks), a.title);
	refresh_detail();
	show_tracks();
	switch_screen(tracks);
}

// Only detached tiles occupy this cache. Move the pixel buffer back
// into a visible tile on a hit, without allocating or copying it.
#define RECENT_COUNT 48
#define RECENT_BYTES (2 * 1024 * 1024)
static struct {
	char key[80];
	int side;
	cover_image_t image;
} recent[RECENT_COUNT];
static int used;
static size_t pixel_bytes;
static void remove_recent(int i, cover_image_t *out) {
	pixel_bytes -= recent[i].image.dsc.data_size;
	if (out)
		*out = recent[i].image;
	else
		cover_free(&recent[i].image);
	used--;
	memmove(recent + i, recent + i + 1, (used - i) * sizeof(recent[0]));
	memset(&recent[used], 0, sizeof(recent[0]));
}
static void remember(tile_t *t) {
	size_t bytes = t->image.dsc.data_size;
	if (!t->art_key[0] || !bytes || bytes > RECENT_BYTES)
		return;
	while (used >= RECENT_COUNT || pixel_bytes + bytes > RECENT_BYTES)
		remove_recent(0, NULL);
	strcpy(recent[used].key, t->art_key);
	recent[used].side = t->image.dsc.header.w;
	recent[used++].image = t->image;
	pixel_bytes += bytes;
	memset(&t->image, 0, sizeof(t->image));
}
static bool recall(tile_t *t) {
	for (int i = used - 1; i >= 0; i--) {
		if (recent[i].side == side && !strcmp(t->art_key, recent[i].key)) {
			remove_recent(i, &t->image);
			lv_image_set_src(t->art, &t->image.dsc);
			return true;
		}
	}
	return false;
}
static bool load_cover(const char *key, int size, cover_image_t *image) {
	if (key[0] == '/')
		return cover_load_for_file(key, size, size, COVER_FIT_COVER, image);
	int album;
	unsigned rev;
	char hash[33], cache[64];
	if (sscanf(key, "%d:%u:%32s", &album, &rev, hash) != 3 || rev != dav_state().revision)
		return false;
	snprintf(cache, sizeof(cache), "dav:%s:%d", hash, size);
	if (cover_remote_cached(cache, image))
		return true;
	char *data = NULL;
	size_t len = 0;
	bool found = dav_picture(album, &data, &len) && cover_load_image_memory(data, len, size, size, COVER_FIT_COVER, image);
	free(data);
	if (found && rev == dav_state().revision && storage_sd_ready() && storage_sd_writable())
		cover_remote_store(cache, image);
	return found;
}

static void release(int i) {
	tile_t *t = &tiles[i];
	qobuzart_release(&tiles, i);
	lv_image_set_src(t->art, &icon_music_note);
	remember(t);
	t->art_key[0] = 0;
	cover_free(&t->image);
	t->pending = false;
	t->id = -1;
	lv_obj_set_hidden(t->box, true);
}

static void unload(lv_event_t *e) {
	for (int i = 0; i < SLOTS; i++)
		release(i);
	first = -1;
}

typedef struct {
	unsigned serial;
	int mode, sort;
	char term[128];
	dav_view_t cloud;
	library_index_t *local;
} view_job_t;
static void dispose(view_job_t *j) {
	library_index_close(j->local);
	free(j->cloud.ids);
	free(j);
}
static void show_view(void *arg) {
	view_job_t *j = arg;
	if (j->serial == request) {
		library_index_close(local_index);
		free(cloud.ids);
		local_index = j->local;
		cloud = j->cloud;
		j->local = NULL;
		j->cloud.ids = NULL;
		locals = local_index ? library_index_count(local_index) : 0;
		total = locals + cloud.count;
		indexing = false;
		unload(NULL);
		lv_obj_set_height(extent, LV_MAX(1, ((total + columns - 1) / columns) * stride));
		lv_obj_set_hidden(empty, total > 0);
		lv_label_set_text(empty_label, tr(search[0] || mode > 1 ? "no_results" : "dav_setup"));
		lv_obj_set_hidden(grid, total == 0);
		if (reset_scroll) {
			lv_obj_scroll_to_y(grid, 0, LV_ANIM_OFF);
			reset_scroll = false;
		}
		last_position = -1;
	}
	dispose(j);
}
static void *view_worker(void *arg) {
	thread_be_background("dav view");
	view_job_t *j = arg;
	if (j->mode != 2)
		dav_view(j->term, j->mode == 3 ? 1 : j->mode == 4 ? 2 : 0, j->sort, &j->cloud);
	if (j->mode == 0 || j->mode == 2)
		j->local = library_index_open(LIBRARY_LIST_ALBUMS, j->term[0] ? LIBRARY_FILTER_SEARCH : LIBRARY_FILTER_NONE, j->term[0] ? j->term : NULL, j->sort == 3 ? LIBRARY_ORDER_YEAR_DESC : j->sort == 4 ? LIBRARY_ORDER_ADDED : LIBRARY_ORDER_DEFAULT, j->sort == 4);
	if (!gui_post(show_view, j))
		dispose(j);
	return NULL;
}
static void rebuild(void) {
	view_job_t *j = calloc(1, sizeof(*j));
	if (!j) {
		gui_notify_popup("dav_failed");
		return;
	}
	j->mode = mode;
	j->sort = sort;
	j->serial = ++request;
	strcpy(j->term, search);
	indexing = true;
	lv_label_set_text(caption, tr("loading"));
	lv_obj_set_hidden(seek, true);
	lv_obj_set_hidden(empty, true);
	pthread_t t;
	if (!pthread_create(&t, NULL, view_worker, j))
		pthread_detach(t);
	else {
		free(j);
		indexing = false;
		gui_notify_popup("dav_failed");
	}
}
static bool local_row(const char *name, const char *path, const char *artist, void *arg) {
	tile_t *t = arg;
	char title[256];
	snprintf(t->local, sizeof(t->local), "%s", name);
	library_album_title(name, title, sizeof(title));
	lv_label_set_text(t->title, title);
	lv_label_set_text_fmt(t->sub, "%s  ·  %s", tr("system_sd_card"), artist ? artist : "");
	if (path && path[0]) {
		qobuzart_request_with(&tiles, t - tiles, path, side, load_cover);
		t->pending = true;
	}
	return true;
}
static void tile_sub(tile_t *t, dav_album_t *a) { lv_label_set_text_fmt(t->sub, "%s%s%s%s  ·  %d", a->starred ? "♥ " : "", a->pinned ? "↓ " : "", mode == 0 ? "☁ " : "", a->parent, a->tracks); }
static void fill(int start) {
	for (int i = 0; i < SLOTS; i++) {
		int id = start + i, slot = id % SLOTS;
		tile_t *t = &tiles[slot];
		if (id < total && t->id == id)
			continue;
		release(slot);
		if (id >= total)
			continue;
		t->local[0] = 0;
		t->id = id;
		lv_obj_set_pos(t->box, cfg->padding + (id % columns) * (side + 12), id / columns * stride);
		if (id < locals) {
			if (!library_index_window(local_index, id, 1, local_row, t))
				continue;
		} else {
			dav_album_t a;
			t->album = cloud.ids[id - locals];
			if (!dav_details(t->album, &a))
				continue;
			lv_label_set_text(t->title, a.title);
			tile_sub(t, &a);
			snprintf(t->art_key, sizeof(t->art_key), "%d:%u:%s", t->album, revision, a.art_key);
			if (!recall(t)) {
				qobuzart_request_with(&tiles, slot, t->art_key, side, load_cover);
				t->pending = true;
			}
		}
		lv_obj_set_hidden(t->box, false);
	}
	first = start;
}

static void jump(lv_event_t *e) {
	int64_t range = lv_obj_get_scroll_y(grid) + lv_obj_get_scroll_bottom(grid);
	if (range > 0)
		lv_obj_scroll_to_y(grid, range * lv_slider_get_value(seek) / 10000, LV_ANIM_OFF);
}

static void update_wall(dav_state_t state) {
	if (refresh || revision != state.revision) {
		if (revision != state.revision)
			reset_scroll = true;
		revision = state.revision;
		refresh = false;
		rebuild();
	}
	if (indexing)
		return;
	int position = LV_MAX(0, lv_obj_get_scroll_y(grid));
	int start = LV_MAX(0, position / stride - 1) * columns;
	if (position != last_position || state.running) {
		last_position = state.running ? -1 : position;
		lv_obj_set_hidden(seek, total < 12 || state.running);
		if (state.running)
			lv_label_set_text_fmt(caption, "%s  %d   ·   %s  %d", tr("scan"), state.folders, tr("albums"), state.albums);
		else if (total < 12)
			lv_label_set_text_fmt(caption, "%s  %d", tr("albums"), total);
		else {
			lv_obj_update_layout(grid);
			int bottom = lv_obj_get_scroll_bottom(grid);
			int current = bottom <= 0 ? total : LV_MIN(total, position / stride * columns + 1);
			lv_label_set_text_fmt(caption, "%d / %d", current, total);
			if (!lv_obj_has_state(seek, LV_STATE_PRESSED) && position + bottom > 0)
				lv_slider_set_value(seek, (int64_t)position * 10000 / (position + bottom), LV_ANIM_OFF);
		}
	}
	if (total && start != first)
		fill(start);
	for (int i = 0; i < SLOTS; i++) {
		tile_t *t = &tiles[i];
		if (!t->pending)
			continue;
		bool done = false;
		if (qobuzart_take(&tiles, i, &t->image, &done))
			lv_image_set_src(t->art, &t->image.dsc);
		if (done) {
			t->pending = false;
			if (!t->local[0] && t->id >= 0) {
				dav_album_t a;
				if (dav_details(t->album, &a)) {
					lv_label_set_text(t->title, a.title);
					tile_sub(t, &a);
				}
			}
		}
	}
}

static void tick(lv_timer_t *t) {
	dav_state_t s = dav_state();
	if (lv_screen_active() == folders && folder_pending && !s.running)
		folder_update();
	if (lv_screen_active() == wall)
		update_wall(s);
	if (lv_screen_active() == tracks) {
		static bool active;
		if (revision != s.revision) {
			back_btn_cb(NULL);
			return;
		}
		dav_transfer_t d = dav_transfer();
		if (d.active && (d.offline || waiting[0])) {
			active = true;
			if (!d.offline)
				lv_label_set_text(transfer, tr("loading"));
			else
				lv_label_set_text_fmt(transfer, "%s %d / %d  ·  %d%%", tr("podcast_downloading"), d.current, d.count ? d.count : 1, d.percent);
			lv_obj_set_hidden(transfer, false);
			if (d.offline)
				lv_label_set_text(settingsrow_name_label(pin_row), tr("cancel"));
		} else if (active || refresh) {
			active = false;
			refresh = false;
			lv_obj_set_hidden(transfer, true);
			refresh_detail();
		}
		if (detail_pending) {
			bool done = false;
			if (qobuzart_take(&detail_art, 0, &detail_art, &done)) {
				lv_image_set_src(detail_image, &detail_art.dsc);
				refresh_detail();
			}
			if (done)
				detail_pending = false;
		}
	}
	if (lv_screen_active() == settings) {
		static dav_state_t prior;
		if (!refresh && s.running == prior.running && s.status == prior.status && s.folders == prior.folders && s.message == prior.message && s.revision == prior.revision)
			return;
		prior = s;
		refresh = false;
		lv_obj_set_hidden(test_row, s.running);

		lv_label_set_text(settingsrow_name_label(action), tr(s.running ? "cancel" : "scan"));
		if (s.running)
			lv_label_set_text_fmt(status, "%s  %d  ·  %s  %d", tr("scan"), s.folders, tr("albums"), s.albums);
		else if (s.status >= 400)
			lv_label_set_text_fmt(status, "%s (%d)", tr(s.message), s.status);
		else if (s.message && !strcmp(s.message, "done"))
			lv_label_set_text_fmt(status, "%s  ·  %s  %d", tr(s.message), tr("albums"), s.albums);
		else if (s.message)
			lv_label_set_text(status, tr(s.message));
		else
			lv_label_set_text(status, tr("dav_help"));
	}
}

static void scan_cb(lv_event_t *e) {
	if (dav_state().running)
		dav_cancel();
	else
		dav_start(lv_event_get_user_data(e) != NULL);
	tick(NULL);
}

static void set_values(void) {
	for (int i = 0; i < 4; i++)
		lv_label_set_text(values[i], i == 2 && fields[i][0] ? "********" : fields[i]);
	dav_configure(&account);
}

static void accept(lv_event_t *e) {
	const char *v = lv_textarea_get_text(field);
	if (strlen(v) >= sizeof(account.server) || strpbrk(v, "\r\n") || (editing == 0 && strncmp(v, "https://", 8))) {
		gui_notify_popup("dav_credentials");
		return;
	}
	if (editing == 4) {
		strcpy(search, v);
		reset_scroll = true;
		back_btn_cb(e);
		return;
	}
	if (editing < 2 && strcmp(v, fields[editing])) {
		account.password[0] = 0;
		config_set("webdav", "password", "");
	}
	strcpy(fields[editing], v);
	config_set("webdav", keys[editing], v);
	if (!config_save())
		gui_notify_popup("dav_save_failed");
	set_values();
	lv_textarea_set_text(field, "");
	back_btn_cb(e);
}

static void clear_field(lv_event_t *e) { lv_textarea_set_text(field, ""); }

static void edit_cb(lv_event_t *e) {
	if ((intptr_t)lv_event_get_user_data(e) != 4 && (dav_state().running || dav_media_busy())) {
		gui_notify_popup("libraryscan_check_running");
		return;
	}
	editing = (intptr_t)lv_event_get_user_data(e);
	if (!edit) {
		edit = lv_obj_create(NULL);
		lv_obj_add_style(edit, &theme_style_screen, 0);
		settingsrow_title(edit, cfg, "dav_name");
		field = lv_textarea_create(edit);
		lv_textarea_set_one_line(field, true);
		lv_textarea_set_max_length(field, 127);
		lv_obj_set_size(field, cfg->screen_width - 2 * cfg->padding, 68);
		lv_obj_add_style(field, &theme_style_card, 0);
		lv_obj_set_style_text_font(field, &font_ui_24, 0);
		lv_obj_align(field, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg));
		keyboard_style_caret(field);
		keyboard = keyboard_create(edit, cfg->screen_width, 316, field, NULL, "ok", accept, NULL);
		switcher_attach_back_gesture(edit);
		lv_obj_add_event_cb(edit, clear_field, LV_EVENT_SCREEN_UNLOADED, NULL);
	}
	lv_label_set_text(settingsrow_page_title(edit), tr(editing == 4 ? "artist_album_or_track" : labels[editing]));
	lv_textarea_set_password_mode(field, editing == 2);
	lv_textarea_set_text(field, editing == 4 ? search : editing == 2 ? "" : fields[editing]);
	lv_textarea_set_placeholder_text(field, tr(editing == 4 ? "artist_album_or_track" : labels[editing]));
	keyboard_reset(keyboard);
	switch_screen(edit);
}

static void open_wall(lv_event_t *e) {
	refresh = true;
	switch_screen(wall);
}

static void options_text(void) {
	lv_label_set_text(source_btn, tr(modes[mode]));
	lv_label_set_text(order_btn, tr(sorts[sort]));
	lv_label_set_text_fmt(layout_btn, "%d", columns);
	lv_label_set_text_fmt(quota_btn, "%d MB", limit_mb);
}
static void layout(void) {
	side = columns == 1 ? 78 : (cfg->screen_width - 2 * cfg->padding - 12 * (columns - 1)) / columns;
	stride = columns == 1 ? 92 : side + 68;
	for (int i = 0; i < SLOTS; i++) {
		tile_t *t = &tiles[i];
		int w = columns == 1 ? (int)cfg->screen_width - 2 * cfg->padding : side;
		int x = columns == 1 ? side + 14 : 0;
		lv_obj_set_size(t->box, w, stride - 6);
		lv_obj_set_size(t->bg, side, side);
		lv_obj_set_width(t->title, w - x);
		lv_obj_set_width(t->sub, w - x);
		lv_obj_set_pos(t->title, x, columns == 1 ? 10 : side + 5);
		lv_obj_set_pos(t->sub, x, columns == 1 ? 42 : side + 32);
	}
}
static void choice(lv_event_t *e) {
	int opt = (intptr_t)lv_event_get_user_data(e);
	switch (opt) {
	case 0:
		mode = (mode + 1) % 5;
		break;
	case 1:
		sort = (sort + 1) % 5;
		break;
	case 2:
		columns = columns % 3 + 1;
		layout();
		break;
	case 3:
		limit_mb = limit_mb >= 16384 ? 512 : 2 * limit_mb;
		dav_media_init(notify_download, limit_mb);
		config_set_int("webdav", "cache_mb", limit_mb);
		break;
	case 4:
		gui_notify_popup(dav_clear_cache() ? "done" : "dav_failed");
		return;
	case 5:
		medialist_open(tr("albums"), LIBRARY_LIST_ALBUMS, LIBRARY_FILTER_NONE, NULL);
		return;
	}
	config_set_int("webdav", "columns", columns);
	config_set_int("webdav", "sort", sort);
	if (!config_save())
		gui_notify_popup("dav_save_failed");
	reset_scroll = true;
	options_text();
}
static void options_cb(lv_event_t *e) {
	options_text();
	switch_screen(options);
}
static void folder_load(const char *path, int first) {
	if (!dav_browse(&account, path, first)) {
		gui_notify_popup("dav_credentials");
		return;
	}
	folder_pending = true;
	lv_obj_set_hidden(folder_list, true);
	toast_plain("loading");
	if (lv_screen_active() != folders)
		switch_screen(folders);
}
static void folder_update(void) {
	folder_pending = false;
	if (!dav_browse_result(&dirs)) {
		back_btn_cb(NULL);
		gui_notify_popup("dav_failed");
		return;
	}
	lv_obj_set_hidden(folder_list, false);
	lv_label_set_text(settingsrow_page_title(folders), dirs.path);
	lv_obj_set_hidden(parent_dir, !strcmp(dirs.path, "/"));
	lv_obj_set_hidden(folder_prev, dirs.start == 0);
	lv_obj_set_hidden(folder_next, dirs.start + DAV_DIR_PAGE >= dirs.count);
	for (int i = 0; i < DAV_DIR_PAGE; i++) {
		lv_obj_set_hidden(folder_rows[i], dirs.start + i >= dirs.count);
		lv_label_set_text(settingsrow_name_label(folder_rows[i]), dirs.names[i]);
	}
	lv_obj_scroll_to_y(folder_list, 0, LV_ANIM_OFF);
}
static void folder_click(lv_event_t *e) {
	int i = (intptr_t)lv_event_get_user_data(e);
	if (folder_pending || dav_state().running || dav_media_busy()) {
		gui_notify_popup("libraryscan_check_running");
		return;
	}
	if (i == -5) {
		folder_load("/", 0);
		return;
	}
	if (i == -4) {
		strcpy(account.folder, dirs.path);
		config_set("webdav", "folder", dirs.path);
		if (!config_save())
			gui_notify_popup("dav_save_failed");
		set_values();
		back_btn_cb(e);
		return;
	}
	if (i == -3 || i == -2) {
		folder_load(dirs.path, dirs.start + (i == -3 ? -DAV_DIR_PAGE : DAV_DIR_PAGE));
		return;
	}
	char path[260];
	strcpy(path, dirs.path);
	if (i == -1) {
		char *p = strrchr(path, '/');
		if (p)
			p[p == path] = 0;
	} else
		snprintf(path, sizeof(path), "%s%s%s", dirs.path, strcmp(dirs.path, "/") ? "/" : "", dirs.names[i]);
	folder_load(path, 0);
}
static void build_settings(void) {
	settings = lv_obj_create(NULL);
	lv_obj_t *rows = settingsrow_page(settings, cfg, "dav_name");
	for (int i = 0; i < 4; i++) {

		lv_obj_set_height(settingsrow_add(rows, labels[i], &values[i], edit_cb, (void *)(intptr_t)i), 64);
		lv_obj_set_width(values[i], cfg->screen_width * 43 / 100);
		lv_label_set_long_mode(values[i], LV_LABEL_LONG_DOT);
		lv_obj_set_style_text_align(values[i], LV_TEXT_ALIGN_RIGHT, 0);
		lv_obj_set_style_text_font(values[i], &font_ui_20, 0);
	}
	set_values();
	test_row = settingsrow_action(rows, "dav_test", scan_cb, settings);
	lv_obj_set_height(test_row, 64);
	action = settingsrow_action(rows, "scan", scan_cb, NULL);
	lv_obj_set_height(action, 64);
	lv_obj_set_height(settingsrow_add(rows, "albums", NULL, open_wall, NULL), 64);
	status = lv_label_create(rows);
	lv_obj_set_width(status, lv_pct(100));
	lv_obj_add_style(status, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(status, &font_ui_20, 0);
	lv_label_set_text(status, tr("dav_help"));
	settingsrow_add(rows, "music_browse", NULL, folder_click, (void *)(intptr_t)-5);
	settingsrow_toggle(rows, "dav_auto", &auto_switch, sync_changed);
	if (auto_sync)
		lv_obj_add_state(auto_switch, LV_STATE_CHECKED);
	folders = lv_obj_create(NULL);
	folder_list = settingsrow_page(folders, cfg, "dav_folder");
	use_dir = settingsrow_action(folder_list, "dav_use", folder_click, (void *)(intptr_t)-4);
	parent_dir = settingsrow_action(folder_list, "..", folder_click, (void *)(intptr_t)-1);
	folder_prev = settingsrow_action(folder_list, "remap_button_prev", folder_click, (void *)(intptr_t)-3);
	for (int i = 0; i < DAV_DIR_PAGE; i++)
		folder_rows[i] = settingsrow_add(folder_list, "dav_folder", NULL, folder_click, (void *)(intptr_t)i);
	folder_next = settingsrow_action(folder_list, "remap_button_next", folder_click, (void *)(intptr_t)-2);
	settingsrow_add(rows, "dav_cache", &quota_btn, choice, (void *)3);
	settingsrow_action(rows, "dav_clear", choice, (void *)4);
	options = lv_obj_create(NULL);
	lv_obj_t *o = settingsrow_page(options, cfg, "musicsettings_album_view");
	settingsrow_add(o, "dav_source", &source_btn, choice, NULL);
	settingsrow_add(o, "dav_sort", &order_btn, choice, (void *)1);
	settingsrow_add(o, "dav_columns", &layout_btn, choice, (void *)2);
	settingsrow_action(o, "dav_local_list", choice, (void *)5);
	settingsrow_add(o, "dav_name", NULL, open_settings, NULL);
	options_text();
}

static lv_obj_t *line(lv_obj_t *parent, int y, bool dim) {
	lv_obj_t *l = lv_label_create(parent);
	lv_obj_add_style(l, dim ? &theme_style_text_dim : &theme_style_text, 0);
	lv_obj_set_style_text_font(l, dim ? &font_ui_18 : &font_ui_20_bold, 0);
	lv_obj_set_width(l, side);
	lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
	lv_obj_set_pos(l, 0, y);
	return l;
}

static void build_wall(void) {
	wall = lv_obj_create(NULL);
	lv_obj_add_style(wall, &theme_style_screen, 0);
	settingsrow_title_corner_slots(settingsrow_title(wall, cfg, "albums"), cfg, 2);
	switcher_attach_back_gesture(wall);
	lv_obj_t *b = lv_button_create(wall);
	lv_obj_remove_style_all(b);
	lv_obj_set_size(b, 56, 56);
	lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->padding + cfg->top_bar_height);
	lv_obj_t *icon = lv_image_create(b);
	lv_image_set_src(icon, &icon_music_settings);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(b, options_cb, LV_EVENT_CLICKED, NULL);
	b = lv_button_create(wall);
	lv_obj_remove_style_all(b);
	lv_obj_set_size(b, 56, 56);
	lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -cfg->padding - 62, cfg->padding + cfg->top_bar_height);
	icon = lv_image_create(b);
	lv_image_set_src(icon, &icon_search);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(b, edit_cb, LV_EVENT_CLICKED, (void *)4);
	int top = settingsrow_content_top(cfg);
	caption = lv_label_create(wall);
	lv_obj_add_style(caption, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(caption, &font_ui_20, 0);
	lv_obj_set_pos(caption, cfg->padding, top);
	empty = lv_button_create(wall);
	lv_obj_add_style(empty, &theme_style_card, 0);
	lv_obj_center(empty);
	lv_obj_t *hint = lv_label_create(empty);
	empty_label = hint;
	lv_obj_add_style(hint, &theme_style_text, 0);
	lv_label_set_text(hint, tr("dav_setup"));
	lv_obj_center(hint);
	lv_obj_add_event_cb(empty, open_settings, LV_EVENT_CLICKED, NULL);
	seek = lv_slider_create(wall);
	lv_obj_set_size(seek, cfg->screen_width / 2, 8);
	lv_obj_align(seek, LV_ALIGN_TOP_RIGHT, -cfg->padding - 12, top + 10);
	lv_slider_set_range(seek, 0, 10000);
	lv_obj_add_style(seek, &theme_style_slider_track, LV_PART_MAIN);
	lv_obj_add_style(seek, &theme_style_accent_bg, LV_PART_INDICATOR);
	lv_obj_set_ext_click_area(seek, 12);
	theme_apply_slider_knob(seek);
	lv_obj_add_event_cb(seek, jump, LV_EVENT_VALUE_CHANGED, NULL);
	top += 36;
	grid = lv_obj_create(wall);
	lv_obj_remove_style_all(grid);
	lv_obj_set_size(grid, cfg->screen_width, cfg->screen_height - top);
	lv_obj_set_y(grid, top);
	lv_obj_set_scroll_dir(grid, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(grid, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_event_bubble(grid, true);
	extent = lv_obj_create(grid);
	lv_obj_remove_style_all(extent);
	lv_obj_set_size(extent, 1, 1);
	side = (cfg->screen_width - 2 * cfg->padding - 12) / 2;
	stride = side + 68;
	for (int i = 0; i < SLOTS; i++) {
		tile_t *t = &tiles[i];
		t->id = -1;
		t->box = lv_button_create(grid);
		lv_obj_remove_style_all(t->box);
		lv_obj_set_size(t->box, side, stride - 6);
		lv_obj_set_event_bubble(t->box, true);
		lv_obj_add_event_cb(t->box, select_album, LV_EVENT_SHORT_CLICKED, t);
		lv_obj_add_event_cb(t->box, pin_long, LV_EVENT_LONG_PRESSED, t);
		lv_obj_t *bg = lv_obj_create(t->box);
		t->bg = bg;
		lv_obj_remove_style_all(bg);
		lv_obj_add_style(bg, &theme_style_card, 0);
		lv_obj_set_style_radius(bg, 12, 0);
		lv_obj_set_style_clip_corner(bg, true, 0);
		lv_obj_set_style_pad_all(bg, 0, 0);
		lv_obj_set_size(bg, side, side);
		lv_obj_set_clickable(bg, false);
		lv_obj_set_scrollable(bg, false);
		t->art = lv_image_create(bg);
		lv_image_set_src(t->art, &icon_music_note);
		lv_obj_center(t->art);
		t->title = line(t->box, side + 5, false);
		t->sub = line(t->box, side + 32, true);
		lv_obj_set_hidden(t->box, true);
	}
	lv_obj_add_event_cb(wall, unload, LV_EVENT_SCREEN_UNLOADED, NULL);
	layout();
	tracks = lv_obj_create(NULL);
	list = settingsrow_page(tracks, cfg, "albums");
	detail_image = lv_image_create(list);
	lv_image_set_src(detail_image, &icon_music_note);
	detail_info = lv_label_create(list);
	lv_obj_add_style(detail_info, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(detail_info, &font_ui_20, 0);
	lv_obj_set_width(detail_info, lv_pct(100));
	lv_obj_set_style_text_align(detail_info, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_height(settingsrow_action(list, "medialist_play_in_sequence", play, (void *)(intptr_t)-1), 62);
	star_row = settingsrow_action(list, "medialist_add_to_favourites", detail_action, NULL);
	pin_row = settingsrow_action(list, "podcast_download", detail_action, (void *)1);
	lv_obj_set_height(star_row, 62);
	lv_obj_set_height(pin_row, 62);
	lv_obj_set_height(settingsrow_action(list, "add_to_playlist", play, (void *)(intptr_t)-2), 62);
	transfer = lv_label_create(list);
	lv_obj_add_style(transfer, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(transfer, &font_ui_20, 0);
	lv_label_set_text(transfer, "");
	prev = settingsrow_action(list, "remap_button_prev", move_page, (void *)(intptr_t)-TRACK_PAGE);
	for (int i = 0; i < TRACK_PAGE; i++) {
		lines[i] = lv_label_create(list);
		lv_obj_set_clickable(lines[i], true);
		lv_obj_set_event_bubble(lines[i], true);
		lv_obj_add_event_cb(lines[i], play, LV_EVENT_CLICKED, (void *)(intptr_t)i);
		lv_obj_set_width(lines[i], lv_pct(100));
		lv_obj_add_style(lines[i], &theme_style_text, 0);
		lv_obj_set_style_text_font(lines[i], &font_ui_22, 0);
		lv_obj_set_style_pad_all(lines[i], 10, 0);
	}
	next = settingsrow_action(list, "remap_button_next", move_page, (void *)(intptr_t)TRACK_PAGE);
}

static void loaded(lv_event_t *e) {
	if (lv_screen_active() == tracks) {
		qobuzart_request_with(&detail_art, 0, detail_key, 180, load_cover);
		detail_pending = true;
	}
	if (lv_screen_active() == wall) {
		lv_label_set_text(settingsrow_page_title(wall), search[0] ? search : tr(mode ? modes[mode] : "albums"));
	}

	refresh = true;
	lv_timer_resume(timer);
	tick(NULL);
}
static void paused(lv_event_t *e) {
	if (lv_event_get_target(e) == tracks) {
		qobuzart_release(&detail_art, 0);
		detail_pending = false;
		lv_image_set_src(detail_image, &icon_music_note);
		cover_free(&detail_art);
	}
	if (lv_event_get_target(e) == folders)
		folder_pending = false;
	if (lv_screen_active() != wall && lv_screen_active() != settings && lv_screen_active() != tracks && lv_screen_active() != folders)
		lv_timer_pause(timer);
}

static void open_page(gui_config_t *config, bool setup, bool combined, const char *term) {
	if (!wall) {
		cfg = config;
		columns = config_get_int("webdav", "columns", 2);
		if (columns < 1 || columns > 3)
			columns = 2;
		sort = config_get_int("webdav", "sort", 0);
		if (sort < 0 || sort >= 5)
			sort = 0;
		build_settings();
		build_wall();
		timer = lv_timer_create(tick, 100, NULL);
		lv_obj_t *pages[] = {settings, wall, tracks, folders};
		for (int i = 0; i < 4; i++) {
			lv_obj_add_event_cb(pages[i], loaded, LV_EVENT_SCREEN_LOADED, NULL);
			lv_obj_add_event_cb(pages[i], paused, LV_EVENT_SCREEN_UNLOADED, NULL);
		}
	}
	if (!setup) {
		mode = combined ? 0 : 1;
		reset_scroll = true;
		snprintf(search, sizeof(search), "%s", term ? term : "");
	}
	if (setup || (!combined && !account.user[0]))
		open_settings(NULL);
	else
		open_wall(NULL);
}

void webdav_open(gui_config_t *config, bool setup) { open_page(config, setup, false, NULL); }
void webdav_albums(gui_config_t *config) { open_page(config, false, true, NULL); }

void webdav_search(gui_config_t *config, const char *term) { open_page(config, false, false, term); }
