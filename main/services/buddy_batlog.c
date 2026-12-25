#include "buddy_batlog.h"
#include "buddy_crash.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "buddy_board.h"
#include "buddy_osvaldo.h"
#include "buddy_power.h"
#include "buddy_tailscale.h"
#include "buddy_wifi.h"

static const char *TAG = "buddy_batlog";

#define BATLOG_RATE_WINDOW_S   3600   // fit drain over the last hour on battery
#define BATLOG_RATE_MIN_SPAN_S 900    // need at least 15 min of data for an estimate
#define BATLOG_LOG_EVERY       10     // serial log line every N samples (~5 min)

static SemaphoreHandle_t s_lock = NULL;
static buddy_batlog_sample_t *s_ring = NULL;
static uint32_t s_next_seq = 0;      // seq of the next sample to be written
static uint32_t s_count = 0;         // valid samples in ring (<= capacity)
static uint32_t s_upload_from = 0;   // first seq not yet acknowledged by osvaldo
static bool s_last_upload_ok = false;
static uint32_t s_gen = 0;
static uint32_t s_urgent_until;
static bool s_long_on;
static uint32_t s_boot_id = 0;

static volatile uint8_t s_view = BUDDY_BATLOG_VIEW_PEBBLE;
static volatile bool s_screen_dim = false;

static bool s_session_active = false;
static uint32_t s_session_start_s = 0;
static int s_session_start_pct = -1;

static inline uint32_t oldest_seq_locked(void)
{
    return s_next_seq - s_count;
}

static inline const buddy_batlog_sample_t *sample_at_locked(uint32_t seq)
{
    return &s_ring[seq % BUDDY_BATLOG_CAPACITY];
}

static inline bool sample_on_battery(const buddy_batlog_sample_t *s)
{
    return (s->flags & BUDDY_BATLOG_F_BATTERY) && !(s->flags & BUDDY_BATLOG_F_VBUS);
}

void buddy_batlog_set_view(buddy_batlog_view_t view)
{
    s_view = (uint8_t)view;
}

void buddy_batlog_set_screen_dim(bool dimmed)
{
    s_screen_dim = dimmed;
}

static void take_sample(buddy_batlog_sample_t *out)
{
    memset(out, 0, sizeof(*out));
    out->uptime_s = (uint32_t)(esp_timer_get_time() / 1000000LL);
    out->pct = -1;

    buddy_power_status_t pwr = {0};
    if (buddy_power_is_ready() && buddy_power_read(&pwr) == ESP_OK) {
        out->vbat_mv = pwr.vbat_mv;
        out->vsys_mv = pwr.vsys_mv;
        out->pct = (int8_t)pwr.battery_percent;
        if (pwr.vbus_in) out->flags |= BUDDY_BATLOG_F_VBUS;
        if (pwr.charging) out->flags |= BUDDY_BATLOG_F_CHARGING;
        if (pwr.battery_connected) out->flags |= BUDDY_BATLOG_F_BATTERY;
    }

    bool panel_off = buddy_board_is_display_sleeping();
    if (panel_off) {
        out->bri = 0;
        out->flags |= BUDDY_BATLOG_F_SCREEN_OFF;
    } else {
        const buddy_board_caps_t *caps = buddy_board_get_caps();
        int bri = caps ? caps->brightness_pct : 0;
        out->bri = (uint8_t)(bri < 0 ? 0 : (bri > 100 ? 100 : bri));
    }

    if (s_screen_dim) out->flags |= BUDDY_BATLOG_F_SCREEN_DIM;
    out->view = s_view;

    buddy_wifi_status_t wst = {0};
    buddy_wifi_get_status(&wst);
    if (wst.state == BUDDY_WIFI_CONNECTED) {
        out->flags |= BUDDY_BATLOG_F_WIFI;
        out->rssi = wst.rssi;
    }

    buddy_ts_status_t tst = {0};
    buddy_tailscale_get_status(&tst);
    if (tst.state == BUDDY_TS_CONNECTED) out->flags |= BUDDY_BATLOG_F_TAILSCALE;

    if (buddy_osvaldo_is_busy()) out->flags |= BUDDY_BATLOG_F_OSV_BUSY;
    buddy_observe_sample(&out->obs, panel_off, sample_on_battery(out));
}

static void store_sample_locked(buddy_batlog_sample_t *s)
{
    s->seq = s_next_seq;
    buddy_crash_remember(s);
    s_ring[s_next_seq % BUDDY_BATLOG_CAPACITY] = *s;
    s_next_seq++;
    bool long_on = (s->obs.flags & OBS_LONG_ON) != 0;
    if (long_on && !s_long_on) s_urgent_until = s_next_seq;
    s_long_on = long_on;
    if (s_count < BUDDY_BATLOG_CAPACITY) s_count++;
    s_gen++;

    bool on_batt = sample_on_battery(s);
    if (on_batt && !s_session_active) {
        s_session_active = true;
        s_session_start_s = s->uptime_s;
        s_session_start_pct = s->pct;
    } else if (!on_batt && s_session_active) {
        s_session_active = false;
    }
}

void buddy_batlog_sample_now(void)
{
    if (!s_lock || !s_ring) return;
    buddy_batlog_sample_t s;
    take_sample(&s);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    store_sample_locked(&s);
    xSemaphoreGive(s_lock);
}

static void batlog_task(void *arg)
{
    (void)arg;
    uint32_t n = 0;
    while (1) {
        buddy_batlog_sample_t s;
        take_sample(&s);

        xSemaphoreTake(s_lock, portMAX_DELAY);
        store_sample_locked(&s);
        xSemaphoreGive(s_lock);

        if ((n++ % BATLOG_LOG_EVERY) == 0) {
            buddy_batlog_summary_t sum;
            buddy_batlog_get_summary(&sum);
            if (sum.rate_valid) {
                ESP_LOGI(TAG, "bat %d%% %umV %s bri=%u%% | %.2f %%/h, ~%.1f h left | pending=%lu",
                         s.pct, (unsigned)s.vbat_mv, sum.on_battery ? "BATT" : "USB", (unsigned)s.bri,
                         sum.rate_pct_h, sum.remaining_h, (unsigned long)sum.pending_upload);
            } else {
                ESP_LOGI(TAG, "bat %d%% %umV %s bri=%u%% | rate n/a | pending=%lu",
                         s.pct, (unsigned)s.vbat_mv, sum.on_battery ? "BATT" : "USB", (unsigned)s.bri,
                         (unsigned long)sum.pending_upload);
            }
        }

        vTaskDelay(pdMS_TO_TICKS(BUDDY_BATLOG_PERIOD_S * 1000));
    }
}

uint32_t buddy_batlog_boot_id(void)
{
    return s_boot_id;
}

esp_err_t buddy_batlog_init(void)
{
    if (s_lock) return ESP_OK;

    s_ring = heap_caps_calloc(BUDDY_BATLOG_CAPACITY, sizeof(buddy_batlog_sample_t),
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_ring) {
        ESP_LOGE(TAG, "Failed to allocate battery ring (%u bytes)",
                 (unsigned)(BUDDY_BATLOG_CAPACITY * sizeof(buddy_batlog_sample_t)));
        return ESP_ERR_NO_MEM;
    }

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        heap_caps_free(s_ring);
        s_ring = NULL;
        return ESP_ERR_NO_MEM;
    }

    s_boot_id = esp_random();
    buddy_crash_init(s_boot_id);

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(batlog_task, "buddy_batlog", 4096, NULL, 2, NULL, 0,
                                                    MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(batlog_task, "buddy_batlog", 4096, NULL, 2, NULL, 0);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start battery logger task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Battery logger started (every %d s, %d samples, boot_id=%08lx)",
             BUDDY_BATLOG_PERIOD_S, BUDDY_BATLOG_CAPACITY, (unsigned long)s_boot_id);
    return ESP_OK;
}

static uint32_t pending_locked(void)
{
    uint32_t from = s_upload_from;
    uint32_t oldest = oldest_seq_locked();
    if (from < oldest) from = oldest;
    return s_next_seq - from;
}

bool buddy_batlog_urgent(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool urgent = s_upload_from < s_urgent_until;
    xSemaphoreGive(s_lock);
    return urgent;
}

uint32_t buddy_batlog_pending_count(void)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t p = pending_locked();
    xSemaphoreGive(s_lock);
    return p;
}

void buddy_batlog_get_summary(buddy_batlog_summary_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->remaining_h = -1.0f;
    if (!s_lock) return;

    xSemaphoreTake(s_lock, portMAX_DELAY);

    out->samples = s_count;
    out->gen = s_gen;
    out->pending_upload = pending_locked();
    out->last_upload_ok = s_last_upload_ok;

    if (s_count == 0) {
        xSemaphoreGive(s_lock);
        return;
    }

    out->valid = true;
    out->last = *sample_at_locked(s_next_seq - 1);
    out->on_battery = sample_on_battery(&out->last);

    if (out->on_battery && s_session_active) {
        out->session_s = out->last.uptime_s - s_session_start_s;
        if (s_session_start_pct >= 0 && out->last.pct >= 0) {
            out->session_drop_pct = s_session_start_pct - out->last.pct;
        }

        // Least-squares fit of pct(t) and vbat(t) over the recent on-battery window
        uint32_t t_end = out->last.uptime_s;
        uint32_t t_min = (t_end > BATLOG_RATE_WINDOW_S) ? (t_end - BATLOG_RATE_WINDOW_S) : 0;
        if (t_min < s_session_start_s) t_min = s_session_start_s;

        double n = 0, sx = 0, sxx = 0, sp = 0, sxp = 0, sv = 0, sxv = 0;
        uint32_t t_first = t_end;
        for (uint32_t seq = s_next_seq; seq-- > oldest_seq_locked();) {
            const buddy_batlog_sample_t *s = sample_at_locked(seq);
            if (s->uptime_s < t_min || s->uptime_s > t_end || !sample_on_battery(s) || s->pct < 0) break;
            double x = (double)(s->uptime_s - t_min) / 3600.0;
            n += 1;
            sx += x;
            sxx += x * x;
            sp += s->pct;
            sxp += x * s->pct;
            sv += s->vbat_mv;
            sxv += x * s->vbat_mv;
            t_first = s->uptime_s;
        }

        double den = n * sxx - sx * sx;
        if (n >= 3 && (t_end - t_first) >= BATLOG_RATE_MIN_SPAN_S && den > 1e-9) {
            double slope_p = (n * sxp - sx * sp) / den;  // %/h (negative when draining)
            double slope_v = (n * sxv - sx * sv) / den;  // mV/h
            out->rate_valid = true;
            out->rate_pct_h = (float)(-slope_p);
            out->rate_mv_h = (float)(-slope_v);
            if (out->rate_pct_h > 0.05f && out->last.pct >= 0) {
                out->remaining_h = (float)out->last.pct / out->rate_pct_h;
            }
        }
    }

    xSemaphoreGive(s_lock);
}

size_t buddy_batlog_get_pct_series(int8_t *out, size_t max_points, uint32_t window_s)
{
    if (!out || max_points == 0 || !s_lock) return 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_count == 0) {
        xSemaphoreGive(s_lock);
        return 0;
    }

    uint32_t window_samples = window_s / BUDDY_BATLOG_PERIOD_S;
    if (window_samples == 0) window_samples = 1;
    if (window_samples > s_count) window_samples = s_count;
    uint32_t first = s_next_seq - window_samples;

    size_t points = (window_samples < max_points) ? window_samples : max_points;
    for (size_t i = 0; i < points; i++) {
        // Evenly map point i onto the window (last point = newest sample)
        uint32_t off = (points == 1) ? (window_samples - 1)
                                     : (uint32_t)(((uint64_t)i * (window_samples - 1)) / (points - 1));
        out[i] = sample_at_locked(first + off)->pct;
    }
    xSemaphoreGive(s_lock);
    return points;
}

size_t buddy_batlog_build_upload(char *buf, size_t buf_size, size_t max_samples, uint32_t *out_last_seq)
{
    if (!buf || buf_size < 256 || !s_lock) return 0;

    const esp_app_desc_t *app = esp_app_get_description();
    uint32_t now_s = (uint32_t)(esp_timer_get_time() / 1000000LL);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t from = s_upload_from;
    uint32_t oldest = oldest_seq_locked();
    if (from < oldest) from = oldest;
    if (from >= s_next_seq) {
        xSemaphoreGive(s_lock);
        return 0;
    }

    int len = snprintf(buf, buf_size,
                       "{\"dev\":\"minivaldo\",\"boot\":\"%08lx\",\"fw\":\"%s\",\"rst\":%d,\"up\":%lu,"
                       "\"period\":%d,",
                       (unsigned long)s_boot_id, app ? app->version : "?", (int)esp_reset_reason(),
                       (unsigned long)now_s, BUDDY_BATLOG_PERIOD_S);
    if (len <= 0 || (size_t)len >= buf_size) {
        xSemaphoreGive(s_lock);
        return 0;
    }

    size_t used = (size_t)len;
    if (buf_size - used < 16) {
        xSemaphoreGive(s_lock);
        return 0;
    }
    if (s_upload_from == 0) used += buddy_crash_json(buf + used, buf_size - used);
    used += snprintf(buf + used, buf_size - used, "\"s\":[");
    size_t added = 0;
    uint32_t last_seq = 0;
    for (uint32_t seq = from; seq < s_next_seq && added < max_samples; seq++) {
        const buddy_batlog_sample_t *s = sample_at_locked(seq);
        // [seq, uptime_s, pct, vbat_mv, vsys_mv, bri, rssi, flags, view]
        const buddy_observation_t *d = &s->obs;
        int w = snprintf(buf + used, buf_size - used, "%s[%lu,%lu,%d,%u,%u,%u,%d,%u,%u,"
                         "%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu]",
                         added ? "," : "", (unsigned long)s->seq, (unsigned long)s->uptime_s, (int)s->pct,
                         (unsigned)s->vbat_mv, (unsigned)s->vsys_mv, (unsigned)s->bri, (int)s->rssi,
                         (unsigned)s->flags, (unsigned)s->view,
                         (unsigned long)d->flags, (unsigned long)d->mode, (unsigned long)d->mood,
                         (unsigned long)d->idle_s, (unsigned long)d->touch_s, (unsigned long)d->motion_s,
                         (unsigned long)d->wake, (unsigned long)d->lit_s, (unsigned long)d->free_kb,
                         (unsigned long)d->min_kb, (unsigned long)d->recordings,
                         (unsigned long)d->wake_count, (unsigned long)d->t3_events,
                         (unsigned long)d->sleep_ms);
        if (w <= 0 || used + (size_t)w + 3 >= buf_size) break; // keep room for "]}"
        used += (size_t)w;
        added++;
        last_seq = s->seq;
    }
    xSemaphoreGive(s_lock);

    if (added == 0) return 0;
    used += (size_t)snprintf(buf + used, buf_size - used, "]}");
    if (out_last_seq) *out_last_seq = last_seq;
    return used;
}

void buddy_batlog_ack_upload(uint32_t last_seq, bool ok)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_last_upload_ok = ok;
    if (ok && last_seq + 1 > s_upload_from) {
        s_upload_from = last_seq + 1;
    }
    xSemaphoreGive(s_lock);
}
