// Host checks for main/ui/buddy_motion.c: synthetic accelerometer scenarios sampled
// like the device does (21 Hz low-power ODR, +-4 g clip, a little noise).
// Prints one line per scenario and exits non-zero if any expectation fails.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buddy_motion.h"

#define FS_HZ 21.0f
#define DT (1.0f / FS_HZ)
#define PI_F 3.14159265f

static unsigned s_rng = 12345;
static float noise(float amp)
{
    s_rng = s_rng * 1103515245u + 12345u;
    return ((float)((s_rng >> 8) & 0xFFFF) / 65535.0f - 0.5f) * 2.0f * amp;
}

static float clip(float v)
{
    return v > 4.0f ? 4.0f : (v < -4.0f ? -4.0f : v);
}

typedef struct {
    buddy_motion_t m;
    float t;
    int shake, pickup, down, up;
    float max_tx, max_ty;
} run_t;

// Gravity specific force for a device tilted by roll (about screen y: right side down)
// and pitch (about screen x: bottom edge down), starting from a base orientation.
static void orient(const float base[3], float roll_deg, float pitch_deg, float out[3])
{
    float r = roll_deg * PI_F / 180.0f, p = pitch_deg * PI_F / 180.0f;
    // rotate base about y by roll: right side down -> gravity gains +x, f gains -x
    float x = base[0] * cosf(r) - base[2] * sinf(r);
    float z = base[0] * sinf(r) + base[2] * cosf(r);
    float y = base[1];
    // rotate about x by pitch: bottom edge down -> f gains -y
    float y2 = y * cosf(p) - z * sinf(p);
    float z2 = y * sinf(p) + z * cosf(p);
    out[0] = x;
    out[1] = y2;
    out[2] = z2;
}

static void step(run_t *r, const float f[3], const float extra[3])
{
    float a[3];
    for (int i = 0; i < 3; i++) a[i] = clip(f[i] + (extra ? extra[i] : 0.0f) + noise(0.012f));
    uint32_t e = buddy_motion_feed(&r->m, a, DT);
    if (e & MOTION_EVT_SHAKE) r->shake++;
    if (e & MOTION_EVT_PICKUP) r->pickup++;
    if (e & MOTION_EVT_FACE_DOWN) r->down++;
    if (e & MOTION_EVT_FACE_UP) r->up++;
    float tx, ty;
    buddy_motion_tilt(&r->m, &tx, &ty);
    if (fabsf(tx) > fabsf(r->max_tx)) r->max_tx = tx;
    if (fabsf(ty) > fabsf(r->max_ty)) r->max_ty = ty;
    r->t += DT;
}

static void hold(run_t *r, const float f[3], float secs)
{
    for (float t = 0; t < secs; t += DT) step(r, f, NULL);
}

static void start(run_t *r, const float f[3])
{
    memset(r, 0, sizeof(*r));
    buddy_motion_init(&r->m);
    hold(r, f, 5.0f);
}

static int s_fail = 0;
static void expect(const char *name, int ok, const run_t *r)
{
    printf("%-34s %s  shake=%d pickup=%d down=%d up=%d tilt=(%+.2f,%+.2f)\n", name,
           ok ? "ok  " : "FAIL", r->shake, r->pickup, r->down, r->up, r->max_tx, r->max_ty);
    if (!ok) s_fail++;
}

static const float FLAT[3] = {0, 0, 1};
static const float STAND[3] = {0, -1, 0};

int main(void)
{
    run_t r;

    // 1. Resting flat: nothing happens
    start(&r, FLAT);
    hold(&r, FLAT, 30.0f);
    expect("flat still 30 s", r.shake + r.pickup + r.down + r.up == 0 && fabsf(r.max_tx) < 0.05f, &r);

    // 2. Desk bumps (typing, a mug): short 0.3 g spikes
    start(&r, FLAT);
    for (int k = 0; k < 20; k++) {
        float bump[3] = {0.1f, 0.05f, 0.3f};
        step(&r, FLAT, bump);
        hold(&r, FLAT, 1.5f);
    }
    expect("desk bumps x20", r.shake + r.pickup + r.down + r.up == 0, &r);

    // 3. Tilt right side down 20 degrees: eyes look right, then relax
    start(&r, FLAT);
    float f[3];
    for (float d = 0; d <= 20.0f; d += 20.0f * DT) {
        orient(FLAT, d, 0, f);
        step(&r, f, NULL);
    }
    hold(&r, f, 1.5f);
    float tx_hold = r.m.tilt_x;
    hold(&r, f, 20.0f);
    float tx_late = r.m.tilt_x;
    printf("    tilt right: after 1.5 s %+.2f, after 20 s %+.2f\n", tx_hold, tx_late);
    expect("tilt right 20 deg", tx_hold > 0.5f && tx_late < 0.15f && r.shake == 0, &r);

    // 4. Tilt bottom edge down 15 degrees: eyes look down
    start(&r, FLAT);
    for (float d = 0; d <= 15.0f; d += 15.0f * DT) {
        orient(FLAT, 0, d, f);
        step(&r, f, NULL);
    }
    hold(&r, f, 1.0f);
    expect("tilt bottom down 15 deg", r.m.tilt_y > 0.35f && fabsf(r.m.tilt_x) < 0.1f, &r);

    // 5. Pick up from the desk: lift bump + 35 degree rotation over 1 s, then held
    start(&r, FLAT);
    for (float t = 0; t < 1.0f; t += DT) {
        orient(FLAT, 0, -35.0f * t, f);
        float lift[3] = {0, 0, (t < 0.35f) ? 0.25f : 0.0f};
        step(&r, f, lift);
    }
    for (float t = 0; t < 4.0f; t += DT) {
        float hand[3] = {0.03f * sinf(t * 7.0f), 0.02f * sinf(t * 5.0f), 0};
        step(&r, f, hand);
    }
    expect("pick up", r.pickup == 1 && r.shake == 0, &r);

    // 6. Vigorous shake 3.5 Hz, 1.5 g, 1.5 s
    start(&r, FLAT);
    for (float t = 0; t < 1.5f; t += DT) {
        float s[3] = {1.5f * sinf(2 * PI_F * 3.5f * t), 0.4f * sinf(2 * PI_F * 3.5f * t + 1.0f), 0};
        step(&r, FLAT, s);
    }
    hold(&r, FLAT, 3.0f);
    expect("shake 3.5 Hz 1.5 g", r.shake == 1, &r);

    // 7. Carried around in the hand (walking): 2 Hz 0.25 g bob, no shake
    start(&r, STAND);
    for (float t = 0; t < 10.0f; t += DT) {
        float bob[3] = {0.05f * sinf(2 * PI_F * 1.0f * t), 0.25f * sinf(2 * PI_F * 2.0f * t), 0.05f};
        step(&r, STAND, bob);
    }
    expect("walking with it", r.shake == 0 && r.down == 0, &r);

    // 8. Face down on the table, then turned back over
    start(&r, FLAT);
    for (float d = 0; d <= 180.0f; d += 180.0f * DT / 0.8f) {
        orient(FLAT, d, 0, f);
        step(&r, f, NULL);
    }
    orient(FLAT, 180.0f, 0, f);
    hold(&r, f, 3.0f);
    int downs = r.down;
    float tx_down, ty_down;
    buddy_motion_tilt(&r.m, &tx_down, &ty_down);
    for (float d = 180.0f; d >= 0; d -= 180.0f * DT / 0.8f) {
        orient(FLAT, d, 0, f);
        step(&r, f, NULL);
    }
    hold(&r, FLAT, 2.0f);
    expect("face down + back up", downs == 1 && r.down == 1 && r.up == 1 && tx_down == 0.0f, &r);

    // 9. Standing on a stand, leaned left 15 degrees: eyes look left
    start(&r, STAND);
    for (float d = 0; d <= 15.0f; d += 15.0f * DT) {
        // Lean left: gravity gains -x, so the specific force gains +x
        float rr = d * PI_F / 180.0f;
        f[0] = sinf(rr);
        f[1] = -cosf(rr);
        f[2] = 0;
        step(&r, f, NULL);
    }
    hold(&r, f, 1.0f);
    expect("stand, lean left 15 deg", r.m.tilt_x < -0.35f && r.pickup <= 1, &r);

    // 10. Wake-on-motion resume: standby gap, then a pick-up
    start(&r, FLAT);
    buddy_motion_assume_still(&r.m);
    for (float t = 0; t < 1.0f; t += DT) {
        orient(FLAT, 0, -30.0f * t, f);
        float lift[3] = {0, 0, (t < 0.3f) ? 0.3f : 0.0f};
        step(&r, f, lift);
    }
    expect("pick up after WoM standby", r.pickup == 1, &r);

    // 11. Wake-on-motion flip face-down: settling_down extends past 1.2 s and latches < 3 s
    start(&r, FLAT);
    buddy_motion_assume_still(&r.m);
    int settling_at_1_2s = 0;
    for (float t = 0; t < 3.0f && r.down == 0; t += DT) {
        float d = (t < 0.8f) ? (180.0f * t / 0.8f) : 180.0f;
        orient(FLAT, d, 0, f);
        step(&r, f, NULL);
        if (t >= 1.15f && t <= 1.25f && buddy_motion_is_settling_down(&r.m)) {
            settling_at_1_2s = 1;
        }
    }
    expect("face down after WoM standby", r.down == 1 && settling_at_1_2s == 1 && r.m.face_down, &r);

    printf("\n%s (%d failed)\n", s_fail ? "MOTION CHECK FAILED" : "motion check ok", s_fail);
    return s_fail ? 1 : 0;
}
