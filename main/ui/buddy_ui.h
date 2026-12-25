#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Builds the BuddyOS bring-up & diagnostics LVGL 9 UI and starts telemetry updates.
esp_err_t buddy_ui_start(void);

#ifdef __cplusplus
}
#endif
