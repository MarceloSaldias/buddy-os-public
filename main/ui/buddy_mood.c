#include "buddy_mood.h"

#include <math.h>
#include <string.h>

#define MOOD_HUMOR_REST      0.55f
#define MOOD_AFFECTION_REST  0.50f
#define MOOD_HUMOR_TAU_S     (3.0f * 3600.0f)
#define MOOD_AFFECTION_TAU_S (24.0f * 3600.0f)

// Energy: 15 h awake on battery take it from 0.8 to ~0.3 (sleepy schedule); ~2 h of
// rest (face asleep or on USB) refill it. Night hours drain twice as fast.
#define MOOD_ENERGY_DRAIN_S  (30.0f * 3600.0f)
#define MOOD_ENERGY_REST_S   (2.0f * 3600.0f)

static inline float clamp01(float v)
{
    if (v < 0.0f) return 0.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

// Exponential approach of v towards target over dt with time constant tau.
static inline float settle(float v, float target, float dt, float tau)
{
    return target + (v - target) * expf(-dt / tau);
}

void buddy_mood_default(buddy_mood_t *m)
{
    m->energy = 0.8f;
    m->humor = MOOD_HUMOR_REST;
    m->affection = MOOD_AFFECTION_REST;
}

void buddy_mood_clamp(buddy_mood_t *m)
{
    if (!(m->energy == m->energy)) m->energy = 0.8f;  // NaN guard for corrupted NVS blobs
    if (!(m->humor == m->humor)) m->humor = MOOD_HUMOR_REST;
    if (!(m->affection == m->affection)) m->affection = MOOD_AFFECTION_REST;
    m->energy = clamp01(m->energy);
    m->humor = clamp01(m->humor);
    m->affection = clamp01(m->affection);
}

void buddy_mood_tick(buddy_mood_t *m, float dt_s, const buddy_mood_ctx_t *ctx)
{
    if (dt_s <= 0.0f) return;
    if (ctx->sleeping || ctx->charging) {
        float rate = ctx->charging && !ctx->sleeping ? 0.5f : 1.0f;
        m->energy += dt_s * rate / MOOD_ENERGY_REST_S;
    } else {
        m->energy -= dt_s * (ctx->night ? 2.0f : 1.0f) / MOOD_ENERGY_DRAIN_S;
    }
    m->humor = settle(m->humor, MOOD_HUMOR_REST, dt_s, MOOD_HUMOR_TAU_S);
    m->affection = settle(m->affection, MOOD_AFFECTION_REST, dt_s, MOOD_AFFECTION_TAU_S);
    buddy_mood_clamp(m);
}

void buddy_mood_event(buddy_mood_t *m, buddy_mood_event_t e)
{
    static const float d_humor[MOOD_EVT_COUNT] = {
        [MOOD_EVT_DONE] = 0.06f,       [MOOD_EVT_PROUD] = 0.10f,   [MOOD_EVT_ERROR] = -0.12f,
        [MOOD_EVT_PAT] = 0.05f,        [MOOD_EVT_GIGGLE] = 0.05f,  [MOOD_EVT_HELLO_TAP] = 0.01f,
        [MOOD_EVT_WINK] = 0.02f,       [MOOD_EVT_POKE] = -0.02f,   [MOOD_EVT_ANNOYED] = -0.08f,
        [MOOD_EVT_WIFI_BACK] = 0.03f,  [MOOD_EVT_LONG_OUTAGE] = -0.05f,
        [MOOD_EVT_PICKED_UP] = 0.01f,  [MOOD_EVT_SHAKEN] = -0.03f,
    };
    static const float d_affection[MOOD_EVT_COUNT] = {
        [MOOD_EVT_PAT] = 0.08f,        [MOOD_EVT_GIGGLE] = 0.04f,  [MOOD_EVT_HELLO_TAP] = 0.01f,
        [MOOD_EVT_WINK] = 0.02f,       [MOOD_EVT_POKE] = -0.02f,   [MOOD_EVT_ANNOYED] = -0.06f,
        [MOOD_EVT_PICKED_UP] = 0.02f,  [MOOD_EVT_SHAKEN] = -0.02f,
    };
    if ((unsigned)e >= MOOD_EVT_COUNT) return;
    m->humor += d_humor[e];
    m->affection += d_affection[e];
    buddy_mood_clamp(m);
}

void buddy_mood_elapsed_off(buddy_mood_t *m, float off_s)
{
    if (off_s <= 0.0f) return;
    if (off_s > 30.0f * 86400.0f) off_s = 30.0f * 86400.0f;
    buddy_mood_ctx_t rest = { .sleeping = true, .charging = false, .night = false };
    buddy_mood_tick(m, off_s, &rest);
}

float buddy_mood_diff(const buddy_mood_t *a, const buddy_mood_t *b)
{
    float d = fabsf(a->energy - b->energy);
    d = fmaxf(d, fabsf(a->humor - b->humor));
    d = fmaxf(d, fabsf(a->affection - b->affection));
    return d;
}

#ifdef ESP_PLATFORM
#include "nvs.h"

#define MOOD_NVS_NS "buddy_mood"

typedef struct {
    uint8_t version;
    float energy, humor, affection;
    int64_t saved_epoch;
} mood_blob_t;

bool buddy_mood_nvs_load(buddy_mood_t *m, int64_t *saved_epoch)
{
    nvs_handle_t h;
    if (nvs_open(MOOD_NVS_NS, NVS_READONLY, &h) != ESP_OK) return false;
    mood_blob_t b;
    size_t len = sizeof(b);
    esp_err_t err = nvs_get_blob(h, "mood", &b, &len);
    nvs_close(h);
    if (err != ESP_OK || len != sizeof(b) || b.version != 1) return false;
    m->energy = b.energy;
    m->humor = b.humor;
    m->affection = b.affection;
    buddy_mood_clamp(m);
    if (saved_epoch) *saved_epoch = b.saved_epoch;
    return true;
}

void buddy_mood_nvs_save(const buddy_mood_t *m, int64_t now_epoch)
{
    nvs_handle_t h;
    if (nvs_open(MOOD_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    mood_blob_t b = {
        .version = 1,
        .energy = m->energy,
        .humor = m->humor,
        .affection = m->affection,
        .saved_epoch = now_epoch,
    };
    if (nvs_set_blob(h, "mood", &b, sizeof(b)) == ESP_OK) {
        nvs_commit(h);
    }
    nvs_close(h);
}
#endif
