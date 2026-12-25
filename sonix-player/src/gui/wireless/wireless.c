#include "src/gui/wireless/roon.h"
#include "wireless.h"

#include "lvgl/lvgl.h"

#include "src/gui/wireless/airplay.h"
#include "src/gui/bluetooth/btsettings.h"
#include "src/gui/wireless/dlna.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/wireless/sonixlink.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/gui/wireless/wifitransfer.h"

lv_obj_t *wireless_screen;

static void show_scroll_hint(lv_event_t *e) {
	gridpage_hint_scroll(lv_event_get_user_data(e));
}

static void update_arrow(lv_event_t *e) {
	lv_obj_t *grid = lv_event_get_target(e);
	lv_obj_t *icon = lv_event_get_user_data(e);
	lv_image_set_src(icon, lv_obj_get_scroll_bottom(grid) > 0 ? &icon_chevron_down : &icon_chevron_up);
}

static void scroll_grid(lv_event_t *e) {
	lv_obj_t *grid = lv_event_get_user_data(e);
	int remaining = lv_obj_get_scroll_bottom(grid);
	lv_obj_scroll_to_y(grid, remaining > 0 ? lv_obj_get_scroll_top(grid) + remaining : 0, LV_ANIM_ON);
}

void wireless_init(gui_config_t *cfg) {
	const grid_entry_t entries[] = {
		{"wi_fi", &icon_menu_wifi_settings, &wifisettings_screen, NULL},
		{"bluetooth", &icon_menu_bluetooth, &btsettings_screen, NULL},
		{"airplay", &icon_menu_airplay, &airplay_screen, NULL},
		{"transfer", &icon_menu_wifi_transfer, &wifitransfer_screen, NULL},
		{"sonixlink", &icon_menu_sonixlink, &sonixlink_screen, NULL},
		{"dlna", &icon_menu_dlna, &dlna_screen, NULL},
		{"Roon", &icon_menu_streaming, &roon_screen, NULL},
	};

	bool roon = roon_supported();
	int count = sizeof(entries) / sizeof(entries[0]);
	lv_obj_t *grid = gridpage_build(wireless_screen, cfg, entries, roon ? count : count - 1, 2, 3, true);

	settingsrow_title(wireless_screen, cfg, "wireless");
	if (!roon) return;

	// Keep the original three rows. Let taller artwork and wrapped captions
	// expand their row instead of clipping either end of the tile.
	for (int i = 0; i < count; i++) {
		lv_obj_t *tile = lv_obj_get_child(grid, i);
		lv_obj_set_style_min_height(tile, lv_obj_get_style_height(tile, LV_PART_MAIN), 0);
		lv_obj_set_height(tile, LV_SIZE_CONTENT);
	}
	lv_obj_set_width(lv_obj_get_child(grid, count - 1), lv_pct(100));
	gridpage_set_scrolling(grid);
	lv_obj_add_event_cb(wireless_screen, show_scroll_hint, LV_EVENT_SCREEN_LOADED, grid);

	lv_obj_t *button = lv_button_create(wireless_screen);
	lv_obj_set_size(button, 56, 56);
	lv_obj_align(button, LV_ALIGN_TOP_RIGHT, -cfg->padding, cfg->top_bar_height + cfg->padding);
	lv_obj_add_style(button, &theme_style_card, 0);
	lv_obj_add_style(button, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(button, LV_RADIUS_CIRCLE, 0);
	lv_obj_add_event_cb(button, scroll_grid, LV_EVENT_CLICKED, grid);
	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, &icon_chevron_down);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(grid, update_arrow, LV_EVENT_SCROLL, icon);
}
