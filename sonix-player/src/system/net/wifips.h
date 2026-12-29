#pragma once
#include <stdbool.h>

typedef enum { PS_DEFAULT, PS_DISABLED, PS_UNAVAILABLE, PS_RESTORE_FAILED } wifi_ps_t;

// Only the Wi-Fi worker calls this. Never override an unreadable setting.
wifi_ps_t wifi_ps_update(const char *iface, bool protect);
