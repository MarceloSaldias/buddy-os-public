#include "buddy_tone.h"

#include <math.h>
#include <string.h>

#define TONE_FULL_AMP   9000.0f   // same peak as the original chimes
#define TONE_ATTACK_MS  6.0f
#define TONE_RELEASE_MS 18.0f
#define TONE_VIB_HZ     7.0f
#define TWO_PI          6.28318530718f

void buddy_tone_synth_init(buddy_tone_synth_t *s, const buddy_clip_t *clip, uint32_t rate, float gain)
{
    memset(s, 0, sizeof(*s));
    s->clip = clip;
    s->rate = rate ? rate : 16000;
    s->gain = gain;
}

static float wave_sample(uint8_t wave, float ph)
{
    switch (wave) {
    case BUDDY_WAVE_SOFT:
        return 0.82f * sinf(ph) + 0.18f * sinf(2.0f * ph);
    case BUDDY_WAVE_TRI: {
        float x = ph / TWO_PI;  // 0..1
        x -= floorf(x);
        return (x < 0.5f) ? (4.0f * x - 1.0f) : (3.0f - 4.0f * x);
    }
    case BUDDY_WAVE_SINE:
    default:
        return sinf(ph);
    }
}

int buddy_tone_synth_next(buddy_tone_synth_t *s, int16_t *out, int max_frames)
{
    int n = 0;
    while (n < max_frames && s->clip && s->idx < s->clip->count) {
        const buddy_tone_t *t = &s->clip->tones[s->idx];
        uint32_t len = (uint32_t)t->ms * s->rate / 1000u;
        if (len == 0 || s->pos >= len) {
            s->idx++;
            s->pos = 0;
            continue;
        }
        float u = (float)s->pos / (float)len;
        float v = 0.0f;
        if (t->f0 > 0) {
            float f1 = t->f1 ? (float)t->f1 : (float)t->f0;
            float f = (float)t->f0 + (f1 - (float)t->f0) * u;
            if (t->vib) {
                float tsec = (float)s->pos / (float)s->rate;
                f *= powf(2.0f, ((float)t->vib / 120.0f) * sinf(TWO_PI * TONE_VIB_HZ * tsec));
            }
            s->phase += TWO_PI * f / (float)s->rate;
            if (s->phase > TWO_PI) s->phase -= TWO_PI;

            float ms_in = (float)s->pos * 1000.0f / (float)s->rate;
            float ms_left = (float)(len - s->pos) * 1000.0f / (float)s->rate;
            float env = 1.0f;
            if (ms_in < TONE_ATTACK_MS) env = ms_in / TONE_ATTACK_MS;
            float rel = (float)t->ms < 3.0f * TONE_RELEASE_MS ? (float)t->ms / 3.0f : TONE_RELEASE_MS;
            if (ms_left < rel) env = fminf(env, ms_left / rel);
            v = wave_sample(t->wave, s->phase) * env * ((float)t->level / 100.0f);
        }
        out[n++] = (int16_t)(v * TONE_FULL_AMP * s->gain);
        s->pos++;
    }
    return n;
}

uint32_t buddy_clip_duration_ms(const buddy_clip_t *clip)
{
    uint32_t ms = 0;
    for (int i = 0; i < clip->count; i++) ms += clip->tones[i].ms;
    return ms;
}

bool buddy_clip_add(buddy_clip_t *clip, uint16_t f0, uint16_t f1, uint16_t ms, uint8_t level,
                    buddy_wave_t wave, uint8_t vib)
{
    if (clip->count >= BUDDY_TONE_MAX) return false;
    buddy_tone_t *t = &clip->tones[clip->count++];
    t->f0 = f0;
    t->f1 = f1;
    t->ms = ms;
    t->level = level;
    t->wave = (uint8_t)wave;
    t->vib = vib;
    return true;
}
