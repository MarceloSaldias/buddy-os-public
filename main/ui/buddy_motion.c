#include "buddy_motion.h"

#include <math.h>
#include <string.h>

#define MOTION_LP_TAU_S       0.15f   // gravity estimate
#define MOTION_ENERGY_TAU_S   0.5f    // shake / movement energy
#define MOTION_REST_TAU_S     8.0f    // how fast a new tilt becomes "normal"
#define MOTION_STILL_E        0.04f   // g: below this it is resting
#define MOTION_PICKUP_REST_S  2.5f    // rest needed before a move counts as a pick-up
#define MOTION_PICKUP_DEG     15.0f   // orientation change that confirms a pick-up
#define MOTION_PICKUP_E       0.12f   // or this much movement energy
#define MOTION_PICKUP_COOL_S  6.0f
#define MOTION_SHAKE_E        0.40f   // g of sustained high-pass energy
#define MOTION_SHAKE_REARM_E  0.2f
#define MOTION_SHAKE_COOL_S   3.0f
#define MOTION_DOWN_Z         -0.75f  // screen normal pointing at the floor
#define MOTION_UP_Z           -0.45f
#define MOTION_DOWN_S         1.0f
#define MOTION_UP_S           0.25f
#define MOTION_DOWN_MAX_E     0.2f
#define MOTION_TILT_DEAD      0.04f   // ~2.5 degrees
#define MOTION_TILT_GAIN      3.0f    // ~20 degrees for a full gaze

static inline float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float alpha(float dt, float tau)
{
    return 1.0f - expf(-dt / tau);
}

static bool unit(const float v[3], float out[3])
{
    float n = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (n < 0.3f) return false;
    for (int i = 0; i < 3; i++) out[i] = v[i] / n;
    return true;
}

static float dead(float v)
{
    float a = fabsf(v) - MOTION_TILT_DEAD;
    if (a <= 0.0f) return 0.0f;
    return (v < 0.0f) ? -a : a;
}

void buddy_motion_init(buddy_motion_t *m)
{
    memset(m, 0, sizeof(*m));
    m->shake_armed = true;
}

void buddy_motion_assume_still(buddy_motion_t *m)
{
    if (!m->init) return;
    m->energy = 0.0f;
    if (m->still_s < MOTION_PICKUP_REST_S) m->still_s = MOTION_PICKUP_REST_S;
    m->pickup_armed = false;
}

uint32_t buddy_motion_feed(buddy_motion_t *m, const float a[3], float dt_s)
{
    uint32_t evt = 0;
    float dt = clampf(dt_s, 0.001f, 0.2f);

    if (!m->init) {
        for (int i = 0; i < 3; i++) m->lp[i] = a[i];
        if (!unit(a, m->rest)) {
            m->rest[0] = 0.0f;
            m->rest[1] = 0.0f;
            m->rest[2] = 1.0f;
        }
        memcpy(m->still_ref, m->rest, sizeof(m->rest));
        m->init = true;
        return 0;
    }

    float k = alpha(dt, MOTION_LP_TAU_S);
    float hp2 = 0.0f;
    for (int i = 0; i < 3; i++) {
        m->lp[i] += (a[i] - m->lp[i]) * k;
        float h = a[i] - m->lp[i];
        hp2 += h * h;
    }
    m->energy += (sqrtf(hp2) - m->energy) * alpha(dt, MOTION_ENERGY_TAU_S);

    float u[3];
    bool have_u = unit(m->lp, u);
    if (have_u) {
        float kr = alpha(dt, MOTION_REST_TAU_S);
        float r[3];
        for (int i = 0; i < 3; i++) r[i] = m->rest[i] + (u[i] - m->rest[i]) * kr;
        if (!unit(r, m->rest)) memcpy(m->rest, u, sizeof(u));
    }

    m->shake_cool = fmaxf(0.0f, m->shake_cool - dt);
    m->pickup_cool = fmaxf(0.0f, m->pickup_cool - dt);

    // Shake: sustained high-pass energy; re-arms once it calms down
    if (m->energy < MOTION_SHAKE_REARM_E) m->shake_armed = true;
    if (m->shake_armed && m->shake_cool <= 0.0f && m->energy > MOTION_SHAKE_E) {
        evt |= MOTION_EVT_SHAKE;
        m->shake_armed = false;
        m->shake_cool = MOTION_SHAKE_COOL_S;
    }

    // Pick-up: after a long rest, a real orientation change or a clear movement
    bool still = m->energy < MOTION_STILL_E;
    if (still) {
        if (m->pickup_armed && m->still_s > 1.0f) m->pickup_armed = false;
        m->still_s += dt;
        if (have_u && m->still_s > 0.5f) memcpy(m->still_ref, u, sizeof(u));
    } else {
        if (m->still_s >= MOTION_PICKUP_REST_S) m->pickup_armed = true;
        m->still_s = 0.0f;
    }
    if (m->pickup_armed && have_u) {
        float dot = u[0] * m->still_ref[0] + u[1] * m->still_ref[1] + u[2] * m->still_ref[2];
        float deg = acosf(clampf(dot, -1.0f, 1.0f)) * 57.2957795f;
        if (deg > MOTION_PICKUP_DEG || m->energy > MOTION_PICKUP_E) {
            m->pickup_armed = false;
            if (m->pickup_cool <= 0.0f) {
                evt |= MOTION_EVT_PICKUP;
                m->pickup_cool = MOTION_PICKUP_COOL_S;
            }
        }
    }

    // Face down / back up
    if (have_u) {
        if (!m->face_down) {
            bool down = u[2] < MOTION_DOWN_Z && m->energy < MOTION_DOWN_MAX_E;
            m->down_s = down ? m->down_s + dt : 0.0f;
            if (m->down_s >= MOTION_DOWN_S) {
                m->face_down = true;
                m->up_s = 0.0f;
                evt |= MOTION_EVT_FACE_DOWN;
            }
        } else {
            m->up_s = (u[2] > MOTION_UP_Z) ? m->up_s + dt : 0.0f;
            if (m->up_s >= MOTION_UP_S) {
                m->face_down = false;
                m->down_s = 0.0f;
                evt |= MOTION_EVT_FACE_UP;
            }
        }

        // Gaze slides "downhill": opposite to the change of specific force in the
        // screen plane, relative to the slowly adapting rest orientation.
        m->tilt_x = clampf(-dead(u[0] - m->rest[0]) * MOTION_TILT_GAIN, -1.0f, 1.0f);
        m->tilt_y = clampf(-dead(u[1] - m->rest[1]) * MOTION_TILT_GAIN, -1.0f, 1.0f);
    }
    return evt;
}

void buddy_motion_tilt(const buddy_motion_t *m, float *x, float *y)
{
    if (!m->init || m->face_down) {
        *x = 0.0f;
        *y = 0.0f;
        return;
    }
    *x = m->tilt_x;
    *y = m->tilt_y;
}

bool buddy_motion_is_settling_down(const buddy_motion_t *m)
{
    if (!m->init || m->face_down) return false;
    if (m->down_s > 0.0f) return true;
    float u[3];
    return unit(m->lp, u) && u[2] < MOTION_DOWN_Z;
}
