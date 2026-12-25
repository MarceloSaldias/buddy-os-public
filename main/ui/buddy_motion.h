#pragma once

// Pure-C motion classifier for the Pebble face (no ESP-IDF dependencies; host-tested in
// tools/face_sim/). Feed it accelerometer samples in g, already mapped to the screen
// frame, and it reports a gaze tilt plus discrete gestures:
//
//   screen frame: x = right, y = down (LVGL), z = out of the screen towards the viewer.
//   Samples are specific force (what an accelerometer reads): lying flat with the
//   screen up reads (0, 0, +1); standing upright on a desk reads (0, -1, 0).
//
// The classifier adapts to however the device rests (flat, on a stand, in a hand):
// tilt is measured against a slowly adapting rest orientation, so the eyes slide
// "downhill" when you tilt it and recenter after a few seconds.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MOTION_EVT_SHAKE = 1u << 0,      // shaken vigorously for ~0.5 s
    MOTION_EVT_PICKUP = 1u << 1,     // moved after resting still for a while
    MOTION_EVT_FACE_DOWN = 1u << 2,  // screen facing the table for ~1 s
    MOTION_EVT_FACE_UP = 1u << 3,    // turned back over after FACE_DOWN
} buddy_motion_evt_t;

typedef struct {
    bool init;
    float lp[3];        // gravity estimate (fast low-pass, tau 0.15 s)
    float rest[3];      // slowly adapting rest orientation (unit vector)
    float still_ref[3]; // orientation while last still (unit vector)
    float energy;       // EMA of |a - lp| in g (tau 0.5 s)
    float still_s;      // time continuously still
    float down_s;       // time continuously face down
    float up_s;         // time continuously not face down (after a FACE_DOWN)
    bool face_down;
    bool pickup_armed;  // left a long rest; a real move now counts as a pick-up
    bool shake_armed;
    float shake_cool;
    float pickup_cool;
    float tilt_x, tilt_y;  // -1..1, positive = look right / down
} buddy_motion_t;

void buddy_motion_init(buddy_motion_t *m);

// Treat the time the sensor was not sampled (wake-on-motion standby) as resting still,
// so the next movement can count as a pick-up.
void buddy_motion_assume_still(buddy_motion_t *m);

// Feeds one sample (g, screen frame) taken dt_s after the previous one.
// Returns a bitmask of buddy_motion_evt_t fired by this sample.
uint32_t buddy_motion_feed(buddy_motion_t *m, const float a[3], float dt_s);

// Gaze tilt (-1..1); zero while face down or before the first sample.
void buddy_motion_tilt(const buddy_motion_t *m, float *x, float *y);

static inline bool buddy_motion_is_face_down(const buddy_motion_t *m)
{
    return m->face_down;
}

// True while the screen is pointing downward but the ~1 s face-down latch has not
// settled yet (lets wake-on-motion verification extend past 1.2 s to catch a flip).
bool buddy_motion_is_settling_down(const buddy_motion_t *m);

#ifdef __cplusplus
}
#endif
