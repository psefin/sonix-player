#pragma once
#include "src/gui/nowplaying/cover.h"
#include "src/gui/shell/gui.h"

extern lv_obj_t *roon_screen;
void roon_page_init(gui_config_t *cfg);
bool roon_supported(void);

// Borrowed for an immediate copy on the UI thread.
const cover_image_t *roon_card_cover(unsigned *revision);
