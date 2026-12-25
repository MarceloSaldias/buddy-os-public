#pragma once

// Pure-C tone synthesizer shared by the speaker driver (buddy_audio.c) and the host
// harness (tools/face_sim renders the same clips to WAV). No ESP-IDF dependencies.
//
// A clip is a short list of tones. Each tone glides f0 -> f1 (Hz; f0 = 0 is a silent
// gap), with an optional vibrato and its own level, and gets a tiny attack/release so
// consecutive tones never click.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BUDDY_TONE_MAX 12

typedef enum {
    BUDDY_WAVE_SINE = 0,
    BUDDY_WAVE_SOFT,      // sine + a little 2nd harmonic: rounder "voice" on a tiny speaker
    BUDDY_WAVE_TRI,
} buddy_wave_t;

typedef struct {
    uint16_t f0, f1;      // start / end frequency in Hz (f0 = 0: silence)
    uint16_t ms;          // duration
    uint8_t level;        // 0..100, relative to full chime amplitude
    uint8_t wave;         // buddy_wave_t
    uint8_t vib;          // vibrato depth in tenths of a semitone (0 = none), 7 Hz
} buddy_tone_t;

typedef struct {
    buddy_tone_t tones[BUDDY_TONE_MAX];
    uint8_t count;
} buddy_clip_t;

typedef struct {
    const buddy_clip_t *clip;
    uint32_t rate;        // samples per second
    uint8_t idx;          // current tone
    uint32_t pos;         // sample within the current tone
    float phase;          // oscillator phase (radians), continuous across tones
    float gain;           // master gain 0..1
} buddy_tone_synth_t;

void buddy_tone_synth_init(buddy_tone_synth_t *s, const buddy_clip_t *clip, uint32_t rate, float gain);
// Renders up to max_frames mono samples. Returns frames written; 0 when the clip ended.
int buddy_tone_synth_next(buddy_tone_synth_t *s, int16_t *out, int max_frames);
uint32_t buddy_clip_duration_ms(const buddy_clip_t *clip);

// Appends a tone; returns false when the clip is full.
bool buddy_clip_add(buddy_clip_t *clip, uint16_t f0, uint16_t f1, uint16_t ms, uint8_t level,
                    buddy_wave_t wave, uint8_t vib);

#ifdef __cplusplus
}
#endif
