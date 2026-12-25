#pragma once

// Slow-moving "mood" of the Pebble face (hours/days), separate from the moment-to-moment
// expression. Pure C so it can be tested on the host; buddy_mood_nvs_* persist it on the
// device (compiled only with ESP_PLATFORM).
//
//   energy    0..1  drains while awake (faster at night), recovers asleep or charging
//   humor     0..1  nudged by good/bad events, drifts back to neutral over ~3 h
//   affection 0..1  nudged by how it is touched, drifts back to neutral over ~1 day

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float energy;
    float humor;
    float affection;
} buddy_mood_t;

typedef enum {
    MOOD_EVT_DONE = 0,
    MOOD_EVT_PROUD,        // long run finished
    MOOD_EVT_ERROR,        // a run failed / was interrupted
    MOOD_EVT_PAT,          // long press
    MOOD_EVT_GIGGLE,       // rubbed
    MOOD_EVT_HELLO_TAP,    // plain tap
    MOOD_EVT_WINK,         // double tap
    MOOD_EVT_POKE,         // tap on an eye
    MOOD_EVT_ANNOYED,      // too many taps
    MOOD_EVT_WIFI_BACK,
    MOOD_EVT_LONG_OUTAGE,
    MOOD_EVT_PICKED_UP,    // lifted from the desk
    MOOD_EVT_SHAKEN,       // shaken (dizzy)
    MOOD_EVT_COUNT,
} buddy_mood_event_t;

typedef struct {
    bool sleeping;   // face asleep / display off
    bool charging;   // on USB power
    bool night;      // local 23:00-07:00
} buddy_mood_ctx_t;

void buddy_mood_default(buddy_mood_t *m);
void buddy_mood_clamp(buddy_mood_t *m);
// Advances the slow drift by dt_s seconds.
void buddy_mood_tick(buddy_mood_t *m, float dt_s, const buddy_mood_ctx_t *ctx);
void buddy_mood_event(buddy_mood_t *m, buddy_mood_event_t e);
// Catch-up for time spent powered off (treated as rest, no charging, not night).
void buddy_mood_elapsed_off(buddy_mood_t *m, float off_s);
// Largest absolute difference between two moods (to decide when to persist).
float buddy_mood_diff(const buddy_mood_t *a, const buddy_mood_t *b);

#ifdef ESP_PLATFORM
// NVS namespace "buddy_mood". Load returns false (and leaves *m untouched) if nothing saved.
// saved_epoch is the wall-clock time of the save (0 if unknown).
bool buddy_mood_nvs_load(buddy_mood_t *m, int64_t *saved_epoch);
void buddy_mood_nvs_save(const buddy_mood_t *m, int64_t now_epoch);
#endif

#ifdef __cplusplus
}
#endif
