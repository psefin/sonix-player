#include "webdavpage.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/webdav.h"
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

static int editing, total, first = -1, side, stride, selected, offset, track_count;
static unsigned revision;
static bool refresh;
static lv_timer_t *timer;
typedef struct {
	lv_obj_t *box, *art, *title, *sub;
	cover_image_t image;
	int id;
	bool pending;
} tile_t;
static tile_t tiles[SLOTS];

static void open_settings(lv_event_t *e) { switch_screen(settings); }

static void show_tracks(void);
static void move_page(lv_event_t *e) {
	offset += (intptr_t)lv_event_get_user_data(e);
	show_tracks();
}

static void show_tracks(void) {
	static char names[TRACK_PAGE][256];
	int n = dav_tracks(selected, offset, TRACK_PAGE, names);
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

static void select_album(lv_event_t *e) {
	tile_t *tile = lv_event_get_user_data(e);
	if (tile->id < 0 || revision != dav_state().revision || switcher_back_drag_active())
		return;
	selected = tile->id;
	offset = 0;
	dav_album_t a;
	if (!dav_albums(selected, 1, &a)) {
		gui_notify_popup("browser_open_failed");
		return;
	}
	track_count = a.tracks;
	lv_label_set_text(settingsrow_page_title(tracks), a.title);
	show_tracks();
	switch_screen(tracks);
}

static bool load_cover(const char *key, int size, cover_image_t *image) {
	char *data = NULL;
	size_t len = 0;
	bool found = dav_cover(atoi(key), &data, &len) && cover_load_image_memory(data, len, size, size, COVER_FIT_COVER, image);
	free(data);
	return found;
}

static void release(int i) {
	tile_t *t = &tiles[i];
	qobuzart_release(&tiles, i);
	lv_image_set_src(t->art, &icon_music_note);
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

static void fill(int start) {
	static dav_album_t batch[SLOTS];
	int n = dav_albums(start, SLOTS, batch);
	for (int i = 0; i < SLOTS; i++) {
		int id = start + i, slot = id % SLOTS;
		tile_t *t = &tiles[slot];
		if (i < n && t->id == id)
			continue;
		release(slot);
		if (i >= n)
			continue;
		dav_album_t *a = &batch[i];
		t->id = id;
		lv_obj_set_pos(t->box, cfg->padding + (id % 2) * (side + 12), id / 2 * stride);
		lv_label_set_text(t->title, a->title);
		if (a->parent[0])
			lv_label_set_text_fmt(t->sub, "%s  ·  %d", a->parent, a->tracks);
		else
			lv_label_set_text_fmt(t->sub, "%s  %d", tr("search_tracks_2"), a->tracks);
		lv_obj_set_hidden(t->box, false);
		if (a->cover) {
			char key[32];
			snprintf(key, sizeof(key), "%d", id);
			qobuzart_request_with(&tiles, slot, key, side, load_cover);
			t->pending = true;
		}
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
		if (revision != state.revision) {
			unload(NULL);
			lv_obj_scroll_to_y(grid, 0, LV_ANIM_OFF);
		}
		revision = state.revision;
		refresh = false;
		last_position = -1;
		total = dav_count();
		lv_obj_set_height(extent, LV_MAX(1, ((total + 1) / 2) * stride));
		lv_obj_set_hidden(empty, total > 0);
		lv_obj_set_hidden(grid, total == 0);
	}
	int position = LV_MAX(0, lv_obj_get_scroll_y(grid));
	int start = LV_MAX(0, position / stride - 1) * 2;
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
			int current = bottom <= 0 ? total : LV_MIN(total, position / stride * 2 + 1);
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
		if (done)
			t->pending = false;
	}
}

static void tick(lv_timer_t *t) {
	dav_state_t s = dav_state();
	if (lv_screen_active() == wall)
		update_wall(s);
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
	if (dav_state().running) {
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
	lv_label_set_text(settingsrow_page_title(edit), tr(labels[editing]));
	lv_textarea_set_password_mode(field, editing == 2);
	lv_textarea_set_text(field, editing == 2 ? "" : fields[editing]);
	lv_textarea_set_placeholder_text(field, tr(labels[editing]));
	keyboard_reset(keyboard);
	switch_screen(edit);
}

static void open_wall(lv_event_t *e) {
	refresh = true;
	switch_screen(wall);
}

static void build_settings(void) {
	settings = lv_obj_create(NULL);
	lv_obj_t *rows = settingsrow_page(settings, cfg, "dav_name");
	for (int i = 0; i < 4; i++) {
		const char *def = i == 0 ? "https://webdav.123pan.cn" : i == 3 ? "/" : "";
		snprintf(fields[i], 128, "%s", config_get("webdav", keys[i], def));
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
	settingsrow_title(wall, cfg, "dav_name");
	switcher_attach_back_gesture(wall);
	lv_obj_t *b = lv_button_create(wall);
	lv_obj_remove_style_all(b);
	lv_obj_set_size(b, 56, 56);
	lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->padding + cfg->top_bar_height);
	lv_obj_t *icon = lv_image_create(b);
	lv_image_set_src(icon, &icon_music_settings);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(b, open_settings, LV_EVENT_CLICKED, NULL);
	int top = settingsrow_content_top(cfg);
	caption = lv_label_create(wall);
	lv_obj_add_style(caption, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(caption, &font_ui_20, 0);
	lv_obj_set_pos(caption, cfg->padding, top);
	empty = lv_button_create(wall);
	lv_obj_add_style(empty, &theme_style_card, 0);
	lv_obj_center(empty);
	lv_obj_t *hint = lv_label_create(empty);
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
		lv_obj_add_event_cb(t->box, select_album, LV_EVENT_CLICKED, t);
		lv_obj_t *bg = lv_obj_create(t->box);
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
	tracks = lv_obj_create(NULL);
	list = settingsrow_page(tracks, cfg, "albums");
	prev = settingsrow_action(list, "remap_button_prev", move_page, (void *)(intptr_t)-TRACK_PAGE);
	for (int i = 0; i < TRACK_PAGE; i++) {
		lines[i] = lv_label_create(list);
		lv_obj_set_width(lines[i], lv_pct(100));
		lv_obj_add_style(lines[i], &theme_style_text, 0);
		lv_obj_set_style_text_font(lines[i], &font_ui_22, 0);
		lv_obj_set_style_pad_all(lines[i], 10, 0);
	}
	next = settingsrow_action(list, "remap_button_next", move_page, (void *)(intptr_t)TRACK_PAGE);
}

static void loaded(lv_event_t *e) {
	refresh = true;
	lv_timer_resume(timer);
	tick(NULL);
}
static void paused(lv_event_t *e) {
	if (lv_screen_active() != wall && lv_screen_active() != settings)
		lv_timer_pause(timer);
}

void webdav_open(gui_config_t *config, bool setup) {
	if (!wall) {
		cfg = config;
		build_settings();
		build_wall();
		timer = lv_timer_create(tick, 100, NULL);
		lv_obj_t *pages[] = {settings, wall};
		for (int i = 0; i < 2; i++) {
			lv_obj_add_event_cb(pages[i], loaded, LV_EVENT_SCREEN_LOADED, NULL);
			lv_obj_add_event_cb(pages[i], paused, LV_EVENT_SCREEN_UNLOADED, NULL);
		}
	}
	if (setup || !account.user[0])
		open_settings(NULL);
	else
		open_wall(NULL);
}
