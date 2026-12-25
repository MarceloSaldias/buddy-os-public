#include "buddy_observe.h"
#include "buddy_audio.h"
#include "buddy_board.h"
#include "buddy_osvaldo.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

// Only copy scalar state under this lock. No LVGL or peripheral calls on
// the sampler, and no new timers or network requests in sleep.
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static buddy_observation_t state;
static uint32_t last_touch, last_motion, last_ui, lit_since;

static uint32_t seconds(void)
{
    return esp_timer_get_time() / 1000000LL;
}

void buddy_observe_touch(void)
{
    uint32_t now = seconds();
    portENTER_CRITICAL(&lock);
    last_touch = now;
    portEXIT_CRITICAL(&lock);
}

void buddy_observe_motion(void)
{
    uint32_t now = seconds();
    portENTER_CRITICAL(&lock);
    last_motion = now;
    portEXIT_CRITICAL(&lock);
}

void buddy_observe_t3(void)
{
    portENTER_CRITICAL(&lock);
    state.t3_events++;
    portEXIT_CRITICAL(&lock);
}

void buddy_observe_panel(bool off, unsigned wake)
{
    uint32_t now = seconds();
    portENTER_CRITICAL(&lock);
    lit_since = now;
    if (!off) {
        state.wake_count++;
        state.wake = wake;
        if (wake & WAKE_TOUCH) last_touch = now;
        if (wake & WAKE_MOTION) last_motion = now;
    }
    portEXIT_CRITICAL(&lock);
}

void buddy_observe_ui(unsigned flags, unsigned mode, unsigned mood, unsigned idle_s)
{
    uint32_t now = seconds();
    portENTER_CRITICAL(&lock);
    last_ui = now;
    state.flags = flags;
    state.mode = mode;
    state.mood = mood;
    state.idle_s = idle_s;
    portEXIT_CRITICAL(&lock);
}

void buddy_observe_sample(buddy_observation_t *out, bool off, bool battery)
{
    portENTER_CRITICAL(&lock);
    uint32_t now = seconds();
    *out = state;
    out->lit_s = off ? 0 : now - lit_since;
    out->touch_s = now - last_touch;
    out->motion_s = now - last_motion;
    if (!off && now - last_ui > 10) out->flags |= OBS_STALE_UI;
    portEXIT_CRITICAL(&lock);
    if (battery && out->lit_s >= 600 && out->touch_s >= 600 && out->motion_s >= 600)
        out->flags |= OBS_LONG_ON;
    if (buddy_audio_is_recording()) out->flags |= OBS_RECORDING;
#if CONFIG_BUDDY_PLUGIN_T3
    if (buddy_osvaldo_is_paused()) out->flags |= OBS_NIGHT;
#endif
    out->recordings = buddy_audio_recordings();
    int64_t automatic, night;
    out->sleep_ms = buddy_board_sleep_times(&automatic, &night)
                        ? (uint32_t)((automatic + night) / 1000) : UINT32_MAX;
    out->free_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024;
    out->min_kb = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024;
}
