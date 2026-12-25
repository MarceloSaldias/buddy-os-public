#include "buddy_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_codec_dev.h"
#include "nvs.h"
#include "bsp/esp-bsp.h"

static const char *TAG = "buddy_audio";

#define BUDDY_AUDIO_NVS_NS        "buddy_audio"
#define BUDDY_AUDIO_NVS_NS_LEGACY "winton_audio"
#define BUDDY_AUDIO_SAMPLE_RATE  16000
#define BUDDY_AUDIO_CHANNELS     2
#define BUDDY_AUDIO_BITS         16
#define BUDDY_AUDIO_MIC_FRAMES   256

typedef struct {
    buddy_clip_t clip;
    bool voice;
    buddy_audio_render_t stream;
} play_req_t;

static esp_codec_dev_handle_t s_spk_dev = NULL;
static esp_codec_dev_handle_t s_mic_dev = NULL;
static SemaphoreHandle_t s_audio_mutex = NULL;
static bool s_ready = false;
static bool s_spk_open = false;
static bool s_mic_open = false;
static volatile bool s_playing = false;
static QueueHandle_t s_play_q = NULL;
static bool s_alerts_enabled = true;
static bool s_voice_enabled = true;
static int s_volume_pct = 75;

static const esp_codec_dev_sample_info_t s_audio_fs = {
    .sample_rate = BUDDY_AUDIO_SAMPLE_RATE,
    .channel = BUDDY_AUDIO_CHANNELS,
    .bits_per_sample = BUDDY_AUDIO_BITS,
};

static esp_err_t start_player(void);

// Dictation recorder (persistent task, created on first use)
#define BUDDY_REC_CHUNK_FRAMES   512      // 32 ms per read
static TaskHandle_t s_rec_task = NULL;
static int16_t *s_rec_buf = NULL;
static size_t s_rec_max = 0;
static volatile size_t s_rec_len = 0;
static volatile bool s_rec_active = false;
static volatile bool s_rec_stop = false;
static volatile uint8_t s_rec_level = 0;
static volatile uint32_t s_recordings;

static void load_audio_nvs(void)
{
    nvs_handle_t h;
    bool migrated = false;
    if (nvs_open(BUDDY_AUDIO_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        if (nvs_open(BUDDY_AUDIO_NVS_NS_LEGACY, NVS_READONLY, &h) != ESP_OK) {
            return;
        }
        migrated = true;
    }
    uint8_t en = 1;
    bool has_en = (nvs_get_u8(h, "alerts_en", &en) == ESP_OK);
    if (has_en) {
        s_alerts_enabled = (en != 0);
    }
    uint8_t ven = 1;
    if (nvs_get_u8(h, "voice_en", &ven) == ESP_OK) {
        s_voice_enabled = (ven != 0);
    }
    nvs_close(h);

    if (migrated && has_en) {
        nvs_handle_t hw;
        if (nvs_open(BUDDY_AUDIO_NVS_NS, NVS_READWRITE, &hw) == ESP_OK) {
            nvs_set_u8(hw, "alerts_en", en);
            nvs_commit(hw);
            nvs_close(hw);
        }
        ESP_LOGI(TAG, "Migrated audio settings from legacy NVS namespace");
    }
}

// esp_codec_dev re-enables the I2S TX channel whenever the mic opens (TX is the clock
// master in full duplex) and closing the mic only disables RX. The I2S driver holds an
// APB_FREQ_MAX PM lock per enabled channel, so a mic session used to leave TX enabled
// until the next chime: no light sleep and an 80 MHz floor in the meantime (seen in
// GET /api/pm as an active "i2s_driver" lock). A muted speaker open/close disables TX.
// Caller holds s_audio_mutex (or runs before the player task exists).
static void release_i2s_tx_locked(void)
{
    if (!s_spk_dev || s_spk_open) return;
    esp_codec_dev_sample_info_t fs = s_audio_fs;
    esp_codec_dev_set_out_mute(s_spk_dev, true);
    if (esp_codec_dev_open(s_spk_dev, &fs) == ESP_OK) {
        esp_codec_dev_close(s_spk_dev);
    }
    esp_codec_dev_set_out_mute(s_spk_dev, false);
}

static void close_mic_locked(void)
{
    esp_codec_dev_close(s_mic_dev);
    s_mic_open = false;
    release_i2s_tx_locked();
}

esp_err_t buddy_audio_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    s_audio_mutex = xSemaphoreCreateMutex();
    if (!s_audio_mutex) {
        return ESP_ERR_NO_MEM;
    }

    s_spk_dev = bsp_audio_codec_speaker_init();
    s_mic_dev = bsp_audio_codec_microphone_init();

    if (!s_spk_dev && !s_mic_dev) {
        ESP_LOGW(TAG, "Neither speaker nor microphone codec initialized");
        return ESP_FAIL;
    }

    // Ensure both codecs and BSP-enabled I2S TX/RX channels enter low-power
    // standby immediately after boot; speaker opens on-demand per chime and
    // microphone opens only while Diag -> Audio is active.
    esp_codec_dev_sample_info_t fs = s_audio_fs;
    // Mic first: opening it re-enables I2S TX, which only the speaker close below disables.
    if (s_mic_dev) {
        esp_codec_dev_set_in_gain(s_mic_dev, 24.0f);
        if (esp_codec_dev_open(s_mic_dev, &fs) == ESP_OK) {
            esp_codec_dev_close(s_mic_dev);
        }
        s_mic_open = false;
    }

    if (s_spk_dev) {
        esp_codec_dev_set_out_vol(s_spk_dev, s_volume_pct);
        s_spk_open = false;
        release_i2s_tx_locked();
    }

    load_audio_nvs();
    if (s_spk_dev && start_player() != ESP_OK) {
        ESP_LOGW(TAG, "Speaker player task not started");
    }
    s_ready = true;
    ESP_LOGI(TAG, "Audio initialized in standby (spk=%s, mic=%s, %dHz, alerts=%s, voice=%s)",
             s_spk_dev ? "OK" : "NO",
             s_mic_dev ? "OK" : "NO",
             BUDDY_AUDIO_SAMPLE_RATE,
             s_alerts_enabled ? "ON" : "OFF",
             s_voice_enabled ? "ON" : "OFF");
    return ESP_OK;
}

bool buddy_audio_is_ready(void)
{
    return s_ready;
}

esp_err_t buddy_audio_set_volume(int volume_pct)
{
    if (volume_pct < 0) volume_pct = 0;
    if (volume_pct > 100) volume_pct = 100;
    s_volume_pct = volume_pct;

    if (!s_ready || !s_spk_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_spk_open) {
        return ESP_OK; // applied automatically next time speaker opens
    }

    if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = s_spk_open ? esp_codec_dev_set_out_vol(s_spk_dev, s_volume_pct) : ESP_OK;
    xSemaphoreGive(s_audio_mutex);
    return err;
}

int buddy_audio_get_volume(void)
{
    return s_volume_pct;
}

// Plays the request plus everything queued behind it. A stream keeps going under the clips.
static void play_locked(play_req_t *req)
{
    enum { CHUNK = 256 };
    int16_t mono[CHUNK];
    int16_t stereo[CHUNK * BUDDY_AUDIO_CHANNELS];
    buddy_audio_render_t stream = NULL;
    buddy_tone_synth_t syn;
    bool have_req = true, clip_on = false;
    while (1) {
        if (!clip_on && !have_req) {
            // Idle: linger 30 ms for the next clip. Under music, only peek.
            have_req = xQueueReceive(s_play_q, req, stream ? 0 : pdMS_TO_TICKS(30)) == pdTRUE;
            if (!have_req && !stream) return;
        }
        if (have_req) {
            have_req = false;
            if (req->stream) stream = req->stream;
            clip_on = req->clip.count > 0;
            if (clip_on) buddy_tone_synth_init(&syn, &req->clip, BUDDY_AUDIO_SAMPLE_RATE, 1.0f);
        }
        int n = stream ? stream(mono, CHUNK) : 0;
        if (n <= 0) { n = 0; stream = NULL; }
        for (int i = 0; i < n; i++) stereo[i * 2] = mono[i];
        if (clip_on) {
            int k = buddy_tone_synth_next(&syn, mono, CHUNK);
            if (k <= 0) { k = 0; clip_on = false; }
            for (int i = 0; i < k; i++) {
                int v = (i < n ? stereo[i * 2] : 0) + mono[i];
                stereo[i * 2] = (int16_t)(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
            }
            if (k > n) n = k;
        }
        if (n == 0) continue;
        for (int i = 0; i < n; i++) stereo[i * 2 + 1] = stereo[i * 2];
        esp_codec_dev_write(s_spk_dev, stereo, n * BUDDY_AUDIO_CHANNELS * sizeof(int16_t));
    }
}

// One long-lived player (stack in PSRAM, so chimes no longer create a 4 KB internal-SRAM
// task each time). The speaker opens per burst of clips and closes when the queue drains.
static void player_task(void *arg)
{
    (void)arg;
    static play_req_t req;
    while (1) {
        if (xQueueReceive(s_play_q, &req, portMAX_DELAY) != pdTRUE) continue;
        s_playing = true;
        if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
            esp_codec_dev_sample_info_t fs = s_audio_fs;
            esp_codec_dev_set_out_vol(s_spk_dev, s_volume_pct);
            if (esp_codec_dev_open(s_spk_dev, &fs) == ESP_OK) {
                s_spk_open = true;
                esp_codec_dev_set_out_mute(s_spk_dev, false);
                // Brief settle time for PA_EN ramp-up before audio starts
                vTaskDelay(pdMS_TO_TICKS(20));
                play_locked(&req);

                int16_t silence[256] = {0};
                esp_codec_dev_write(s_spk_dev, silence, sizeof(silence));
                vTaskDelay(pdMS_TO_TICKS(15));
                esp_codec_dev_close(s_spk_dev);
                s_spk_open = false;
            }
            xSemaphoreGive(s_audio_mutex);
        }
        s_playing = false;
    }
}

static esp_err_t start_player(void)
{
    if (s_play_q) return ESP_OK;
    s_play_q = xQueueCreate(2, sizeof(play_req_t));
    if (!s_play_q) return ESP_ERR_NO_MEM;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(player_task, "buddy_audio", 4096, NULL, 4, NULL,
                                                    tskNO_AFFINITY, MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ok = xTaskCreate(player_task, "buddy_audio", 4096, NULL, 4, NULL);
    }
    return (ok == pdPASS) ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t buddy_audio_play_clip(const buddy_clip_t *clip, bool voice)
{
    if (!s_ready || !s_spk_dev || !s_play_q || !clip || clip->count == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (voice && (!s_voice_enabled || s_playing || uxQueueMessagesWaiting(s_play_q) > 0)) {
        return ESP_ERR_INVALID_STATE;
    }
    play_req_t req = { .clip = *clip, .voice = voice };
    return (xQueueSend(s_play_q, &req, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t buddy_audio_play_stream(buddy_audio_render_t render)
{
    if (!s_ready || !s_spk_dev || !s_play_q || !render) return ESP_ERR_INVALID_STATE;
    play_req_t req = { .stream = render };
    return (xQueueSend(s_play_q, &req, 0) == pdTRUE) ? ESP_OK : ESP_ERR_TIMEOUT;
}

bool buddy_audio_is_busy(void)
{
    return s_playing || (s_play_q && uxQueueMessagesWaiting(s_play_q) > 0);
}

static esp_err_t play_notes(const uint16_t *freqs, const uint16_t *ms, int n)
{
    buddy_clip_t c = {0};
    for (int i = 0; i < n; i++) {
        buddy_clip_add(&c, freqs[i], freqs[i], ms[i], 100, BUDDY_WAVE_SINE, 0);
    }
    return buddy_audio_play_clip(&c, false);
}

esp_err_t buddy_audio_play_chime(void)
{
    // Pleasant BuddyOS boot/test chord: C5 -> G5
    static const uint16_t f[] = { 523, 784 }, d[] = { 110, 180 };
    return play_notes(f, d, 2);
}

esp_err_t buddy_audio_play_question_chime(void)
{
    if (!s_alerts_enabled) return ESP_OK;
    // Warm inquisitive rising interval: E5 -> B5
    static const uint16_t f[] = { 659, 988 }, d[] = { 95, 165 };
    return play_notes(f, d, 2);
}

esp_err_t buddy_audio_play_done_chime(void)
{
    if (!s_alerts_enabled) return ESP_OK;
    // Joyful crisp celebration arpeggio: C5 -> E5 -> G5 -> C6
    static const uint16_t f[] = { 523, 659, 784, 1047 }, d[] = { 75, 75, 80, 175 };
    return play_notes(f, d, 4);
}

void buddy_audio_set_voice_enabled(bool enabled)
{
    s_voice_enabled = enabled;
    nvs_handle_t h;
    if (nvs_open(BUDDY_AUDIO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "voice_en", enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool buddy_audio_get_voice_enabled(void)
{
    return s_voice_enabled;
}

void buddy_audio_set_alerts_enabled(bool enabled)
{
    s_alerts_enabled = enabled;
    nvs_handle_t h;
    if (nvs_open(BUDDY_AUDIO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "alerts_en", enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool buddy_audio_get_alerts_enabled(void)
{
    return s_alerts_enabled;
}

esp_err_t buddy_audio_set_mic_enabled(bool enabled)
{
    if (!s_ready || !s_mic_dev) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = ESP_OK;
    if (enabled && !s_mic_open) {
        esp_codec_dev_sample_info_t fs = s_audio_fs;
        esp_codec_dev_set_in_gain(s_mic_dev, 24.0f);
        err = esp_codec_dev_open(s_mic_dev, &fs);
        if (err == ESP_OK) {
            s_mic_open = true;
        }
    } else if (!enabled && s_mic_open && !s_rec_active) {
        close_mic_locked();
    }
    xSemaphoreGive(s_audio_mutex);
    return err;
}

esp_err_t buddy_audio_sample_mic(buddy_mic_levels_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (!s_ready || !s_mic_dev) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(30)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_mic_open) {
        xSemaphoreGive(s_audio_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    int16_t buf[BUDDY_AUDIO_MIC_FRAMES * BUDDY_AUDIO_CHANNELS];
    esp_err_t err = esp_codec_dev_read(s_mic_dev, buf, sizeof(buf));
    xSemaphoreGive(s_audio_mutex);
    if (err != ESP_OK) {
        return err;
    }

    double sum_l = 0.0, sum_r = 0.0;
    int16_t peak = 0;
    for (int i = 0; i < BUDDY_AUDIO_MIC_FRAMES; i++) {
        int16_t l = buf[i * 2];
        int16_t r = buf[i * 2 + 1];
        sum_l += (double)l * (double)l;
        sum_r += (double)r * (double)r;
        int16_t al = (l < 0) ? (int16_t)(-l) : l;
        int16_t ar = (r < 0) ? (int16_t)(-r) : r;
        if (al > peak) peak = al;
        if (ar > peak) peak = ar;
    }

    float rms_l = sqrtf((float)(sum_l / BUDDY_AUDIO_MIC_FRAMES));
    float rms_r = sqrtf((float)(sum_r / BUDDY_AUDIO_MIC_FRAMES));

    // Scale RMS logarithmically-ish into 0..100 for responsive visual meter
    int pct_l = (int)((rms_l / 3500.0f) * 100.0f);
    int pct_r = (int)((rms_r / 3500.0f) * 100.0f);
    if (pct_l > 100) pct_l = 100;
    if (pct_r > 100) pct_r = 100;

    out->left_pct = (uint8_t)pct_l;
    out->right_pct = (uint8_t)pct_r;
    out->peak_raw = peak;
    return ESP_OK;
}

// ---------------- Dictation recorder ----------------

static void rec_task(void *arg)
{
    (void)arg;
    int16_t *chunk = heap_caps_malloc(BUDDY_REC_CHUNK_FRAMES * BUDDY_AUDIO_CHANNELS * sizeof(int16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    while (1) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_rec_active) continue;
        if (!chunk) {
            s_rec_active = false;
            continue;
        }
        int errors = 0;
        while (!s_rec_stop && s_rec_len < s_rec_max) {
            if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(200)) != pdTRUE) continue;
            esp_err_t err = s_mic_open ? esp_codec_dev_read(s_mic_dev, chunk,
                                                            BUDDY_REC_CHUNK_FRAMES * BUDDY_AUDIO_CHANNELS * sizeof(int16_t))
                                       : ESP_ERR_INVALID_STATE;
            xSemaphoreGive(s_audio_mutex);
            if (err != ESP_OK) {
                if (++errors > 10) break;
                vTaskDelay(pdMS_TO_TICKS(10));
                continue;
            }
            errors = 0;
            size_t room = s_rec_max - s_rec_len;
            size_t n = BUDDY_REC_CHUNK_FRAMES < room ? BUDDY_REC_CHUNK_FRAMES : room;
            double sum = 0.0;
            int16_t *dst = s_rec_buf + s_rec_len;
            for (size_t i = 0; i < n; i++) {
                int32_t m = ((int32_t)chunk[i * 2] + (int32_t)chunk[i * 2 + 1]) / 2;
                dst[i] = (int16_t)m;
                sum += (double)m * (double)m;
            }
            s_rec_len += n;
            int pct = (int)((sqrtf((float)(sum / (double)n)) / 3500.0f) * 100.0f);
            s_rec_level = (uint8_t)(pct > 100 ? 100 : pct);
        }
        s_rec_level = 0;
        if (xSemaphoreTake(s_audio_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
            if (s_mic_open) {
                close_mic_locked();  // Diag reopens it on its next tick if it wants it
            }
            xSemaphoreGive(s_audio_mutex);
        }
        if (s_rec_len > 0) s_recordings++;
        ESP_LOGI(TAG, "Dictation recorded %u samples (%.1f s)", (unsigned)s_rec_len,
                 (double)s_rec_len / BUDDY_AUDIO_SAMPLE_RATE);
        s_rec_active = false;
    }
}

esp_err_t buddy_audio_record_start(int16_t *buf, size_t max_samples)
{
    if (!buf || max_samples == 0) return ESP_ERR_INVALID_ARG;
    if (!s_ready || !s_mic_dev) return ESP_ERR_INVALID_STATE;
    if (s_rec_active) return ESP_ERR_INVALID_STATE;
    if (!s_rec_task &&
        xTaskCreatePinnedToCoreWithCaps(rec_task, "buddy_rec", 4096, NULL, 4, &s_rec_task, 1,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_rec_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    s_rec_buf = buf;
    s_rec_max = max_samples;
    s_rec_len = 0;
    s_rec_level = 0;
    s_rec_stop = false;
    s_rec_active = true;  // before opening: the telemetry task's mic-off calls are ignored from now
    esp_err_t err = buddy_audio_set_mic_enabled(true);
    if (err != ESP_OK) {
        s_rec_active = false;
        return err;
    }
    xTaskNotifyGive(s_rec_task);
    return ESP_OK;
}

void buddy_audio_record_stop(void)
{
    s_rec_stop = true;
}

uint32_t buddy_audio_recordings(void)
{
    return s_recordings;
}

bool buddy_audio_is_recording(void)
{
    return s_rec_active;
}

size_t buddy_audio_record_samples(void)
{
    return s_rec_len;
}

uint8_t buddy_audio_record_level(void)
{
    return s_rec_level;
}
