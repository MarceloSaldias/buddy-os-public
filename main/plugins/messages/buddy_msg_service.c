#include "buddy_msg_service.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_pm.h"
#include "esp_spiffs.h"
#include "esp_timer.h"
#include "nvs.h"
#include "buddy_audio.h"
#include "buddy_board.h"
#include "buddy_tailscale.h"
#include "buddy_tone.h"
#include "buddy_ota.h"
#include "buddy_wifi.h"

static const char *TAG = "buddy_msg";

#define MSG_NVS_NS            "buddy_msg"
#define MSG_SPIFFS_BASE       "/storage"
#define MSG_SPIFFS_PART       "storage"
#define MSG_CACHE_MAX_FILES   5
#define MSG_MAX_BMJ_BYTES     (768 * 1024)
#define MSG_POLL_BUF_SIZE     3072
#define MSG_LIST_BUF_SIZE     8192
#define MSG_IO_IDLE_CLOSE_US  (45 * 1000000LL)

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_poll_task = NULL;
static TaskHandle_t s_io_task = NULL;
static bool s_spiffs_ready = false;

static EXT_RAM_BSS_ATTR buddy_msg_status_t s_status;
static EXT_RAM_BSS_ATTR char s_token[BUDDY_MSG_TOKEN_MAX];
static EXT_RAM_BSS_ATTR char s_last_sig[48];
static uint32_t s_last_alert_id = 0;

static buddy_msg_item_t *s_items = NULL; // PSRAM array[BUDDY_MSG_MAX_ITEMS]
static size_t s_item_count = 0;

static volatile bool s_pause_req = false;
static volatile bool s_poll_paused_ack = false;
static volatile bool s_io_paused_ack = false;
static volatile buddy_msg_wake_cb_t s_wake_cb = NULL;

static bool s_refresh_req = false;
static uint32_t s_media_req_id = 0;          // asked by the screen, not started yet
static uint32_t s_media_downloading_id = 0;  // in progress on the IO task
static uint32_t s_prefetch_id = 0;           // in progress on the poll task (new message)
static uint32_t s_ack_ids[BUDDY_MSG_MAX_ITEMS];
static size_t s_ack_count = 0;

// The last photo/clip fetched, in PSRAM: the screen opens it from here and flash is written later.
static SemaphoreHandle_t s_hot_lock = NULL;
static uint8_t *s_hot_buf = NULL;
static size_t s_hot_len = 0;
static uint32_t s_hot_id = 0;
static uint32_t s_save_id = 0;
static volatile bool s_viewing = false;
#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_cpu_lock = NULL;
#endif

// ---------------- Tender Incoming Message Chime ----------------

void buddy_msg_play_chime(void)
{
    if (!buddy_audio_get_alerts_enabled()) return;
    // Warm, gentle ascending celesta triad (E5 -> G#5 -> B5 -> E6)
    buddy_clip_t clip = {0};
    buddy_clip_add(&clip, 659,  665,  90,  72, BUDDY_WAVE_SOFT, 0);
    buddy_clip_add(&clip, 0,    0,    22,   0, BUDDY_WAVE_SINE, 0);
    buddy_clip_add(&clip, 831,  836,  90,  78, BUDDY_WAVE_SOFT, 0);
    buddy_clip_add(&clip, 0,    0,    22,   0, BUDDY_WAVE_SINE, 0);
    buddy_clip_add(&clip, 988,  995,  105, 82, BUDDY_WAVE_SOFT, 0);
    buddy_clip_add(&clip, 0,    0,    26,   0, BUDDY_WAVE_SINE, 0);
    buddy_clip_add(&clip, 1319, 1326, 190, 86, BUDDY_WAVE_SOFT, 2);
    buddy_audio_play_clip(&clip, false);
}

// ---------------- NVS Persistence ----------------

static void strip_trailing_slash(char *url)
{
    size_t n = strlen(url);
    while (n > 0 && url[n - 1] == '/') {
        url[--n] = '\0';
    }
}

static void load_nvs(void)
{
    strlcpy(s_status.base_url, CONFIG_BUDDY_MSG_DEFAULT_URL, sizeof(s_status.base_url));
    strip_trailing_slash(s_status.base_url);
    s_token[0] = '\0';
    s_status.qr_url[0] = '\0';
    s_last_alert_id = 0;

    nvs_handle_t h;
    if (nvs_open(MSG_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        size_t sz = sizeof(s_status.base_url);
        char tmp_url[BUDDY_MSG_URL_MAX] = {0};
        if (nvs_get_str(h, "url", tmp_url, &sz) == ESP_OK && tmp_url[0] != '\0') {
            strlcpy(s_status.base_url, tmp_url, sizeof(s_status.base_url));
            strip_trailing_slash(s_status.base_url);
        }
        sz = sizeof(s_token);
        if (nvs_get_str(h, "token", s_token, &sz) != ESP_OK) {
            s_token[0] = '\0';
        }
        sz = sizeof(s_status.qr_url);
        if (nvs_get_str(h, "qr_url", s_status.qr_url, &sz) != ESP_OK) {
            s_status.qr_url[0] = '\0';
        }
        uint32_t last_id = 0;
        if (nvs_get_u32(h, "last_id", &last_id) == ESP_OK) {
            s_last_alert_id = last_id;
        }
        nvs_close(h);
    }
    s_status.configured = (s_token[0] != '\0' && s_status.base_url[0] != '\0');
}

static void save_nvs_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(MSG_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    if (val && val[0] != '\0') {
        nvs_set_str(h, key, val);
    } else {
        nvs_erase_key(h, key);
    }
    nvs_commit(h);
    nvs_close(h);
}

static void save_nvs_u32(const char *key, uint32_t val)
{
    nvs_handle_t h;
    if (nvs_open(MSG_NVS_NS, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, key, val);
    nvs_commit(h);
    nvs_close(h);
}

// ---------------- SPIFFS Media Cache ----------------

static void init_spiffs(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = MSG_SPIFFS_BASE,
        .partition_label = MSG_SPIFFS_PART,
        .max_files = 4,
        .format_if_mount_failed = true,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SPIFFS mount failed (%s); media caching disabled", esp_err_to_name(err));
        s_spiffs_ready = false;
        return;
    }
    size_t total = 0, used = 0;
    if (esp_spiffs_info(MSG_SPIFFS_PART, &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "SPIFFS mounted at %s (%u/%u KB used)",
                 MSG_SPIFFS_BASE, (unsigned)(used / 1024), (unsigned)(total / 1024));
    }
    // Remove any interrupted temp download
    unlink(MSG_SPIFFS_BASE "/m_tmp.bmj");
    s_spiffs_ready = true;
}

static void format_media_path(uint32_t msg_id, char *out, size_t out_sz)
{
    snprintf(out, out_sz, MSG_SPIFFS_BASE "/m_%lu.bmj", (unsigned long)msg_id);
}

static void spiffs_prune_for(size_t need_bytes)
{
    if (!s_spiffs_ready) return;
    for (int pass = 0; pass < 8; pass++) {
        size_t total = 0, used = 0;
        esp_spiffs_info(MSG_SPIFFS_PART, &total, &used);
        size_t free_b = (total > used) ? (total - used) : 0;

        DIR *dir = opendir(MSG_SPIFFS_BASE);
        if (!dir) return;
        int count = 0;
        uint32_t oldest_id = UINT32_MAX;
        char oldest_name[48] = {0};
        struct dirent *de;
        while ((de = readdir(dir)) != NULL) {
            unsigned long fid = 0;
            if (sscanf(de->d_name, "m_%lu.bmj", &fid) == 1) {
                count++;
                if ((uint32_t)fid < oldest_id) {
                    oldest_id = (uint32_t)fid;
                    format_media_path(oldest_id, oldest_name, sizeof(oldest_name));
                }
            }
        }
        closedir(dir);

        bool over_count = (count >= MSG_CACHE_MAX_FILES);
        bool low_space = (free_b < need_bytes + 128 * 1024);
        if ((!over_count && !low_space) || oldest_name[0] == '\0') {
            return;
        }
        ESP_LOGI(TAG, "Evicting cached media %s (count=%d free=%u KB)",
                 oldest_name, count, (unsigned)(free_b / 1024));
        unlink(oldest_name);
    }
}

static uint8_t *spiffs_load_media(uint32_t msg_id, size_t *len)
{
    if (!s_spiffs_ready) return NULL;
    char path[48];
    format_media_path(msg_id, path, sizeof(path));
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *buf = NULL;
    long sz = (fseek(f, 0, SEEK_END) == 0) ? ftell(f) : 0;
    if (sz >= 24 && sz <= MSG_MAX_BMJ_BYTES) {
        rewind(f);
        buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (buf && fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
            heap_caps_free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    if (buf) *len = (size_t)sz;
    return buf;
}

static bool spiffs_save_media(uint32_t msg_id, const uint8_t *buf, size_t len)
{
    if (!s_spiffs_ready) return false;
    spiffs_prune_for(len);
    const char *tmp_path = MSG_SPIFFS_BASE "/m_tmp.bmj";
    unlink(tmp_path);
    FILE *f = fopen(tmp_path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "Cannot create %s", tmp_path);
        return false;
    }
    bool ok = fwrite(buf, 1, len, f) == len;
    ok = (fclose(f) == 0) && ok;
    char dst_path[48];
    format_media_path(msg_id, dst_path, sizeof(dst_path));
    if (ok) {
        unlink(dst_path);
        ok = rename(tmp_path, dst_path) == 0;
    }
    if (!ok) unlink(tmp_path);
    return ok;
}

// Takes ownership of `buf`.
static void hot_publish(uint32_t msg_id, uint8_t *buf, size_t len)
{
    xSemaphoreTake(s_hot_lock, portMAX_DELAY);
    uint8_t *old = s_hot_buf;
    s_hot_buf = buf;
    s_hot_len = len;
    s_hot_id = msg_id;
    xSemaphoreGive(s_hot_lock);
    heap_caps_free(old);
}

static bool hot_has(uint32_t msg_id)
{
    xSemaphoreTake(s_hot_lock, portMAX_DELAY);
    bool has = (msg_id != 0 && s_hot_id == msg_id);
    xSemaphoreGive(s_hot_lock);
    return has;
}

uint8_t *buddy_msg_media_dup(uint32_t msg_id, size_t *len)
{
    if (!s_hot_lock || msg_id == 0 || !len) return NULL;
    uint8_t *out = NULL;
    xSemaphoreTake(s_hot_lock, portMAX_DELAY);
    if (s_hot_id == msg_id && s_hot_buf) {
        out = heap_caps_malloc(s_hot_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (out) {
            memcpy(out, s_hot_buf, s_hot_len);
            *len = s_hot_len;
        }
    }
    xSemaphoreGive(s_hot_lock);
    return out;
}

// ---------------- JSON Helpers ----------------

static void copy_json_str(const cJSON *obj, const char *key, char *dst, size_t dst_sz)
{
    dst[0] = '\0';
    if (!obj || dst_sz == 0) return;
    const cJSON *it = cJSON_GetObjectItem(obj, key);
    if (cJSON_IsString(it) && it->valuestring) {
        strncpy(dst, it->valuestring, dst_sz - 1);
        dst[dst_sz - 1] = '\0';
    }
}

static void parse_msg_item(const cJSON *j, buddy_msg_item_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!cJSON_IsObject(j)) return;

    const cJSON *jid = cJSON_GetObjectItem(j, "id");
    if (cJSON_IsNumber(jid) && jid->valuedouble > 0) {
        out->id = (uint32_t)jid->valuedouble;
    }
    copy_json_str(j, "from", out->from, sizeof(out->from));
    copy_json_str(j, "kind", out->kind, sizeof(out->kind));
    copy_json_str(j, "text", out->text, sizeof(out->text));

    const cJSON *jhm = cJSON_GetObjectItem(j, "has_media");
    out->has_media = cJSON_IsBool(jhm) && cJSON_IsTrue(jhm);

    const cJSON *jw = cJSON_GetObjectItem(j, "media_w");
    if (cJSON_IsNumber(jw)) out->media_w = (uint16_t)jw->valuedouble;
    const cJSON *jh = cJSON_GetObjectItem(j, "media_h");
    if (cJSON_IsNumber(jh)) out->media_h = (uint16_t)jh->valuedouble;
    const cJSON *jf = cJSON_GetObjectItem(j, "frames");
    if (cJSON_IsNumber(jf)) out->frames = (uint16_t)jf->valuedouble;
    const cJSON *jfps = cJSON_GetObjectItem(j, "fps_x10");
    if (cJSON_IsNumber(jfps)) out->fps_x10 = (uint16_t)jfps->valuedouble;
    const cJSON *jsz = cJSON_GetObjectItem(j, "media_size");
    if (cJSON_IsNumber(jsz)) out->media_size = (uint32_t)jsz->valuedouble;
    const cJSON *jts = cJSON_GetObjectItem(j, "created_at");
    if (cJSON_IsNumber(jts)) out->created_at = (int64_t)jts->valuedouble;
    const cJSON *jseen = cJSON_GetObjectItem(j, "seen");
    out->seen = cJSON_IsBool(jseen) && cJSON_IsTrue(jseen);
}

// ---------------- HTTP Helpers ----------------

static bool url_is_https(const char *url)
{
    return strncmp(url, "https://", 8) == 0;
}

static bool url_needs_tailscale(const char *url)
{
    return strncmp(url, "http://100.", 11) == 0;
}

static bool transport_ready(const char *url)
{
    buddy_wifi_status_t wst = {0};
    buddy_wifi_get_status(&wst);
    if (wst.state != BUDDY_WIFI_CONNECTED) return false;
    if (url_needs_tailscale(url)) {
        buddy_ts_status_t tst = {0};
        buddy_tailscale_get_status(&tst);
        return tst.state == BUDDY_TS_CONNECTED;
    }
    return true;
}

// One persistent connection per task. A TLS handshake costs this board seconds, so the
// connection is kept open between requests and only rebuilt when it turns out to be dead.
typedef struct {
    esp_http_client_handle_t cli;
    char     base_url[BUDDY_MSG_URL_MAX];
    int64_t  last_us;
    uint8_t *buf;       // response body
    size_t   cap;
    size_t   len;
    bool     alloc;     // allocate `buf` from Content-Length (media)
    bool     failed;
} msg_conn_t;

static esp_err_t on_http_event(esp_http_client_event_t *evt)
{
    msg_conn_t *c = evt->user_data;
    if (evt->event_id != HTTP_EVENT_ON_DATA || !c || evt->data_len <= 0 || c->failed) return ESP_OK;

    size_t n = (size_t)evt->data_len;
    if (c->alloc) {
        if (esp_http_client_get_status_code(evt->client) != 200) return ESP_OK;
        if (!c->buf) {
            int64_t clen = esp_http_client_get_content_length(evt->client);
            c->cap = (clen > 0) ? (size_t)clen : MSG_MAX_BMJ_BYTES;
            if (c->cap <= MSG_MAX_BMJ_BYTES) {
                c->buf = heap_caps_malloc(c->cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            }
        }
        if (!c->buf || c->len + n > c->cap) {
            c->failed = true;
            return ESP_OK;
        }
    } else if (c->len + n > c->cap) {
        n = c->cap - c->len;
    }
    memcpy(c->buf + c->len, evt->data, n);
    c->len += n;
    return ESP_OK;
}

static void conn_close(msg_conn_t *c)
{
    if (c->cli) {
        esp_http_client_cleanup(c->cli);
        c->cli = NULL;
    }
}

static int conn_perform(msg_conn_t *c, const char *base_url, const char *token,
                        esp_http_client_method_t method, const char *path, const char *body, int timeout_ms)
{
    char url[320];
    snprintf(url, sizeof(url), "%s%s", base_url, path);
    if (c->cli && strcmp(c->base_url, base_url) != 0) conn_close(c);

    for (int attempt = 0; attempt < 2; attempt++) {
        const bool reused = (c->cli != NULL);
        if (!reused) {
            esp_http_client_config_t cfg = {
                .url = url,
                .timeout_ms = timeout_ms,
                .buffer_size = 4096,
                .buffer_size_tx = 1024,
                .event_handler = on_http_event,
                .user_data = c,
                .keep_alive_enable = true,
            };
            if (url_is_https(url)) {
                cfg.crt_bundle_attach = esp_crt_bundle_attach;
            }
            c->cli = esp_http_client_init(&cfg);
            if (!c->cli) return -1;
            strlcpy(c->base_url, base_url, sizeof(c->base_url));
        }
        char auth[BUDDY_MSG_TOKEN_MAX + 16];
        snprintf(auth, sizeof(auth), "Bearer %s", token);
        esp_http_client_set_url(c->cli, url);
        esp_http_client_set_method(c->cli, method);
        esp_http_client_set_timeout_ms(c->cli, timeout_ms);
        esp_http_client_set_header(c->cli, "Authorization", auth);
        esp_http_client_set_post_field(c->cli, body, body ? (int)strlen(body) : 0);
        if (body) {
            esp_http_client_set_header(c->cli, "Content-Type", "application/json");
        } else {
            esp_http_client_delete_header(c->cli, "Content-Type");
        }

        if (strncmp(path, "/api/poll", 9) == 0) {
            char state[200];
            buddy_ota_state_line(state, sizeof(state));
            esp_http_client_set_header(c->cli, "X-Buddy-State", state);
        }

        c->len = 0;
        c->failed = false;
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = esp_http_client_perform(c->cli);
        int status = esp_http_client_get_status_code(c->cli);
        c->last_us = esp_timer_get_time();
        if (err == ESP_OK && !c->failed) return status;

        conn_close(c);
        if (c->alloc) {
            heap_caps_free(c->buf);
            c->buf = NULL;
        }
        if (status == 401 || status == 403) return status;
        // The server may have dropped an idle connection: try once more on a new one.
        if (c->failed || !reused || c->last_us - t0 > 5000000LL) return -2;
    }
    return -2;
}

static int conn_json(msg_conn_t *c, const char *base_url, const char *token, esp_http_client_method_t method,
                     const char *path, const char *body, int timeout_ms, char *out, size_t out_cap)
{
    c->alloc = false;
    c->buf = (uint8_t *)out;
    c->cap = out_cap - 1;
    int st = conn_perform(c, base_url, token, method, path, body, timeout_ms);
    out[c->len] = '\0';
    c->buf = NULL;
    return st;
}

// Radio and CPU at full speed while something is being transferred.
static void transfer_hold(bool on)
{
    buddy_wifi_hold_awake(on);
#ifdef CONFIG_PM_ENABLE
    if (s_cpu_lock) {
        if (on) esp_pm_lock_acquire(s_cpu_lock);
        else esp_pm_lock_release(s_cpu_lock);
    }
#endif
}

static bool fetch_media(msg_conn_t *c, const char *base_url, const char *token, uint32_t msg_id)
{
    char path[48];
    snprintf(path, sizeof(path), "/api/media/%lu.bmj", (unsigned long)msg_id);
    c->alloc = true;
    c->buf = NULL;
    c->cap = 0;
    int64_t t0 = esp_timer_get_time();
    transfer_hold(true);
    int st = conn_perform(c, base_url, token, HTTP_METHOD_GET, path, NULL, 15000);
    transfer_hold(false);
    uint32_t ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);

    uint8_t *buf = c->buf;
    size_t len = c->len;
    c->buf = NULL;
    if (st != 200 || !buf || len < 24) {
        heap_caps_free(buf);
        ESP_LOGW(TAG, "Media %lu failed (%d, %u B)", (unsigned long)msg_id, st, (unsigned)len);
        return false;
    }
    hot_publish(msg_id, buf, len);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_save_id = msg_id;
    s_status.media_ms = ms;
    s_status.media_bytes = (uint32_t)len;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Media %lu: %u KB in %lu ms", (unsigned long)msg_id, (unsigned)(len / 1024), (unsigned long)ms);
    return true;
}

static void wake_ui(void)
{
    buddy_msg_wake_cb_t cb = s_wake_cb;
    if (cb) cb();
}

// ---------------- Message list (call with s_lock held) ----------------

static bool ack_pending_locked(uint32_t msg_id)
{
    for (size_t i = 0; i < s_ack_count; i++) {
        if (s_ack_ids[i] == msg_id) return true;
    }
    return false;
}

static void ack_remove_locked(uint32_t msg_id)
{
    for (size_t i = 0; i < s_ack_count; i++) {
        if (s_ack_ids[i] == msg_id) {
            s_ack_ids[i] = s_ack_ids[--s_ack_count];
            return;
        }
    }
}

static void count_unread_locked(void)
{
    uint16_t un = 0;
    for (size_t i = 0; i < s_item_count; i++) {
        if (!s_items[i].seen) un++;
    }
    s_status.unread = un;
}

// The poll answer already brings the newest message: list it now instead of after another request.
static void seed_latest_locked(void)
{
    const buddy_msg_item_t *m = &s_status.latest;
    if (!s_items || m->id == 0 || (s_item_count > 0 && s_items[0].id >= m->id)) return;
    size_t keep = (s_item_count < BUDDY_MSG_MAX_ITEMS) ? s_item_count : BUDDY_MSG_MAX_ITEMS - 1;
    memmove(&s_items[1], &s_items[0], keep * sizeof(s_items[0]));
    s_items[0] = *m;
    s_item_count = keep + 1;
    s_status.list_gen++;
}

// ---------------- Worker Tasks ----------------

static void apply_list(const char *json, buddy_msg_item_t *tmp)
{
    cJSON *root = cJSON_Parse(json);
    const cJSON *arr = root ? cJSON_GetObjectItem(root, "messages") : NULL;
    if (cJSON_IsArray(arr)) {
        size_t n = 0;
        const cJSON *el = NULL;
        cJSON_ArrayForEach(el, arr) {
            if (n >= BUDDY_MSG_MAX_ITEMS) break;
            parse_msg_item(el, &tmp[n++]);
        }
        const bool hot = (n > 0) && hot_has(tmp[0].id);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        // A list asked for before the newest message arrived would hide it; the poll already asked again.
        if ((n > 0 ? tmp[0].id : 0) >= s_status.latest.id) {
            for (size_t i = 0; i < n; i++) {
                if (ack_pending_locked(tmp[i].id)) tmp[i].seen = true;
            }
            if (n != s_item_count || !s_status.list_ready || memcmp(tmp, s_items, n * sizeof(tmp[0])) != 0) {
                memcpy(s_items, tmp, n * sizeof(tmp[0]));
                s_item_count = n;
                s_status.list_ready = true;
                s_status.list_gen++;
                count_unread_locked();
            }
            if (n > 0 && s_items[0].has_media && !hot && s_media_req_id == 0 && s_prefetch_id != s_items[0].id) {
                s_media_req_id = s_items[0].id;
            }
        }
        xSemaphoreGive(s_lock);
        wake_ui();
    }
    cJSON_Delete(root);
}

static TickType_t retry_ticks(int fails)
{
    return pdMS_TO_TICKS(fails <= 2 ? 3000 : (fails <= 5 ? 10000 : 30000));
}

// Order matters: what the screen is waiting for first, bookkeeping later, flash last.
static void msg_io_task(void *arg)
{
    (void)arg;
    char *buf = heap_caps_malloc(MSG_LIST_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    buddy_msg_item_t *tmp = heap_caps_calloc(BUDDY_MSG_MAX_ITEMS, sizeof(*tmp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    msg_conn_t conn = {0};
    int fails = 0;
    if (!buf || !tmp || !s_items) {
        ESP_LOGE(TAG, "No memory for the message worker");
        vTaskSuspend(NULL);
    }

    while (1) {
        if (s_pause_req) {
            conn_close(&conn);
            if (!s_io_paused_ack) {
                s_io_paused_ack = true;
                wake_ui();
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            continue;
        }
        s_io_paused_ack = false;
        if (conn.cli && esp_timer_get_time() - conn.last_us > MSG_IO_IDLE_CLOSE_US) {
            conn_close(&conn);
        }

        char base_url[BUDDY_MSG_URL_MAX] = {0};
        char token[BUDDY_MSG_TOKEN_MAX] = {0};
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(base_url, s_status.base_url, sizeof(base_url));
        strlcpy(token, s_token, sizeof(token));
        uint32_t media_id = s_media_req_id;
        s_media_req_id = 0;
        if (media_id == s_prefetch_id) media_id = 0;
        s_media_downloading_id = media_id;
        uint32_t ack_id = s_ack_count ? s_ack_ids[0] : 0;
        bool refresh = s_refresh_req;
        uint32_t save_id = s_viewing ? 0 : s_save_id;
        xSemaphoreGive(s_lock);

        const bool net = token[0] != '\0' && base_url[0] != '\0' && transport_ready(base_url);

        if (media_id != 0) {
            bool ok = hot_has(media_id);
            if (!ok) {
                size_t len = 0;
                uint8_t *file = spiffs_load_media(media_id, &len);
                if (file) {
                    hot_publish(media_id, file, len);
                    ok = true;
                } else if (net) {
                    ok = fetch_media(&conn, base_url, token, media_id);
                }
            }
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_media_downloading_id = 0;
            if (ok) s_status.list_gen++;
            xSemaphoreGive(s_lock);
            if (ok) wake_ui();
            else vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }

        if (net && ack_id != 0) {
            char path[48];
            snprintf(path, sizeof(path), "/api/messages/%lu/ack", (unsigned long)ack_id);
            transfer_hold(true);
            int st = conn_json(&conn, base_url, token, HTTP_METHOD_POST, path, "{\"seen\":true}", 10000, buf, 1024);
            transfer_hold(false);
            fails = (st == 200) ? 0 : fails + 1;
            if (st >= 200 && st < 500) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                ack_remove_locked(ack_id);
                xSemaphoreGive(s_lock);
            } else {
                ulTaskNotifyTake(pdTRUE, retry_ticks(fails));
            }
            continue;
        }

        if (net && refresh) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_refresh_req = false;
            xSemaphoreGive(s_lock);
            char path[48];
            snprintf(path, sizeof(path), "/api/messages?limit=%d", BUDDY_MSG_MAX_ITEMS);
            transfer_hold(true);
            int st = conn_json(&conn, base_url, token, HTTP_METHOD_GET, path, NULL, 12000, buf, MSG_LIST_BUF_SIZE);
            transfer_hold(false);
            fails = (st == 200) ? 0 : fails + 1;
            if (st == 200) {
                apply_list(buf, tmp);
            } else if (st != 401 && st != 403) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_refresh_req = true;
                xSemaphoreGive(s_lock);
                ulTaskNotifyTake(pdTRUE, retry_ticks(fails));
            }
            continue;
        }

        if (save_id != 0) {
            size_t len = 0;
            uint8_t *copy = buddy_msg_media_dup(save_id, &len);
            int64_t t0 = esp_timer_get_time();
            bool ok = copy && spiffs_save_media(save_id, copy, len);
            heap_caps_free(copy);
            xSemaphoreTake(s_lock, portMAX_DELAY);
            if (s_save_id == save_id) s_save_id = 0;
            if (ok) s_status.save_ms = (uint32_t)((esp_timer_get_time() - t0) / 1000);
            xSemaphoreGive(s_lock);
            continue;
        }

        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS((ack_id != 0 || refresh) ? 2000 : 5000));
    }
}

static void msg_poll_task(void *arg)
{
    (void)arg;
    char *buf = heap_caps_malloc(MSG_POLL_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    msg_conn_t conn = {0};
    int fail_streak = 0;
    bool first_sync_done = false;

    while (1) {
        if (s_pause_req) {
            conn_close(&conn);
            if (!s_poll_paused_ack) {
                s_poll_paused_ack = true;
                ESP_LOGI(TAG, "Messaging long-poll paused (Night Mode)");
                wake_ui();
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            continue;
        }
        if (s_poll_paused_ack) {
            s_poll_paused_ack = false;
            ESP_LOGI(TAG, "Messaging long-poll resumed");
        }

        char base_url[BUDDY_MSG_URL_MAX] = {0};
        char token[BUDDY_MSG_TOKEN_MAX] = {0};
        char prev_sig[48] = {0};
        xSemaphoreTake(s_lock, portMAX_DELAY);
        strlcpy(base_url, s_status.base_url, sizeof(base_url));
        strlcpy(token, s_token, sizeof(token));
        strlcpy(prev_sig, s_last_sig, sizeof(prev_sig));
        xSemaphoreGive(s_lock);

        if (token[0] == '\0' || base_url[0] == '\0') {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            continue;
        }

        if (!transport_ready(base_url)) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.reachable = false;
            xSemaphoreGive(s_lock);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
            continue;
        }

        int wait_s = 0;
        if (first_sync_done && prev_sig[0] != '\0') {
            wait_s = buddy_board_is_display_sleeping() ? 55 : 25;
        }

        char path[96];
        if (prev_sig[0] != '\0') {
            snprintf(path, sizeof(path), "/api/poll?wait=%d&sig=%s", wait_s, prev_sig);
        } else {
            snprintf(path, sizeof(path), "/api/poll?wait=0");
        }

        int st = buf ? conn_json(&conn, base_url, token, HTTP_METHOD_GET, path, NULL,
                                 (wait_s + 14) * 1000, buf, MSG_POLL_BUF_SIZE) : -1;
        if (st == 200) {
            fail_streak = 0;
            cJSON *root = cJSON_Parse(buf);
            if (root) {
                char new_sig[48] = {0};
                char new_qr[BUDDY_MSG_URL_MAX] = {0};
                copy_json_str(root, "sig", new_sig, sizeof(new_sig));
                copy_json_str(root, "qr_url", new_qr, sizeof(new_qr));
                char fw[24] = {0};
                copy_json_str(root, "fw", fw, sizeof(fw));
                buddy_ota_note_remote(fw);

                const cJSON *j_lid = cJSON_GetObjectItem(root, "latest_id");
                const cJSON *j_unr = cJSON_GetObjectItem(root, "unread");
                const cJSON *j_lat = cJSON_GetObjectItem(root, "latest");

                uint32_t latest_id = (cJSON_IsNumber(j_lid) && j_lid->valuedouble > 0) ? (uint32_t)j_lid->valuedouble : 0;
                uint16_t unread = (cJSON_IsNumber(j_unr) && j_unr->valuedouble > 0) ? (uint16_t)j_unr->valuedouble : 0;

                bool sig_changed = (new_sig[0] != '\0' && strcmp(new_sig, prev_sig) != 0);
                bool qr_changed = false;
                bool new_incoming = false;

                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_status.reachable = true;
                s_status.last_error[0] = '\0';
                s_status.latest_id = latest_id;
                s_status.unread = (unread > s_ack_count) ? (uint16_t)(unread - s_ack_count) : 0;
                copy_json_str(root, "name", s_status.device_name, sizeof(s_status.device_name));
                copy_json_str(root, "partner_name", s_status.partner_name, sizeof(s_status.partner_name));
                if (new_qr[0] != '\0' && strcmp(new_qr, s_status.qr_url) != 0) {
                    strlcpy(s_status.qr_url, new_qr, sizeof(s_status.qr_url));
                    qr_changed = true;
                }
                if (cJSON_IsObject(j_lat)) {
                    parse_msg_item(j_lat, &s_status.latest);
                } else {
                    memset(&s_status.latest, 0, sizeof(s_status.latest));
                }
                if (ack_pending_locked(s_status.latest.id)) s_status.latest.seen = true;
                seed_latest_locked();
                if (new_sig[0] != '\0') {
                    strlcpy(s_last_sig, new_sig, sizeof(s_last_sig));
                }

                if (latest_id > s_last_alert_id) {
                    s_last_alert_id = latest_id;
                    if (!s_status.latest.seen) {
                        s_status.event_seq++;
                        new_incoming = true;
                    }
                }
                uint32_t prefetch_id = (new_incoming && s_status.latest.has_media) ? latest_id : 0;
                s_prefetch_id = prefetch_id;
                if (sig_changed || !first_sync_done) {
                    s_refresh_req = true;
                }
                xSemaphoreGive(s_lock);

                if (qr_changed) {
                    save_nvs_str("qr_url", new_qr);
                }
                if (new_incoming || sig_changed) wake_ui();
                if (new_incoming) buddy_msg_play_chime();

                // Fetch the photo/clip right away on this connection, which is already open.
                if (prefetch_id != 0) {
                    bool ok = fetch_media(&conn, base_url, token, prefetch_id);
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_prefetch_id = 0;
                    if (ok) s_status.list_gen++;
                    else if (s_media_req_id == 0) s_media_req_id = prefetch_id;
                    xSemaphoreGive(s_lock);
                    wake_ui();
                }
                if (new_incoming) save_nvs_u32("last_id", latest_id);
                if (s_io_task) xTaskNotifyGive(s_io_task);
                first_sync_done = true;
                cJSON_Delete(root);
            }
            // Brief breather before next long-poll
            vTaskDelay(pdMS_TO_TICKS(150));
        } else {
            fail_streak++;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.reachable = false;
            if (st == 401 || st == 403) {
                snprintf(s_status.last_error, sizeof(s_status.last_error), "Token inválido (%d)", st);
            } else if (st > 0) {
                snprintf(s_status.last_error, sizeof(s_status.last_error), "HTTP %d", st);
            } else {
                snprintf(s_status.last_error, sizeof(s_status.last_error), "Sin conexión");
            }
            xSemaphoreGive(s_lock);
            int backoff_ms = (fail_streak <= 2) ? 3000 : (fail_streak <= 5 ? 8000 : 20000);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(backoff_ms));
        }
    }
}

// ---------------- Public API ----------------

esp_err_t buddy_msg_service_init(void)
{
    if (!s_lock) {
        s_lock = xSemaphoreCreateMutex();
        s_hot_lock = xSemaphoreCreateMutex();
#ifdef CONFIG_PM_ENABLE
        esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "buddy_msg", &s_cpu_lock);
#endif
    }
    if (!s_items) {
        s_items = heap_caps_calloc(BUDDY_MSG_MAX_ITEMS, sizeof(buddy_msg_item_t),
                                   MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    init_spiffs();
    load_nvs();

    if (!s_io_task) {
        xTaskCreateWithCaps(msg_io_task, "buddy_msg_io", 6144, NULL, 2, &s_io_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_poll_task) {
        xTaskCreateWithCaps(msg_poll_task, "buddy_msg_poll", 6144, NULL, 2, &s_poll_task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    ESP_LOGI(TAG, "BuddyOS Messages initialized (url=%s, configured=%d)",
             s_status.base_url, s_status.configured ? 1 : 0);
    return ESP_OK;
}

void buddy_msg_get_status(buddy_msg_status_t *out)
{
    if (!out) return;
    if (!s_lock) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

size_t buddy_msg_get_list(buddy_msg_item_t *out, size_t max_items)
{
    if (!out || max_items == 0 || !s_lock || !s_items) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = (s_item_count < max_items) ? s_item_count : max_items;
    if (n > 0) {
        memcpy(out, s_items, n * sizeof(buddy_msg_item_t));
    }
    xSemaphoreGive(s_lock);
    return n;
}

esp_err_t buddy_msg_set_config(const char *base_url, const char *token)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (base_url && base_url[0] != '\0') {
        strlcpy(s_status.base_url, base_url, sizeof(s_status.base_url));
        strip_trailing_slash(s_status.base_url);
        save_nvs_str("url", s_status.base_url);
    }
    if (token && token[0] != '\0') {
        strlcpy(s_token, token, sizeof(s_token));
        save_nvs_str("token", s_token);
    }
    s_status.configured = (s_token[0] != '\0' && s_status.base_url[0] != '\0');
    s_last_sig[0] = '\0';
    s_status.list_ready = false;
    xSemaphoreGive(s_lock);

    if (s_poll_task) xTaskNotifyGive(s_poll_task);
    ESP_LOGI(TAG, "Updated relay config (url=%s, configured=%d)",
             s_status.base_url, s_status.configured ? 1 : 0);
    return ESP_OK;
}

bool buddy_msg_auth_for(const char *url, char *out, size_t out_sz)
{
    if (!s_lock || !url) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = strlen(s_status.base_url);
    bool ours = n > 0 && s_token[0] != '\0' && strncmp(url, s_status.base_url, n) == 0 && url[n] == '/';
    if (ours) snprintf(out, out_sz, "Bearer %s", s_token);
    xSemaphoreGive(s_lock);
    return ours;
}

void buddy_msg_request_refresh(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_refresh_req = true;
    xSemaphoreGive(s_lock);
    if (s_io_task) xTaskNotifyGive(s_io_task);
}

void buddy_msg_request_media(uint32_t msg_id)
{
    if (!s_lock || msg_id == 0) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_media_downloading_id != msg_id && s_prefetch_id != msg_id) {
        s_media_req_id = msg_id;
    }
    xSemaphoreGive(s_lock);
    if (s_io_task) xTaskNotifyGive(s_io_task);
}

void buddy_msg_mark_seen(uint32_t msg_id)
{
    if (!s_lock || msg_id == 0) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!ack_pending_locked(msg_id) && s_ack_count < BUDDY_MSG_MAX_ITEMS) {
        s_ack_ids[s_ack_count++] = msg_id;
    }
    for (size_t i = 0; s_items && i < s_item_count; i++) {
        if (s_items[i].id == msg_id) s_items[i].seen = true;
    }
    if (s_status.latest.id == msg_id) s_status.latest.seen = true;
    if (s_items) count_unread_locked();
    xSemaphoreGive(s_lock);
    if (s_io_task) xTaskNotifyGive(s_io_task);
}

void buddy_msg_set_viewing(bool viewing)
{
    s_viewing = viewing;
    if (!viewing && s_io_task) xTaskNotifyGive(s_io_task);
}

void buddy_msg_set_paused(bool paused)
{
    s_pause_req = paused;
    if (s_poll_task) xTaskNotifyGive(s_poll_task);
    if (s_io_task) xTaskNotifyGive(s_io_task);
}

bool buddy_msg_is_paused(void)
{
    if (!s_poll_task) return true;
    return s_poll_paused_ack && s_io_paused_ack;
}

void buddy_msg_register_wake_cb(buddy_msg_wake_cb_t cb)
{
    s_wake_cb = cb;
}
