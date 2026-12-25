#pragma once

// Pure-C "voice" for the Pebble face: short chirps (animalese-style syllables) built as
// buddy_tone clips. Mood colors them: humor raises the pitch, low energy slows and
// lowers it, and every call jitters pitch/timing a little so it never sounds canned.
// Host-rendered to WAV by tools/face_sim (voice command).

#include <stdint.h>
#include "buddy_tone.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VOICE_HOLA = 0,       // tap / picked up while awake: "bi-bu-bii"
    VOICE_GUINO,          // wink: "ti-ding"
    VOICE_AY,             // poked eye: falling "ouch"
    VOICE_RISA,           // rubbed: giggle
    VOICE_CARICIA,        // pat: warbly purr
    VOICE_MOLESTO,        // too many taps: low grumble
    VOICE_MAREO,          // shaken: wobbly sliding tone
    VOICE_SORPRESA,       // woken by a pick-up: rising "uy!"
    VOICE_SUSTO,          // startled awake: sharp squeak
    VOICE_BUENOS_DIAS,    // first wake of the morning
    VOICE_TRISTE,         // a thread failed: falling sigh
    VOICE_COUNT,
} buddy_voice_kind_t;

const char *buddy_voice_name(buddy_voice_kind_t k);

// Fills clip for kind k. humor / energy are the slow mood (0..1); rng is any state the
// caller keeps (xorshift32, never 0).
void buddy_voice_clip(buddy_voice_kind_t k, float humor, float energy, uint32_t *rng,
                      buddy_clip_t *clip);

#ifdef __cplusplus
}
#endif
