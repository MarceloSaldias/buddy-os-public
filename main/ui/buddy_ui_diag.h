#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"
#include "buddy_board.h"

#ifdef __cplusplus
extern "C" {
#endif

// Set the actual LVGL refresh budget and track it for timing measurements.
void buddy_ui_set_refresh_period(uint32_t period_ms);

// Builds the Diagnostics suite (2x3 tile launcher + big-font detail screens) inside parent.
void buddy_ui_diag_build(lv_obj_t *parent, lv_event_cb_t on_back);

// Called when entering/leaving the Diag view (pauses/resumes FPS timer and resets to menu).
void buddy_ui_diag_set_visible(bool visible);

// Returns true when Diag is visible and the IMU detail page is open.
bool buddy_ui_diag_needs_imu(void);

// Returns true when Diag is visible and the Audio detail page is open.
bool buddy_ui_diag_needs_mic(void);

// Returns true when Diag is visible and the FPS benchmark page is open.
bool buddy_ui_diag_is_fps_active(void);

// Updates telemetry widgets inside Diag (must be called under buddy_display_lock).
void buddy_ui_diag_update_sys(const buddy_power_status_t *pwr, bool pwr_ok,
                               size_t free_int_kb, size_t free_psram_kb);
void buddy_ui_diag_update_battery(void);
void buddy_ui_diag_update_imu(const buddy_imu_data_t *imu);
void buddy_ui_diag_update_mic(const buddy_mic_levels_t *mic);

#ifdef __cplusplus
}
#endif
