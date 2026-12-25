#include "roon.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/scrolltext.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/lang.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/wifi.h"
#include "src/system/remote/squeezelite.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

lv_obj_t *roon_screen;
static lv_obj_t *toggle, *picture, *title, *artist, *album, *slider, *times, *play, *buttons, *status, *api_label;
static lv_obj_t *header, *settings, *quick_row, *quick, *list, *output_label, *hint, *prompt, *clock_row, *total;
static sq_outputs_t outputs;
static cover_image_t cover;
static char current[128];
static const char *root;
static lv_timer_t *timer;

bool roon_supported(void) {
	const sysinfo_model_t *model = sysinfo_model();
#ifdef HOST_BUILD
	if (!model) return true;
#endif
	return model && !strcmp(model->update_stem, "r3proii");
}

static lv_obj_t *backdrop, *shade, *poster, *poster_header, *large_art, *poster_title, *poster_artist, *spec;
static cover_image_t blur;
static unsigned art_revision, painted;
static bool dark;
static lv_color_t fallback;
static lv_point_t start;
static bool dragging;

static void clear_cover(void) {
	lv_image_set_inner_align(picture, LV_IMAGE_ALIGN_CENTER);
	lv_image_set_src(picture, &icon_menu_streaming);
	if (large_art) lv_image_set_src(large_art, NULL);
	if (backdrop) lv_image_set_src(backdrop, NULL);
	cover_free(&blur);
	cover_free(&cover);
	current[0] = 0;
	art_revision++;
}

// Both views run on the LVGL thread. Consume each compressed image just once,
// even if the user never visits the receiver page after changing tracks.
const cover_image_t *roon_card_cover(unsigned *revision) {
	sq_track_t t;
	void *bytes;
	size_t size;
	char key[128];
	bool pending = sq_take_art(&bytes, &size, key);
	sq_track(&t);
	if (!sq_enabled()) t = (sq_track_t){0};
	if (*current && strcmp(current, t.art)) clear_cover();
	if (pending) {
		if (*t.art && !strcmp(key, t.art)) {
			clear_cover();
			if (cover_load_image_memory(bytes, size, 480, 480, COVER_FIT_COVER, &cover)) {
				lv_image_set_src(picture, &cover.dsc);
				lv_image_set_inner_align(picture, LV_IMAGE_ALIGN_STRETCH);
				lv_image_set_src(large_art, &cover.dsc);
				strcpy(current, key);
			}
		}
		free(bytes);
	}
	*revision = art_revision;
	return cover.pixels ? &cover : NULL;
}

static void paint_art(void) {
	unsigned revision;
	const cover_image_t *src = roon_card_cover(&revision);
	if (painted == revision && dark == theme()->dark && lv_color_eq(fallback, theme()->accent)) return;
	fallback = theme()->accent;
	painted = revision;
	dark = theme()->dark;
	if (!src) lv_obj_set_hidden(poster, true);
	// Blur a small crop only on a sleeve change, not on progress ticks.
	if (src && !blur.pixels && cover_blur_fill(src, 120, 180, &blur))
		lv_image_set_src(backdrop, &blur.dsc);
	lv_obj_set_hidden(backdrop, !blur.pixels);
	lv_obj_set_hidden(shade, !blur.pixels);
	lv_obj_set_style_bg_color(shade, theme()->screen_bg, 0);
	lv_obj_set_style_bg_grad_color(shade, theme()->screen_bg, 0);
	lv_obj_set_style_bg_main_opa(shade, dark ? LV_OPA_10 : LV_OPA_80, 0);
	lv_obj_set_style_bg_grad_opa(shade, LV_OPA_COVER, 0);
	lv_color_t accent = src ? lv_color_hex(cover_dominant_tone(src)) : theme()->accent;
	if (src) {
		// Keep the white play glyph legible on yellow and near-white covers.
		while (lv_color_brightness(accent) > 145) accent = lv_color_darken(accent, 32);
		while (lv_color_brightness(accent) < 90) accent = lv_color_lighten(accent, 24);
	}
	lv_obj_set_style_bg_color(lv_obj_get_parent(play), accent, 0);
	lv_obj_set_style_bg_color(slider, accent, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(slider, accent, LV_PART_KNOB);
}

static void cover_gesture(lv_event_t *e) {
	lv_indev_t *in = lv_indev_active();
	if (!in) return;
	lv_point_t p;
	lv_indev_get_point(in, &p);
	switch (lv_event_get_code(e)) {
	case LV_EVENT_PRESSED:
		start = p;
		dragging = true;
		break;
	case LV_EVENT_PRESS_LOST:
		dragging = false;
		break;
	case LV_EVENT_RELEASED: {
		if (!dragging) return;
		dragging = false;
		int dx = p.x - start.x, dy = p.y - start.y;
		if (abs(dx) >= 64 && abs(dx) > 2 * abs(dy))
			sq_command(dx < 0 ? "next" : "previous");
		else if (abs(dx) < 12 && abs(dy) < 12 && cover.pixels)
			lv_obj_set_hidden(poster, lv_event_get_target(e) == poster);
		break;
	}
	default: break;
	}
}

static void attach_cover(lv_obj_t *obj) {
	lv_obj_set_clickable(obj, true);
	lv_obj_set_press_lock(obj, true);
	lv_obj_set_event_bubble(obj, false);
	lv_obj_set_gesture_bubble(obj, false);
	lv_obj_add_event_cb(obj, cover_gesture, LV_EVENT_ALL, NULL);
}

static bool chinese(void) { return !strcmp(lang_current(), "Chinese"); }

static lv_obj_t *queue_screen, *queue_list, *queue_button;
static sq_queue_t tracks;

static void refresh_queue(void) {
	if (!sq_queue_read(&tracks)) return;
	lv_obj_clean(queue_list);
	bool zh = chinese();
	if (tracks.count <= 0) {
		const char *notice = tracks.count == -1 ? (zh ? "正在加载队列" : "Loading queue") :
			tracks.count == -2 ? (zh ? "队列不可用" : "Queue unavailable") :
			(zh ? "队列为空" : "Queue empty");
		lv_obj_t *label = lv_label_create(queue_list);
		lv_obj_add_style(label, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(label, &font_ui_22, 0);
		lv_label_set_text(label, notice);
		return;
	}
	for (int i = 0; i < tracks.count; i++) {
		lv_obj_t *row = lv_obj_create(queue_list);
		lv_obj_set_size(row, lv_pct(100), 86);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_set_scrollable(row, false);
		lv_obj_set_style_pad_all(row, 12, 0);
		lv_obj_t *number = lv_label_create(row);
		lv_obj_add_style(number, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(number, &font_ui_20, 0);
		lv_label_set_text_fmt(number, "%02d", i+1);
		lv_obj_align(number, LV_ALIGN_LEFT_MID, 0, 0);
		for (int j = 0; j < 2; j++) {
			lv_obj_t *label = lv_label_create(row);
			lv_obj_add_style(label, j ? &theme_style_text_dim : &theme_style_text, 0);
			lv_obj_set_style_text_font(label, j ? &font_ui_18 : &font_ui_22, 0);
			lv_obj_set_width(label, lv_pct(89));
			lv_obj_set_height(label, lv_font_get_line_height(j ? &font_ui_18 : &font_ui_22));
			lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
			lv_label_set_text(label, j ? tracks.items[i].artist : tracks.items[i].title);
			lv_obj_align(label, LV_ALIGN_LEFT_MID, 42, j ? 15 : -12);
		}
	}
}

static void choose(lv_event_t *e) {
	if (switcher_back_drag_active()) return;
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (sq_select_output(outputs.revision, index)) switch_screen_return_to(roon_screen);
	else gui_notify_popup(chinese() ? "设备列表已更新，请重新选择" : "Outputs changed. Select again.");
}

static void rebuild_outputs(void) {
	lv_obj_clean(list);
	for (int i = 0; i < outputs.count; i++) {
		sq_output_t *o = &outputs.items[i];
		lv_obj_t *row = lv_button_create(list);
		lv_obj_set_size(row, lv_pct(100), 82);
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_pad_all(row, 12, 0);
		lv_obj_add_event_cb(row, choose, LV_EVENT_CLICKED, (void *)(intptr_t)i);
		lv_obj_t *name = lv_label_create(row);
		lv_obj_add_style(name, &theme_style_text, 0);
		lv_obj_set_style_text_font(name, &font_ui_24, 0);
		lv_obj_set_width(name, lv_pct(86));
		scrolltext_apply(name);
		scrolltext_set(name, o->name);
		lv_obj_align(name, LV_ALIGN_LEFT_MID, 0, -12);
		lv_obj_t *id = lv_label_create(row);
		lv_obj_add_style(id, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(id, &font_ui_16, 0);
		size_t len = strlen(o->id);
		lv_label_set_text_fmt(id, "ID  %s", o->id + (len > 12 ? len - 12 : 0));
		lv_obj_align(id, LV_ALIGN_LEFT_MID, 0, 16);
		if (o->selected) {
			lv_obj_t *check = lv_image_create(row);
			lv_image_set_src(check, &icon_check);
			lv_obj_add_style(check, &theme_style_icon, 0);
			lv_obj_align(check, LV_ALIGN_RIGHT_MID, -4, 0);
		}
	}
}

static void show_time(lv_event_t *e) {
	(void)e;
	int pos = lv_slider_get_value(slider), duration = lv_slider_get_max_value(slider);
	lv_label_set_text_fmt(times, "%d:%02d", pos / 60, pos % 60);
	lv_label_set_text_fmt(total, "%d:%02d", duration / 60, duration % 60);
}

static void refresh(lv_timer_t *unused) {
	(void)unused;
	bool on = sq_enabled(), zh = chinese();
	lv_obj_set_state(toggle, LV_STATE_CHECKED, on);
	lv_obj_set_state(toggle, LV_STATE_DISABLED, !sq_available());
	lv_obj_set_state(quick, LV_STATE_CHECKED, on);
	lv_obj_set_state(quick, LV_STATE_DISABLED, !sq_available());
	sq_track_t t;
	paint_art();
	sq_track(&t);
	if (!on) t = (sq_track_t){0};
	scrolltext_set(poster_title, t.title);
	scrolltext_set(poster_artist, t.artist);
	int hz = sq_rate();
	char format[48] = "";
	if (hz && on) {
		if (hz % 1000) snprintf(format, sizeof(format), "PCM  ·  %d.%d kHz", hz / 1000, hz % 1000 / 100);
		else snprintf(format, sizeof(format), "PCM  ·  %d kHz", hz / 1000);
	}
	scrolltext_set(spec, format);

	if (sq_outputs(&outputs)) rebuild_outputs();
	lv_obj_set_hidden(queue_button, !t.online || !outputs.count);
	if (lv_screen_active() == queue_screen) refresh_queue();
	const char *output = NULL;
	for (int i = 0; i < outputs.count; i++)
		if (outputs.items[i].selected) output = outputs.items[i].name;
	char heading[300];
	snprintf(heading, sizeof(heading), "Roon%s%s", on && output ? "  ·  " : "", on && output ? output : "");
	scrolltext_set(header, heading);
	scrolltext_set(poster_header, heading);
	lv_obj_set_hidden(quick_row, on && t.online);
	lv_obj_set_hidden(prompt, !on || t.online || !outputs.count);
	lv_obj_set_hidden(hint, t.online);
	const char *api = sq_api_status();
	if (zh) {
		if (!strcmp(api, "Finding Roon API")) api = "正在查找 Roon 服务器";
		else if (!strcmp(api, "Enable in Roon > Extensions")) api = "请在 Roon 设置的扩展中授权";
		else if (!strcmp(api, "Roon API connected")) api = "Roon 已连接";
		else if (!strcmp(api, "Output offline")) api = "已绑定的设备离线";
		else if (!strcmp(api, "Select output")) api = outputs.count ? "请选择 R3 对应的输出" : "请在 Roon 音频设置中启用设备";
	}
	scrolltext_set(hint, !sq_available() ? "sonix-squeezelite missing" : on ? api :
		(zh ? "开启 Squeezelite 后，在 Roon 中选择本机" : "Enable Squeezelite to start"));
	scrolltext_set(title, t.title[0] ? t.title : t.online ? (zh ? "等待播放" : "Ready to play") : "Sonix R3 Pro II");
	scrolltext_set(artist, t.artist);
	scrolltext_set(album, t.album);
	lv_obj_set_hidden(artist, !t.artist[0]);
	lv_obj_set_hidden(album, !t.album[0]);
	lv_obj_set_hidden(buttons, !t.online);
	lv_obj_set_hidden(clock_row, t.duration <= 0);
	lv_obj_set_hidden(slider, t.duration <= 0);
	lv_image_set_src(play, t.playing ? &icon_pause_large : &icon_play_large);
	if (t.duration > 0 && !lv_slider_is_dragged(slider)) {
		lv_obj_set_clickable(slider, t.seekable);
		lv_slider_set_range(slider, 0, t.duration);
		lv_slider_set_value(slider, t.position, LV_ANIM_OFF);
		show_time(NULL);
	}
	char audio[96];
	sq_audio_status(audio, sizeof(audio));
	scrolltext_set(api_label, !on ? (zh ? "接收已关闭" : "Receiver off") : api);
	scrolltext_set(status, sq_available() ? audio : "sonix-squeezelite missing");
	lv_obj_set_hidden(list, !on || !outputs.count);
	lv_obj_set_hidden(output_label, !on || (!outputs.count && !outputs.missing));
	scrolltext_set(output_label, outputs.unsaved ? (zh ? "绑定保存失败，请重新选择" : "Could not save. Select again.") :
		outputs.missing ? (zh ? "设备离线，可等待或重新绑定" : "Output offline. Wait or select another") :
		(zh ? "选择 R3 对应的输出" : "Select the R3 output"));
}

static void changed(lv_event_t *e) {
	bool on = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
#ifndef HOST_BUILD
	wifi_status_t wifi;
	wifi_get_status(&wifi);
	if (on && wifi.state != WIFI_STATE_CONNECTED) {
		gui_notify_popup("enable_wi_fi_first");
		refresh(NULL);
		return;
	}
#endif
	if (!sq_enable(on, root)) gui_notify_popup("Squeezelite · Audio busy");
	refresh(NULL);
}

static void seek(lv_event_t *e) {
	(void)e;
	char cmd[32];
	snprintf(cmd, sizeof(cmd), "seek %d", (int)lv_slider_get_value(slider));
	sq_command(cmd);
}

static void command(lv_event_t *e) { sq_command(lv_event_get_user_data(e)); }

static lv_obj_t *button(const lv_image_dsc_t *icon, const char *action) {
	lv_obj_t *btn = lv_button_create(buttons);
	bool main = !strcmp(action, "playpause");
	lv_obj_set_size(btn, main ? 80 : 64, main ? 80 : 64);
	lv_obj_add_style(btn, &theme_style_card, 0);
	lv_obj_add_style(btn, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0);
	if (main) lv_obj_add_style(btn, &theme_style_accent_bg, 0);
	lv_obj_add_event_cb(btn, command, LV_EVENT_CLICKED, (void *)action);
	lv_obj_t *img = lv_image_create(btn);
	lv_image_set_src(img, icon);
	lv_obj_add_style(img, &theme_style_icon, 0);
	if (main) lv_obj_set_style_image_recolor(img, lv_color_white(), 0);
	lv_obj_center(img);
	return img;
}

static lv_obj_t *line(lv_obj_t *parent, const lv_font_t *font) {
	lv_obj_t *label = lv_label_create(parent);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_add_style(label, font == &font_ui_28 ? &theme_style_text : &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, font, 0);
	lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(label);
	return label;
}

static void visibility(lv_event_t *e) {
	sq_queue_show(lv_screen_active() == queue_screen);
	if (lv_event_get_code(e) == LV_EVENT_SCREEN_LOADED) {
		refresh(NULL);
		lv_timer_resume(timer);
	} else if (lv_screen_active() != roon_screen && lv_screen_active() != settings && lv_screen_active() != queue_screen) {
		// LVGL sends LOADED for the next screen before UNLOADED for this one.
		lv_timer_pause(timer);
	}
}

static lv_obj_t *group(lv_obj_t *parent, int height) {
	lv_obj_t *obj = lv_obj_create(parent);
	lv_obj_remove_style_all(obj);
	lv_obj_set_size(obj, lv_pct(100), height);
	lv_obj_set_scrollable(obj, false);
	return obj;
}

static lv_obj_t *clock_label(lv_align_t align) {
	lv_obj_t *label = lv_label_create(clock_row);
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, &font_ui_18, 0);
	lv_obj_align(label, align, 0, 0);
	return label;
}

void roon_page_init(gui_config_t *cfg) {
	root = cfg->sd_root_path;
	bool zh = chinese();
	settings = lv_obj_create(NULL);
	switcher_attach_back_gesture(settings);
	lv_obj_t *options = settingsrow_page(settings, cfg, zh ? "Roon 设置" : "Roon settings");
	settingsrow_toggle(options, "Squeezelite", &toggle, changed);
	api_label = line(options, &font_ui_22);
	status = line(options, &font_ui_18);
	output_label = line(options, &font_ui_22);
	lv_obj_set_style_margin_top(output_label, 16, 0);
	list = group(options, LV_SIZE_CONTENT);
	lv_obj_set_flex_flow(list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_style_pad_gap(list, 8, 0);

	queue_screen = lv_obj_create(NULL);
	switcher_attach_back_gesture(queue_screen);
	queue_list = settingsrow_page(queue_screen, cfg, zh ? "播放队列" : "Play queue");
	tracks.count = -1;
	tracks.revision = (unsigned)-1;

	lv_obj_t *page = settingsrow_page(roon_screen, cfg, "Roon");
	backdrop = lv_image_create(roon_screen);
	lv_obj_set_size(backdrop, lv_pct(100), lv_pct(100));
	lv_image_set_inner_align(backdrop, LV_IMAGE_ALIGN_STRETCH);
	lv_obj_move_to_index(backdrop, 0);
	shade = group(roon_screen, lv_pct(100));
	lv_obj_set_clickable(shade, false);
	lv_obj_set_style_bg_opa(shade, LV_OPA_COVER, 0);
	lv_obj_set_style_bg_grad_dir(shade, LV_GRAD_DIR_VER, 0);
	lv_obj_move_to_index(shade, 1);
	header = settingsrow_page_title(roon_screen);
	settingsrow_title_corner_slots(header, cfg, 2);
	lv_obj_set_style_text_font(header, &font_ui_26, 0);
	scrolltext_apply(header);
	queue_button = lv_button_create(roon_screen);
	lv_obj_set_size(queue_button, 56, 56);
	lv_obj_add_style(queue_button, &theme_style_card, 0);
	lv_obj_add_style(queue_button, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(queue_button, LV_RADIUS_CIRCLE, 0);
	lv_obj_align(queue_button, LV_ALIGN_TOP_RIGHT, -cfg->padding - 62, cfg->top_bar_height + cfg->padding);
	lv_obj_add_event_cb(queue_button, switch_screen_cb, LV_EVENT_CLICKED, queue_screen);
	lv_obj_t *queue_icon = lv_image_create(queue_button);
	lv_image_set_src(queue_icon, &icon_list_queue);
	lv_obj_add_style(queue_icon, &theme_style_icon, 0);
	lv_obj_center(queue_icon);
	lv_obj_t *gear = lv_button_create(roon_screen);
	lv_obj_set_size(gear, 56, 56);
	lv_obj_add_style(gear, &theme_style_card, 0);
	lv_obj_add_style(gear, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(gear, LV_RADIUS_CIRCLE, 0);
	lv_obj_align(gear, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->top_bar_height + cfg->padding);
	lv_obj_add_event_cb(gear, switch_screen_cb, LV_EVENT_CLICKED, settings);
	lv_obj_t *icon = lv_image_create(gear);
	lv_image_set_src(icon, &icon_music_settings);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);

	lv_obj_set_style_pad_top(page, 4, 0);
	lv_obj_set_style_pad_bottom(page, 20, 0);
	lv_obj_set_style_pad_gap(page, 6, 0);
	lv_obj_set_flex_align(page, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	quick_row = settingsrow_toggle(page, "Squeezelite", &quick, changed);
	lv_obj_t *frame = lv_obj_create(page);
	lv_obj_remove_style_all(frame);
	lv_obj_set_size(frame, 300, 300);
	lv_obj_add_style(frame, &theme_style_card, 0);
	lv_obj_set_style_radius(frame, 16, 0);
	lv_obj_set_style_clip_corner(frame, true, 0);
	lv_obj_set_style_pad_all(frame, 0, 0);
	lv_obj_set_scrollable(frame, false);
	attach_cover(frame);
	picture = lv_image_create(frame);
	lv_obj_set_size(picture, 300, 300);
	clear_cover();
	lv_obj_center(picture);
	title = line(page, &font_ui_28);
	artist = line(page, &font_ui_22);
	album = line(page, &font_ui_18);
	hint = line(page, &font_ui_20);
	prompt = settingsrow_action(page, zh ? "选择播放设备" : "Select output", switch_screen_cb, settings);
	lv_obj_set_height(prompt, 68);
	slider = lv_slider_create(page);
	lv_obj_set_size(slider, lv_pct(90), 8);
	lv_obj_add_style(slider, &theme_style_slider_track, LV_PART_MAIN);
	lv_obj_add_style(slider, &theme_style_accent_bg, LV_PART_INDICATOR);
	lv_obj_add_style(slider, &theme_style_accent_bg, LV_PART_KNOB);
	lv_obj_set_style_margin_top(slider, 12, 0);
	lv_obj_set_style_margin_bottom(slider, 4, 0);
	lv_obj_set_ext_click_area(slider, 14);
	lv_obj_add_event_cb(slider, seek, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(slider, show_time, LV_EVENT_VALUE_CHANGED, NULL);
	clock_row = group(page, 26);
	lv_obj_set_width(clock_row, lv_pct(90));
	times = clock_label(LV_ALIGN_LEFT_MID);
	total = clock_label(LV_ALIGN_RIGHT_MID);
	spec = clock_label(LV_ALIGN_CENTER);
	lv_obj_set_width(spec, lv_pct(55));
	lv_obj_set_style_text_align(spec, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(spec);
	buttons = group(page, 82);
	lv_obj_set_flex_flow(buttons, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(buttons, LV_FLEX_ALIGN_SPACE_EVENLY, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	button(&icon_skip_back, "previous");
	play = button(&icon_play_large, "playpause");
	button(&icon_skip_forward, "next");
	poster = lv_obj_create(roon_screen);
	lv_obj_remove_style_all(poster);
	lv_obj_set_size(poster, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_color(poster, lv_color_hex(0x111111), 0);
	lv_obj_set_style_bg_opa(poster, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(poster, false);
	lv_obj_set_hidden(poster, true);
	attach_cover(poster);
	poster_header = line(poster, &font_ui_20);
	lv_obj_set_width(poster_header, lv_pct(65));
	lv_obj_set_style_text_color(poster_header, lv_color_hex(0xcccccc), 0);
	lv_obj_align(poster_header, LV_ALIGN_TOP_MID, 0, cfg->top_bar_height + 25);
	large_art = lv_image_create(poster);
	lv_obj_set_size(large_art, cfg->screen_width, cfg->screen_width);
	lv_image_set_inner_align(large_art, LV_IMAGE_ALIGN_STRETCH);
	lv_obj_align(large_art, LV_ALIGN_TOP_MID, 0, cfg->top_bar_height + 72);
	poster_title = line(poster, &font_ui_28);
	poster_artist = line(poster, &font_ui_22);
	lv_obj_set_width(poster_title, lv_pct(92));
	lv_obj_set_width(poster_artist, lv_pct(92));
	lv_obj_set_style_text_color(poster_title, lv_color_white(), 0);
	lv_obj_set_style_text_color(poster_artist, lv_color_hex(0xcccccc), 0);
	lv_obj_align(poster_title, LV_ALIGN_BOTTOM_MID, 0, -65);
	lv_obj_align(poster_artist, LV_ALIGN_BOTTOM_MID, 0, -28);
	timer = lv_timer_create(refresh, 500, NULL);
	lv_timer_pause(timer);
	lv_obj_t *screens[] = {roon_screen, settings, queue_screen};
	for (int i = 0; i < 3; i++) {
		lv_obj_add_event_cb(screens[i], visibility, LV_EVENT_SCREEN_LOADED, NULL);
		lv_obj_add_event_cb(screens[i], visibility, LV_EVENT_SCREEN_UNLOADED, NULL);
	}
}
