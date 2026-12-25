#include "buddy_voice.h"

#include <math.h>
#include <string.h>

static const char *const s_names[VOICE_COUNT] = {
    "hola", "guino", "ay", "risa", "caricia", "molesto", "mareo", "sorpresa", "susto",
    "buenos_dias", "triste",
};

const char *buddy_voice_name(buddy_voice_kind_t k)
{
    return ((unsigned)k < VOICE_COUNT) ? s_names[k] : "?";
}

static float rnd(uint32_t *s)
{
    uint32_t x = *s ? *s : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *s = x;
    return (float)(x >> 8) / 16777216.0f;  // 0..1
}

typedef struct {
    buddy_clip_t *clip;
    float pitch;   // frequency multiplier
    float tempo;   // duration multiplier (>1 = slower)
    uint32_t *rng;
} vctx_t;

// Adds one tone with mood pitch/tempo and a +-3% pitch, +-10% length jitter.
static void tone(vctx_t *v, float f0, float f1, float ms, int level, buddy_wave_t w, int vib)
{
    float j = 1.0f + (rnd(v->rng) - 0.5f) * 0.06f;
    float d = ms * v->tempo * (1.0f + (rnd(v->rng) - 0.5f) * 0.2f);
    uint16_t a = (f0 > 0.0f) ? (uint16_t)fminf(f0 * v->pitch * j, 3000.0f) : 0;
    uint16_t b = (f0 > 0.0f) ? (uint16_t)fminf(f1 * v->pitch * j, 3000.0f) : 0;
    buddy_clip_add(v->clip, a, b, (uint16_t)fmaxf(d, 12.0f), (uint8_t)level, w, (uint8_t)vib);
}

static void gap(vctx_t *v, float ms)
{
    tone(v, 0.0f, 0.0f, ms, 0, BUDDY_WAVE_SINE, 0);
}

void buddy_voice_clip(buddy_voice_kind_t k, float humor, float energy, uint32_t *rng,
                      buddy_clip_t *clip)
{
    memset(clip, 0, sizeof(*clip));
    // Happy: up to ~+9% pitch; glum: down. Tired: slower (up to 1.3x) and a bit lower.
    float tired = fmaxf(0.0f, 0.5f - energy) / 0.5f;
    vctx_t v = {
        .clip = clip,
        .pitch = (1.0f + 0.18f * (humor - 0.55f)) * (1.0f - 0.06f * tired),
        .tempo = 1.0f + 0.3f * tired,
        .rng = rng,
    };
    const int L = 55;  // voice sits below the alert chimes (100)

    switch (k) {
    case VOICE_HOLA: {
        // 2-3 babbled syllables, the last one lifts
        int syl = 2 + (rnd(rng) < 0.5f ? 1 : 0);
        float f = 880.0f;
        for (int i = 0; i < syl; i++) {
            float up = (i == syl - 1) ? 1.25f : 1.0f + (rnd(rng) - 0.3f) * 0.25f;
            tone(&v, f, f * up, (i == syl - 1) ? 95.0f : 65.0f, L, BUDDY_WAVE_SOFT, 0);
            if (i < syl - 1) gap(&v, 28.0f);
            f *= 1.06f + rnd(rng) * 0.08f;
        }
        break;
    }
    case VOICE_GUINO:
        tone(&v, 1047.0f, 1047.0f, 50.0f, L, BUDDY_WAVE_SINE, 0);
        gap(&v, 35.0f);
        tone(&v, 1568.0f, 1760.0f, 90.0f, L, BUDDY_WAVE_SINE, 0);
        break;
    case VOICE_AY:
        tone(&v, 1320.0f, 700.0f, 170.0f, L + 5, BUDDY_WAVE_SOFT, 0);
        break;
    case VOICE_RISA: {
        int n = 4 + (rnd(rng) < 0.5f ? 1 : 0);
        for (int i = 0; i < n; i++) {
            float f = (i % 2 == 0) ? 1175.0f : 1047.0f;
            f *= 1.0f + 0.03f * (float)i;
            tone(&v, f, f * 1.04f, 42.0f, L - 5, BUDDY_WAVE_SOFT, 0);
            if (i < n - 1) gap(&v, 34.0f);
        }
        break;
    }
    case VOICE_CARICIA:
        tone(&v, 620.0f, 680.0f, 320.0f, L - 10, BUDDY_WAVE_SOFT, 6);
        tone(&v, 700.0f, 600.0f, 260.0f, L - 15, BUDDY_WAVE_SOFT, 6);
        break;
    case VOICE_MOLESTO:
        tone(&v, 540.0f, 480.0f, 120.0f, L, BUDDY_WAVE_TRI, 2);
        gap(&v, 30.0f);
        tone(&v, 520.0f, 430.0f, 210.0f, L, BUDDY_WAVE_TRI, 2);
        break;
    case VOICE_MAREO:
        tone(&v, 950.0f, 600.0f, 650.0f, L - 5, BUDDY_WAVE_SOFT, 30);
        tone(&v, 640.0f, 760.0f, 280.0f, L - 10, BUDDY_WAVE_SOFT, 18);
        break;
    case VOICE_SORPRESA:
        tone(&v, 700.0f, 1400.0f, 120.0f, L, BUDDY_WAVE_SOFT, 0);
        tone(&v, 1400.0f, 1450.0f, 50.0f, L, BUDDY_WAVE_SOFT, 0);
        break;
    case VOICE_SUSTO:
        tone(&v, 1500.0f, 1900.0f, 60.0f, L + 5, BUDDY_WAVE_SINE, 0);
        gap(&v, 20.0f);
        tone(&v, 1800.0f, 1800.0f, 50.0f, L, BUDDY_WAVE_SINE, 0);
        break;
    case VOICE_BUENOS_DIAS:
        tone(&v, 784.0f, 784.0f, 90.0f, L, BUDDY_WAVE_SOFT, 0);
        gap(&v, 20.0f);
        tone(&v, 988.0f, 988.0f, 90.0f, L, BUDDY_WAVE_SOFT, 0);
        gap(&v, 20.0f);
        tone(&v, 1175.0f, 1320.0f, 180.0f, L, BUDDY_WAVE_SOFT, 0);
        break;
    case VOICE_TRISTE:
        tone(&v, 880.0f, 830.0f, 200.0f, L - 5, BUDDY_WAVE_SOFT, 0);
        gap(&v, 40.0f);
        tone(&v, 740.0f, 620.0f, 360.0f, L - 10, BUDDY_WAVE_SOFT, 3);
        break;
    default:
        break;
    }
}
