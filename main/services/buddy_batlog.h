#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "buddy_observe.h"

#ifdef __cplusplus
extern "C" {
#endif

// Battery history logger.
//
// The AXP2101 has no battery current sensor, so consumption is inferred from how fast
// the fuel-gauge percentage and VBAT fall over time. Every BUDDY_BATLOG_PERIOD_S the
// logger stores one sample (battery + the context that drives consumption: brightness,
// screen view, Wi-Fi, Tailscale) in a PSRAM ring buffer. The ring feeds the on-device
// Diag -> Bat page and is uploaded in batches to osvaldo (POST /api/battery).

#define BUDDY_BATLOG_PERIOD_S     30
#define BUDDY_BATLOG_CAPACITY     2880   // 24 h at 30 s

// Sample flags
#define BUDDY_BATLOG_F_VBUS       (1U << 0)  // USB power present
#define BUDDY_BATLOG_F_CHARGING   (1U << 1)
#define BUDDY_BATLOG_F_BATTERY    (1U << 2)  // battery detected
#define BUDDY_BATLOG_F_SCREEN_DIM (1U << 3)  // Pebble auto-sleep (dimmed, 4 FPS)
#define BUDDY_BATLOG_F_WIFI       (1U << 4)  // Wi-Fi associated
#define BUDDY_BATLOG_F_TAILSCALE  (1U << 5)  // Tailscale connected
#define BUDDY_BATLOG_F_OSV_BUSY   (1U << 6)  // osvaldo has running/waiting threads (fast polling)
#define BUDDY_BATLOG_F_SCREEN_OFF (1U << 7)  // CO5300 AMOLED panel in hardware sleep (DISPOFF+SLPIN)

// UI views (what is on screen drives AMOLED power)
typedef enum {
    BUDDY_BATLOG_VIEW_PEBBLE = 0,
    BUDDY_BATLOG_VIEW_SETTINGS = 1,
    BUDDY_BATLOG_VIEW_DIAG = 2,
    BUDDY_BATLOG_VIEW_DIAG_FPS = 3,
} buddy_batlog_view_t;

typedef struct {
    uint32_t seq;
    uint32_t uptime_s;
    uint16_t vbat_mv;
    uint16_t vsys_mv;
    int8_t pct;        // -1 when no battery
    uint8_t bri;       // AMOLED brightness % actually applied
    int8_t rssi;       // dBm, 0 when not associated
    uint8_t flags;     // BUDDY_BATLOG_F_*
    uint8_t view;      // buddy_batlog_view_t
    buddy_observation_t obs;
} buddy_batlog_sample_t;

bool buddy_batlog_urgent(void);

typedef struct {
    bool valid;               // at least one sample
    bool on_battery;          // battery present and no USB power
    uint32_t samples;         // samples currently in the ring
    uint32_t gen;             // increments on every new sample
    buddy_batlog_sample_t last;

    // Current discharge session (since USB was unplugged / boot on battery)
    uint32_t session_s;       // seconds on battery
    int session_drop_pct;     // % lost since session start

    // Drain estimate (linear fit over the last BUDDY_BATLOG_RATE_WINDOW_S on battery)
    bool rate_valid;
    float rate_pct_h;         // % per hour (positive = draining)
    float rate_mv_h;          // mV per hour (positive = draining)
    float remaining_h;        // estimated hours to 0 %, -1 if unknown

    // Upload state
    uint32_t pending_upload;
    bool last_upload_ok;
} buddy_batlog_summary_t;

esp_err_t buddy_batlog_init(void);
uint32_t buddy_batlog_boot_id(void);

// Captures one sample immediately (used during Night Mode timer wakes where vTaskDelay is paused).
void buddy_batlog_sample_now(void);

// UI context hooks (cheap, callable from any task / LVGL callback)
void buddy_batlog_set_view(buddy_batlog_view_t view);
void buddy_batlog_set_screen_dim(bool dimmed);

void buddy_batlog_get_summary(buddy_batlog_summary_t *out);

// Copies up to max_points battery-percentage points covering the last window_s seconds
// (oldest first, evenly downsampled). Returns the number of points written.
size_t buddy_batlog_get_pct_series(int8_t *out, size_t max_points, uint32_t window_s);

// Upload helpers used by the osvaldo network task.
// Builds a JSON batch of not-yet-acknowledged samples into buf. Returns body length
// (0 when nothing pending) and the last sequence number contained in the batch.
size_t buddy_batlog_build_upload(char *buf, size_t buf_size, size_t max_samples, uint32_t *out_last_seq);
void buddy_batlog_ack_upload(uint32_t last_seq, bool ok);
uint32_t buddy_batlog_pending_count(void);

#ifdef __cplusplus
}
#endif
