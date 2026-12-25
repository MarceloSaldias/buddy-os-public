#pragma once

// Pure-C confetti model for the "thread finished" celebration (no LVGL), so the same
// physics runs on the device (buddy_ui_pebble.c) and on a PC (tools/face_sim).
//
// "Estallido" style: pieces burst out of a point (the done check above the eyes), fall
// with gravity and air drag, sway sideways and flip (the flip is drawn by shrinking the
// piece's height, so LVGL never has to rotate anything).

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CONFETTI_MAX     48
#define CONFETTI_COLORS  6

// Pebble palette: porcelain, sage, peach, warm orange, coral, amber
extern const uint32_t confetti_colors[CONFETTI_COLORS];

typedef struct {
    float x, y, vx, vy;
    float spin, spin_v;      // flip phase (rad) and speed (rad/s)
    float sway, sway_a;      // sideways sway phase and amplitude (px per frame at 30 FPS)
    float age, delay, life;  // seconds
    float vterm;             // terminal fall speed (px/s)
    uint8_t w, h, col;
    bool alive;
} confetti_piece_t;

typedef struct {
    confetti_piece_t p[CONFETTI_MAX];
    uint32_t rng;
    float t;
    float burst2_at;         // >= 0: a second burst is scheduled at this time
    float ox, oy;
    uint8_t burst2_n;
} confetti_t;

// What to draw for one slot: integer box, palette index and opacity (0..255).
typedef struct {
    int32_t x, y, w, h;
    uint8_t col;
    uint8_t opa;
    bool vis;
} confetti_geom_t;

void confetti_init(confetti_t *c, uint32_t seed);

// Starts a celebration from (ox, oy): n pieces now and, if second_n > 0, another
// second_n pieces 1.2 s later (the "proud" double burst). Clears any pieces in flight.
void confetti_start(confetti_t *c, float ox, float oy, int n, int second_n);

// Advances the simulation by dt seconds.
void confetti_step(confetti_t *c, float dt);

// True while any piece is visible or a burst is still pending.
bool confetti_active(const confetti_t *c);

// Stops everything right away (e.g. the screen goes to sleep).
void confetti_stop(confetti_t *c);

void confetti_geom(const confetti_t *c, int i, confetti_geom_t *g);

#ifdef __cplusplus
}
#endif
