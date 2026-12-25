#include "buddy_confetti.h"

#include <math.h>
#include <string.h>

// Tuned at 30 FPS in the HTML prototype; per-frame values are converted to per-second.
#define CF_FPS          30.0f
#define CF_GRAVITY      (0.85f * CF_FPS * CF_FPS)  // px/s^2
#define CF_DRAG_PER_F   0.955f                     // horizontal speed kept per 30 FPS frame
#define CF_FADE_S       0.4f
#define CF_BURST2_S     1.2f
#define CF_OFFSCREEN_Y  520.0f

const uint32_t confetti_colors[CONFETTI_COLORS] = {
    0xF4F0E6, 0x98C7B3, 0xF7D9BD, 0xE09668, 0xE88574, 0xF6BC8D,
};

static float cf_rand(confetti_t *c)
{
    c->rng = c->rng * 1103515245u + 12345u;
    return (float)(c->rng >> 8) / 16777216.0f;
}

void confetti_init(confetti_t *c, uint32_t seed)
{
    memset(c, 0, sizeof(*c));
    c->rng = seed ? seed : 1u;
    c->burst2_at = -1.0f;
}

static void burst(confetti_t *c, int n)
{
    int added = 0;
    for (int i = 0; i < CONFETTI_MAX && added < n; i++) {
        confetti_piece_t *p = &c->p[i];
        if (p->alive) continue;
        float a = cf_rand(c) * 6.2832f;
        float sp = (5.0f + cf_rand(c) * 9.0f) * CF_FPS;
        p->x = c->ox;
        p->y = c->oy;
        p->vx = cosf(a) * sp * 1.25f;
        p->vy = sinf(a) * sp - 5.0f * CF_FPS;  // biased upwards
        p->spin = cf_rand(c) * 6.2832f;
        p->spin_v = (0.18f + cf_rand(c) * 0.28f) * CF_FPS;
        p->sway = cf_rand(c) * 6.2832f;
        p->sway_a = 0.5f + cf_rand(c) * 0.9f;
        p->age = 0.0f;
        p->delay = floorf(cf_rand(c) * 3.0f) / CF_FPS;
        p->life = 2.6f + cf_rand(c) * 0.6f;
        p->vterm = (4.2f + cf_rand(c) * 1.8f) * CF_FPS;
        p->w = (uint8_t)(6 + (int)(cf_rand(c) * 5.0f));
        p->h = (uint8_t)(11 + (int)(cf_rand(c) * 6.0f));
        p->col = (uint8_t)((i + added) % CONFETTI_COLORS);
        p->alive = true;
        added++;
    }
}

void confetti_start(confetti_t *c, float ox, float oy, int n, int second_n)
{
    for (int i = 0; i < CONFETTI_MAX; i++) c->p[i].alive = false;
    c->ox = ox;
    c->oy = oy;
    c->t = 0.0f;
    burst(c, n);
    c->burst2_n = (uint8_t)(second_n > 0 ? second_n : 0);
    c->burst2_at = (second_n > 0) ? CF_BURST2_S : -1.0f;
}

void confetti_stop(confetti_t *c)
{
    for (int i = 0; i < CONFETTI_MAX; i++) c->p[i].alive = false;
    c->burst2_at = -1.0f;
}

void confetti_step(confetti_t *c, float dt)
{
    c->t += dt;
    if (c->burst2_at >= 0.0f && c->t >= c->burst2_at) {
        c->burst2_at = -1.0f;
        burst(c, c->burst2_n);
    }
    float drag = powf(CF_DRAG_PER_F, dt * CF_FPS);
    for (int i = 0; i < CONFETTI_MAX; i++) {
        confetti_piece_t *p = &c->p[i];
        if (!p->alive) continue;
        if (p->delay > 0.0f) {
            p->delay -= dt;
            continue;
        }
        p->age += dt;
        p->vy = fminf(p->vy + CF_GRAVITY * dt, p->vterm);
        p->vx *= drag;
        float ramp = fminf(1.0f, p->age * 2.0f);
        p->x += p->vx * dt + sinf(p->age * 5.0f + p->sway) * p->sway_a * ramp * dt * CF_FPS;
        p->y += p->vy * dt;
        p->spin += p->spin_v * dt;
        if (p->age >= p->life || p->y > CF_OFFSCREEN_Y) p->alive = false;
    }
}

bool confetti_active(const confetti_t *c)
{
    if (c->burst2_at >= 0.0f) return true;
    for (int i = 0; i < CONFETTI_MAX; i++) {
        if (c->p[i].alive) return true;
    }
    return false;
}

void confetti_geom(const confetti_t *c, int i, confetti_geom_t *g)
{
    const confetti_piece_t *p = &c->p[i];
    memset(g, 0, sizeof(*g));
    if (!p->alive || p->delay > 0.0f) return;
    int32_t h = (int32_t)lroundf((float)p->h * fabsf(cosf(p->spin)));
    if (h < 2) h = 2;
    float fade = (p->life - p->age) / CF_FADE_S;
    if (fade > 1.0f) fade = 1.0f;
    if (fade <= 0.0f) return;
    g->w = p->w;
    g->h = h;
    g->x = (int32_t)lroundf(p->x - (float)p->w * 0.5f);
    g->y = (int32_t)lroundf(p->y - (float)h * 0.5f);
    g->col = p->col;
    g->opa = (uint8_t)lroundf(fade * 255.0f);
    g->vis = true;
}
