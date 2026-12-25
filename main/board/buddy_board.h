#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "buddy_power.h"
#include "buddy_imu.h"
#include "buddy_audio.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool display_ok;
    bool power_ok;
    bool imu_ok;
    bool audio_ok;
    int brightness_pct;
} buddy_board_caps_t;

esp_err_t buddy_board_init(void);
const buddy_board_caps_t *buddy_board_get_caps(void);
// Both brightness setters require the LVGL worker or buddy_display_lock().
esp_err_t buddy_board_set_brightness(int percent);

// Writes raw CO5300 brightness (0x51, 0..255) directly without modifying saved brightness_pct.
// Intended for zero-cost hardware fade transitions executed from the LVGL task.
esp_err_t buddy_board_set_panel_brightness_raw(uint8_t raw);

// Controls 240 MHz CPU performance boost (releases back to 40 MHz DFS when false).
void buddy_board_set_cpu_boost(bool high_perf);

// Cumulative elapsed time reported by the IDF automatic sleep exit callback
// (including entry/exit overhead), and successful explicit Night Mode sleeps.
bool buddy_board_sleep_times(int64_t *automatic_us, int64_t *night_us);

// Allows ESP-IDF automatic tickless Light Sleep (with touch + IMU GPIO wakeups).
// Should only be enabled while on battery with the AMOLED panel asleep and no audio/OTA active.
// Returns false if allow=true was skipped because touch is already active (caller should wake).
bool buddy_board_set_light_sleep_allowed(bool allow);

typedef enum {
    BUDDY_NIGHT_WAKE_TIMER = 0,
    BUDDY_NIGHT_WAKE_TOUCH,
    BUDDY_NIGHT_WAKE_IMU,
    BUDDY_NIGHT_WAKE_OTHER,
} buddy_night_wake_t;

// Enters explicit ESP32-S3 Light Sleep for up to sleep_s seconds (caller must stop Wi-Fi first
// and have the AMOLED panel asleep). Wakes on timer, touch (GPIO11 LOW), or IMU WoM (GPIO17 toggle).
buddy_night_wake_t buddy_board_night_light_sleep(uint32_t sleep_s);

// Registers an IRAM-safe ISR callback fired on touch interrupt while panel sleeps.
typedef void (*buddy_touch_wake_isr_cb_t)(void);
void buddy_board_set_touch_wake_cb(buddy_touch_wake_isr_cb_t cb);

// Enters or exits CO5300 hardware panel sleep (DISPOFF + SLPIN/DSTBON) and pauses/resumes LVGL.
// Must NOT be called while holding buddy_display_lock() or from an LVGL callback.
esp_err_t buddy_board_set_display_sleep(bool sleep);
bool buddy_board_is_display_sleeping(void);

typedef struct {
    uint32_t sleeps, wakes, errors;
} buddy_panel_stats_t;
buddy_panel_stats_t buddy_board_panel_stats(void);

// Thread-safe LVGL display lock wrappers.
// Always prefer these over bsp_display_lock(), which returns inverted bool in BSP 2.0.1.
bool buddy_display_lock(int32_t timeout_ms);
void buddy_display_unlock(void);

#ifdef __cplusplus
}
#endif
