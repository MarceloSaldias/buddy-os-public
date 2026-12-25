#include "buddy_msg_sound.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "buddy_adpcm.h"
#include "buddy_audio.h"

#define SOUND_RATE        16000
#define SOUND_MAX_SAMPLES (SOUND_RATE * 6)
#define SOUND_FADE        256
#define SOUND_START_US    (1500 * 1000)   // speaker busy (dictation) or request dropped

// The player task reads this copy, so messages can be unloaded while a sound is still ending.
// Allocated on the first message with sound and kept: at most 48 KB of PSRAM.
static uint8_t *s_buf;
static SemaphoreHandle_t s_lock;
static uint32_t s_samples, s_pos;
static buddy_adpcm_t s_dec;
static int s_fade;                 // samples left of the fade-out, 0 = not stopping
static bool s_on;
static int64_t s_asked_us;

static int sound_render(int16_t *out, int max_frames)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = 0;
    while (s_on && n < max_frames) {
        if (s_pos >= s_samples) { s_on = false; break; }
        const uint8_t b = s_buf[s_pos / 2];
        int v = buddy_adpcm_decode(&s_dec, (s_pos & 1) ? (b >> 4) : (b & 15));
        s_pos++;
        if (s_fade > 0) {
            v = v * s_fade / SOUND_FADE;
            if (--s_fade == 0) s_on = false;
        }
        out[n++] = (int16_t)v;
    }
    xSemaphoreGive(s_lock);
    return n;
}

bool buddy_msg_sound_play(const uint8_t *adpcm, uint32_t samples)
{
    if (!adpcm || samples == 0) return false;
    if (samples > SOUND_MAX_SAMPLES) samples = SOUND_MAX_SAMPLES;
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (!s_buf) s_buf = heap_caps_malloc(SOUND_MAX_SAMPLES / 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_lock || !s_buf) return false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    memcpy(s_buf, adpcm, (samples + 1) / 2);
    s_samples = samples;
    s_pos = 0;
    s_fade = 0;
    s_dec = (buddy_adpcm_t){ 0 };
    s_asked_us = esp_timer_get_time();
    s_on = true;
    xSemaphoreGive(s_lock);

    if (buddy_audio_play_stream(sound_render) != ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_on = false;
        xSemaphoreGive(s_lock);
        return false;
    }
    return true;
}

void buddy_msg_sound_stop(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_on && s_pos == 0) s_on = false;
    else if (s_on && s_fade == 0) s_fade = SOUND_FADE;
    xSemaphoreGive(s_lock);
}

int32_t buddy_msg_sound_pos_ms(void)
{
    if (!s_lock) return -1;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_on && s_pos == 0 && esp_timer_get_time() - s_asked_us > SOUND_START_US) s_on = false;
    const int32_t ms = (s_on && s_fade == 0) ? (int32_t)(s_pos / (SOUND_RATE / 1000)) : -1;
    xSemaphoreGive(s_lock);
    return ms;
}
