#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "buddy_tone.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t left_pct;   // 0..100 normalized RMS/peak meter
    uint8_t right_pct;  // 0..100 normalized RMS/peak meter
    int16_t peak_raw;
} buddy_mic_levels_t;

esp_err_t buddy_audio_init(void);
bool buddy_audio_is_ready(void);
esp_err_t buddy_audio_set_volume(int volume_pct);
int buddy_audio_get_volume(void);

// Plays short non-blocking chimes on the ES8311 speaker.
esp_err_t buddy_audio_play_chime(void);
esp_err_t buddy_audio_play_question_chime(void);
esp_err_t buddy_audio_play_done_chime(void);

// Queues a tone clip (buddy_tone.h) on the speaker player task; returns immediately.
// voice = true marks Pebble "voice" chirps: dropped when the voice is turned off or when
// anything is already playing/queued, so they never delay or overlap an alert chime.
esp_err_t buddy_audio_play_clip(const buddy_clip_t *clip, bool voice);
// Background music: the player task pulls 16 kHz mono frames from `render` until it returns
// 0. Clips queued meanwhile are mixed on top. `render` runs on the player task, so it must be
// cheap and only touch memory that outlives the stream.
typedef int (*buddy_audio_render_t)(int16_t *mono, int max_frames);
esp_err_t buddy_audio_play_stream(buddy_audio_render_t render);

bool buddy_audio_is_busy(void);

// Persistent switch for Pebble's tone voice (NVS "voice_en", default true).
void buddy_audio_set_voice_enabled(bool enabled);
bool buddy_audio_get_voice_enabled(void);

// Persistent switch for automatic alert sounds (saved in NVS, default true).
void buddy_audio_set_alerts_enabled(bool enabled);
bool buddy_audio_get_alerts_enabled(void);

// Enables or powers down the ES7210 dual-mic ADC on demand (safe to call repeatedly).
esp_err_t buddy_audio_set_mic_enabled(bool enabled);

// Captures one short frame from the ES7210 dual-mic array and computes levels.
esp_err_t buddy_audio_sample_mic(buddy_mic_levels_t *out);

// Dictation: records 16 kHz mono int16 (both mics averaged) into buf (caller-owned, PSRAM is
// fine) on a background task until buddy_audio_record_stop() or max_samples. Opens the mic
// itself and keeps it open while recording (buddy_audio_set_mic_enabled(false) is ignored).
esp_err_t buddy_audio_record_start(int16_t *buf, size_t max_samples);
void buddy_audio_record_stop(void);          // non-blocking; poll buddy_audio_is_recording()
bool buddy_audio_is_recording(void);
uint32_t buddy_audio_recordings(void);
size_t buddy_audio_record_samples(void);     // samples captured so far
uint8_t buddy_audio_record_level(void);      // 0..100 meter of the latest chunk

#ifdef __cplusplus
}
#endif
