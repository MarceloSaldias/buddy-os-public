#pragma once

#include <stdbool.h>
#include <stdint.h>

// The 180 s deadline includes the first 60 s at full brightness. Questions keep
// their own dim-only policy. Touch, motion and new events reset Pebble's idle age.
#define PEBBLE_WORK_DIM_S 60.0f
#define PEBBLE_WORK_OFF_S 180.0f

static inline bool buddy_work_off_due(bool working, bool on_battery, bool dimmed,
                                      bool pressed, float idle_s)
{
    return working && on_battery && dimmed && !pressed && idle_s >= PEBBLE_WORK_OFF_S;
}

// Remember only work already visible when the panel went dark. Decreasing
// counts re-arm the next start. A network outage isn't evidence of a run ending.
static inline bool buddy_work_wakes_panel(uint16_t *seen, bool reachable, uint16_t running,
                                           uint16_t waiting, bool new_event)
{
    if (!reachable) return false;
    if (running < *seen) *seen = running;
    return new_event || waiting > 0 || running > *seen;
}
