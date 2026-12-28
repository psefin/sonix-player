#ifndef WEBDAVPAGE_H
#define WEBDAVPAGE_H
#include "src/gui/shell/gui.h"
void webdav_search(gui_config_t *cfg, const char *query);
void webdav_init(void);
void webdav_albums(gui_config_t *cfg);
void webdav_open(gui_config_t *cfg, bool settings);
#endif
