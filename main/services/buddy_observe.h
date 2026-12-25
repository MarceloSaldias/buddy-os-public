#pragma once
#include <stdbool.h>
#include <stdint.h>

// Wire bits. Changes must match tools/diag/buddy-diag.
enum {
    OBS_PRESS = 1, OBS_TILT = 2, OBS_REACTION = 4, OBS_FROZEN = 8,
    OBS_ECO = 16, OBS_OTA = 32, OBS_RECORDING = 64, OBS_NIGHT = 128,
    OBS_LONG_ON = 256, OBS_FACE_DOWN = 512, OBS_STALE_UI = 1024,
};
enum {
    WAKE_TOUCH = 1, WAKE_MOTION = 2, WAKE_T3 = 4, WAKE_POWER = 8, WAKE_OTA = 16,
};
typedef struct {
    uint32_t flags, mode, mood, idle_s, touch_s, motion_s, wake, lit_s;
    uint32_t free_kb, min_kb, recordings, wake_count, t3_events, sleep_ms;
} buddy_observation_t;

void buddy_observe_touch(void);
void buddy_observe_motion(void);
void buddy_observe_t3(void);
void buddy_observe_panel(bool off, unsigned wake);
void buddy_observe_ui(unsigned flags, unsigned mode, unsigned mood, unsigned idle_s);
void buddy_observe_sample(buddy_observation_t *out, bool off, bool battery);
