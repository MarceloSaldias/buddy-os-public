#include "buddy_osvaldo.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "buddy_audio.h"
#include "buddy_batlog.h"
#include "buddy_board.h"
#include "buddy_power.h"
#include "buddy_tailscale.h"
#include "buddy_wifi.h"

static const char *TAG = "buddy_osvaldo";

#define OSVALDO_RESP_BUF_SIZE        4096
#define BATLOG_UPLOAD_BUF_SIZE       12288
#define BATLOG_UPLOAD_MAX            64     // samples per POST including observations
#define BATLOG_UPLOAD_EVERY_USB_US   (60LL * 1000000LL)
#define BATLOG_UPLOAD_EVERY_BATT_US  (600LL * 1000000LL) // 10 min batch on battery (PSRAM holds 24 h)
#define BATLOG_UPLOAD_BATCHES        4      // catch-up batches per cycle after being offline

#define OSVALDO_POLL_USB_BUSY_MS     2500
#define OSVALDO_POLL_USB_IDLE_MS     4500
#define OSVALDO_POLL_BATT_BUSY_MS    5000
#define OSVALDO_POLL_BATT_IDLE_MS    20000
#define OSVALDO_LONGPOLL_WORK_WAIT_S  20
#define OSVALDO_LONGPOLL_IDLE_WAIT_S  25
#define OSVALDO_LONGPOLL_SLEEP_WAIT_S 55
#define OSVALDO_LONGPOLL_PAUSE_MS     1500

static SemaphoreHandle_t s_lock = NULL;
static TaskHandle_t s_task = NULL;
static buddy_osvaldo_status_t s_status = {
    .reachable = false,
    .inbox = -1,
    .host = "osvaldo",
    .done_age_s = 9999,
    .all_projects = true,
};
static bool s_scope_dirty = false;
static bool s_has_initial_sync = false;
static uint32_t s_last_alert_seq = 0;
static char s_last_sig[40] = {0};
static volatile buddy_osvaldo_wake_cb_t s_wake_cb = NULL;
static volatile bool s_pause_req = false;
static volatile bool s_paused_ack = false;

// Inbox (/api/inbox): fetched by its own task so opening the page never waits behind a
// 20-35 s status long-poll. Content lives in PSRAM; s_lock guards it.
#define OSVALDO_INBOX_BUF_SIZE       6144   // /api/request worst case is ~5.5 KB
#define OSVALDO_INBOX_REFRESH_MS     60000
static TaskHandle_t s_inbox_task = NULL;
static buddy_osvaldo_inbox_t *s_inbox = NULL;
static volatile bool s_inbox_wanted = false;
static char s_inbox_sig[40] = {0};       // status sig the current inbox was fetched for

// Request answering (/api/request + /api/respond), run by the inbox task. s_lock guards it.
typedef enum { REQ_ACT_NONE = 0, REQ_ACT_LOAD, REQ_ACT_SEND } req_action_t;
static buddy_osvaldo_request_t *s_req = NULL;
static req_action_t s_req_action = REQ_ACT_NONE;
static uint8_t s_req_picks[BUDDY_OSVALDO_REQ_MAX_Q];
static uint8_t s_req_pick_count = 0;
static int8_t s_req_decision = -1;       // approvals: 1 accept, 0 decline, -1 answers

// Dictation (/api/voice/transcribe + /api/voice/send), also run by the inbox task.
typedef enum { VOICE_ACT_NONE = 0, VOICE_ACT_TRANSCRIBE, VOICE_ACT_SEND } voice_action_t;
static buddy_osvaldo_voice_t *s_voice = NULL;
static voice_action_t s_voice_action = VOICE_ACT_NONE;
static const int16_t *s_voice_pcm = NULL;
static size_t s_voice_samples = 0;
typedef enum { VOICE_TO_MESSAGE = 0, VOICE_TO_ANSWER, VOICE_TO_NEW } voice_target_t;
static voice_target_t s_voice_target = VOICE_TO_MESSAGE;
static char s_voice_req_key[16] = {0};
static char s_voice_project[64] = {0};   // VOICE_TO_NEW: project of the new thread

// Notification dismissal (/api/notify/dismiss), also run by the inbox task.
static char s_dismiss_key[16] = {0};
static bool s_dismiss_all = false;

static void copy_str(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    strlcpy(dst, src, dst_len);
}

static buddy_osvaldo_notify_level_t notify_level_from_str(const char *l)
{
    if (l && strcmp(l, "ok") == 0) return BUDDY_NOTIFY_OK;
    if (l && strcmp(l, "error") == 0) return BUDDY_NOTIFY_ERROR;
    return BUDDY_NOTIFY_INFO;
}

static bool parse_status_json(const char *body, buddy_osvaldo_event_t *out_alert_evt,
                              bool *out_lp_supported, bool *out_became_active)
{
    if (out_alert_evt) *out_alert_evt = BUDDY_OSVALDO_EVT_NONE;
    if (out_lp_supported) *out_lp_supported = false;
    if (out_became_active) *out_became_active = false;
    cJSON *root = cJSON_Parse(body);
    if (!root) return false;

    const cJSON *j_host = cJSON_GetObjectItem(root, "host");
    const cJSON *j_cpu = cJSON_GetObjectItem(root, "cpu_pct");
    const cJSON *j_ram = cJSON_GetObjectItem(root, "ram_pct");
    const cJSON *j_run = cJSON_GetObjectItem(root, "running");
    const cJSON *j_wait = cJSON_GetObjectItem(root, "waiting");
    const cJSON *j_act = cJSON_GetObjectItem(root, "active_title");
    const cJSON *j_wt = cJSON_GetObjectItem(root, "waiting_title");
    const cJSON *j_dt = cJSON_GetObjectItem(root, "done_title");
    const cJSON *j_da = cJSON_GetObjectItem(root, "done_age_s");
    const cJSON *j_dr = cJSON_GetObjectItem(root, "done_run_s");
    const cJSON *j_et = cJSON_GetObjectItem(root, "error_title");
    const cJSON *j_ea = cJSON_GetObjectItem(root, "error_age_s");
    const cJSON *j_qa = cJSON_GetObjectItem(root, "question_age_s");
    const cJSON *j_ra = cJSON_GetObjectItem(root, "run_age_s");
    const cJSON *j_ib = cJSON_GetObjectItem(root, "inbox");
    const cJSON *j_it = cJSON_GetObjectItem(root, "inbox_title");
    const cJSON *j_wk = cJSON_GetObjectItem(root, "waiting_kind");
    const cJSON *j_ek = cJSON_GetObjectItem(root, "error_kind");
    const cJSON *j_nt = cJSON_GetObjectItem(root, "notify_title");
    const cJSON *j_ns = cJSON_GetObjectItem(root, "notify_source");
    const cJSON *j_nl = cJSON_GetObjectItem(root, "notify_level");
    const cJSON *j_nsl = cJSON_GetObjectItem(root, "notify_silent");
    const cJSON *j_nn = cJSON_GetObjectItem(root, "notes");
    const cJSON *j_seq = cJSON_GetObjectItem(root, "event_seq");
    const cJSON *j_evt = cJSON_GetObjectItem(root, "last_event");
    const cJSON *j_all = cJSON_GetObjectItem(root, "all_projects");
    const cJSON *j_projs = cJSON_GetObjectItem(root, "projects");
    const cJSON *j_sig = cJSON_GetObjectItem(root, "sig");
    const cJSON *j_lp = cJSON_GetObjectItem(root, "lp");

    if (out_lp_supported && cJSON_IsBool(j_lp)) {
        *out_lp_supported = cJSON_IsTrue(j_lp);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);

    uint16_t prev_running = s_status.running, prev_waiting = s_status.waiting;
    s_status.reachable = true;
    if (cJSON_IsString(j_sig)) copy_str(s_last_sig, sizeof(s_last_sig), j_sig->valuestring);
    if (cJSON_IsString(j_host)) copy_str(s_status.host, sizeof(s_status.host), j_host->valuestring);
    if (cJSON_IsNumber(j_cpu)) {
        int v = j_cpu->valueint;
        s_status.cpu_pct = (uint8_t)(v < 0 ? 0 : (v > 100 ? 100 : v));
    }
    if (cJSON_IsNumber(j_ram)) {
        int v = j_ram->valueint;
        s_status.ram_pct = (uint8_t)(v < 0 ? 0 : (v > 100 ? 100 : v));
    }
    if (cJSON_IsNumber(j_run)) s_status.running = (uint16_t)(j_run->valueint < 0 ? 0 : j_run->valueint);
    if (cJSON_IsNumber(j_wait)) s_status.waiting = (uint16_t)(j_wait->valueint < 0 ? 0 : j_wait->valueint);
    if (out_became_active && (s_status.running > prev_running || s_status.waiting > prev_waiting)) {
        *out_became_active = true;
    }

    copy_str(s_status.active_title, sizeof(s_status.active_title), cJSON_IsString(j_act) ? j_act->valuestring : "");
    copy_str(s_status.waiting_title, sizeof(s_status.waiting_title), cJSON_IsString(j_wt) ? j_wt->valuestring : "");
    copy_str(s_status.done_title, sizeof(s_status.done_title), cJSON_IsString(j_dt) ? j_dt->valuestring : "");
    s_status.done_age_s = cJSON_IsNumber(j_da) && j_da->valueint >= 0 ? (uint32_t)j_da->valueint : 9999;
    // Fields added with the personality phase 2 server; absent on older servers -> 0 / 9999
    s_status.done_run_s = cJSON_IsNumber(j_dr) && j_dr->valueint >= 0 ? (uint32_t)j_dr->valueint : 0;
    copy_str(s_status.error_title, sizeof(s_status.error_title), cJSON_IsString(j_et) ? j_et->valuestring : "");
    s_status.error_age_s = cJSON_IsNumber(j_ea) && j_ea->valueint >= 0 ? (uint32_t)j_ea->valueint : 9999;
    s_status.question_age_s = cJSON_IsNumber(j_qa) && j_qa->valueint >= 0 ? (uint32_t)j_qa->valueint : 0;
    s_status.run_age_s = cJSON_IsNumber(j_ra) && j_ra->valueint >= 0 ? (uint32_t)j_ra->valueint : 0;
    // T3 integration phase 1 fields; absent on older servers -> -1 / ""
    if (cJSON_IsNumber(j_ib)) {
        int v = j_ib->valueint;
        s_status.inbox = (int16_t)(v < -1 ? -1 : (v > 999 ? 999 : v));
    } else {
        s_status.inbox = -1;
    }
    copy_str(s_status.inbox_title, sizeof(s_status.inbox_title), cJSON_IsString(j_it) ? j_it->valuestring : "");
    copy_str(s_status.waiting_kind, sizeof(s_status.waiting_kind), cJSON_IsString(j_wk) ? j_wk->valuestring : "");
    copy_str(s_status.error_kind, sizeof(s_status.error_kind), cJSON_IsString(j_ek) ? j_ek->valuestring : "");
    // buddy-notify fields; absent on older servers -> "" / 0
    copy_str(s_status.notify_title, sizeof(s_status.notify_title), cJSON_IsString(j_nt) ? j_nt->valuestring : "");
    copy_str(s_status.notify_source, sizeof(s_status.notify_source), cJSON_IsString(j_ns) ? j_ns->valuestring : "");
    s_status.notify_level = notify_level_from_str(cJSON_IsString(j_nl) ? j_nl->valuestring : NULL);
    s_status.notify_silent = cJSON_IsTrue(j_nsl);
    s_status.notes = (cJSON_IsNumber(j_nn) && j_nn->valueint > 0) ? (uint16_t)j_nn->valueint : 0;

    uint32_t new_seq = cJSON_IsNumber(j_seq) && j_seq->valueint >= 0 ? (uint32_t)j_seq->valueint : 0;
    buddy_osvaldo_event_t new_evt = BUDDY_OSVALDO_EVT_NONE;
    if (cJSON_IsString(j_evt)) {
        if (strcmp(j_evt->valuestring, "question") == 0) {
            new_evt = BUDDY_OSVALDO_EVT_QUESTION;
        } else if (strcmp(j_evt->valuestring, "done") == 0) {
            new_evt = BUDDY_OSVALDO_EVT_DONE;
        } else if (strcmp(j_evt->valuestring, "error") == 0) {
            new_evt = BUDDY_OSVALDO_EVT_ERROR;
        } else if (strcmp(j_evt->valuestring, "notify") == 0) {
            new_evt = BUDDY_OSVALDO_EVT_NOTIFY;
        }
    }
    s_status.event_seq = new_seq;
    s_status.last_event = new_evt;

    if (!s_has_initial_sync || new_seq < s_last_alert_seq) {
        s_has_initial_sync = true;
        s_last_alert_seq = new_seq;
    } else if (new_seq > s_last_alert_seq) {
        s_last_alert_seq = new_seq;
        if (out_alert_evt) *out_alert_evt = new_evt;
    }

    // Only overwrite local project scope if no user change is pending upload
    if (!s_scope_dirty) {
        bool scope_changed = false;
        if (cJSON_IsBool(j_all)) {
            bool ap = cJSON_IsTrue(j_all);
            if (ap != s_status.all_projects) {
                s_status.all_projects = ap;
                scope_changed = true;
            }
        }
        if (cJSON_IsArray(j_projs)) {
            size_t cnt = 0;
            const cJSON *item = NULL;
            cJSON_ArrayForEach(item, j_projs) {
                if (cnt >= BUDDY_OSVALDO_MAX_PROJECTS) break;
                const cJSON *jid = cJSON_GetObjectItem(item, "id");
                const cJSON *jti = cJSON_GetObjectItem(item, "title");
                const cJSON *jen = cJSON_GetObjectItem(item, "enabled");
                if (!cJSON_IsString(jid)) continue;

                buddy_osvaldo_project_t p = {0};
                copy_str(p.id, sizeof(p.id), jid->valuestring);
                copy_str(p.title, sizeof(p.title), cJSON_IsString(jti) ? jti->valuestring : jid->valuestring);
                p.enabled = cJSON_IsBool(jen) ? cJSON_IsTrue(jen) : true;

                if (cnt >= s_status.project_count ||
                    strcmp(s_status.projects[cnt].id, p.id) != 0 ||
                    strcmp(s_status.projects[cnt].title, p.title) != 0 ||
                    s_status.projects[cnt].enabled != p.enabled) {
                    scope_changed = true;
                }
                s_status.projects[cnt++] = p;
            }
            if (cnt != s_status.project_count) {
                s_status.project_count = cnt;
                scope_changed = true;
            }
        }
        if (scope_changed) {
            s_status.projects_gen++;
        }
    }

    xSemaphoreGive(s_lock);
    cJSON_Delete(root);
    return true;
}

static bool http_fetch_status(char *buf, size_t buf_size,
                              int longpoll_wait_s, const char *since_sig,
                              buddy_osvaldo_event_t *out_alert_evt,
                              bool *out_lp_supported, bool *out_became_active)
{
    char url[160];
    if (longpoll_wait_s > 0 && since_sig && since_sig[0] != '\0') {
        snprintf(url, sizeof(url), "http://%s:%d/api/status?wait=%d&sig=%s",
                 BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT, longpoll_wait_s, since_sig);
    } else {
        snprintf(url, sizeof(url), "http://%s:%d/api/status", BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT);
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = (longpoll_wait_s > 0) ? (longpoll_wait_s * 1000 + 8000) : 3500,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return false;
    }

    esp_http_client_fetch_headers(client);
    int code = esp_http_client_get_status_code(client);
    int total = 0;
    if (code == 200) {
        while (total < (int)buf_size - 1) {
            int r = esp_http_client_read(client, buf + total, (int)buf_size - 1 - total);
            if (r <= 0) break;
            total += r;
        }
        buf[total] = '\0';
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (code != 200 || total <= 0) return false;
    return parse_status_json(buf, out_alert_evt, out_lp_supported, out_became_active);
}

static bool http_push_scope(char *resp_buf, size_t resp_size)
{
    cJSON *req = cJSON_CreateObject();
    if (!req) return false;

    cJSON *arr = cJSON_CreateArray();
    if (!arr) {
        cJSON_Delete(req);
        return false;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool all_p = s_status.all_projects;
    for (size_t i = 0; i < s_status.project_count; i++) {
        if (s_status.projects[i].enabled && s_status.projects[i].id[0] != '\0') {
            cJSON_AddItemToArray(arr, cJSON_CreateString(s_status.projects[i].id));
        }
    }
    s_scope_dirty = false;
    xSemaphoreGive(s_lock);

    cJSON_AddBoolToObject(req, "all_projects", all_p);
    cJSON_AddItemToObject(req, "enabled_ids", arr);

    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) return false;

    char url[96];
    snprintf(url, sizeof(url), "http://%s:%d/api/scope", BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 4000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        free(body);
        return false;
    }

    esp_http_client_set_header(client, "Content-Type", "application/json");
    int body_len = (int)strlen(body);
    esp_err_t err = esp_http_client_open(client, body_len);
    bool ok = false;
    if (err == ESP_OK) {
        int written = esp_http_client_write(client, body, body_len);
        if (written == body_len) {
            esp_http_client_fetch_headers(client);
            int code = esp_http_client_get_status_code(client);
            int total = 0;
            if (code == 200) {
                while (total < (int)resp_size - 1) {
                    int r = esp_http_client_read(client, resp_buf + total, (int)resp_size - 1 - total);
                    if (r <= 0) break;
                    total += r;
                }
                resp_buf[total] = '\0';
                if (total > 0) {
                    ok = parse_status_json(resp_buf, NULL, NULL, NULL);
                }
            }
        }
    }

    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    free(body);
    return ok;
}

// POST a batch of battery samples to osvaldo. Returns true on HTTP 200.
static bool http_push_battery(const char *body, size_t body_len)
{
    char url[96];
    snprintf(url, sizeof(url), "http://%s:%d/api/battery", BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT);

    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 4000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return false;

    esp_http_client_set_header(client, "Content-Type", "application/json");
    bool ok = false;
    if (esp_http_client_open(client, (int)body_len) == ESP_OK) {
        int written = esp_http_client_write(client, body, (int)body_len);
        if (written == (int)body_len) {
            esp_http_client_fetch_headers(client);
            ok = (esp_http_client_get_status_code(client) == 200);
            char drain[64];
            while (esp_http_client_read(client, drain, sizeof(drain)) > 0) {
            }
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

// Uploads pending battery history (batched to keep radio/HTTP overhead low).
static void maybe_upload_battery(char *buf, int64_t *last_upload_us, bool on_battery, bool force)
{
    if (!buf) return;
    int64_t now = esp_timer_get_time();
    uint32_t pending = buddy_batlog_pending_count();
    if (pending == 0) return;
    int64_t period_us = on_battery ? BATLOG_UPLOAD_EVERY_BATT_US : BATLOG_UPLOAD_EVERY_USB_US;
    // Include the first post-init observation with the boot record. Flush
    // immediately on panic or when entering night mode.
    if (!force && !*last_upload_us && pending < 2 && esp_reset_reason() != ESP_RST_PANIC) return;
    if (!force && *last_upload_us && now - *last_upload_us < period_us &&
        pending < BATLOG_UPLOAD_MAX &&
        (!buddy_batlog_urgent() || now - *last_upload_us < 30000000LL)) return;

    *last_upload_us = now;
    for (int i = 0; i < BATLOG_UPLOAD_BATCHES; i++) {
        uint32_t last_seq = 0;
        size_t len = buddy_batlog_build_upload(buf, BATLOG_UPLOAD_BUF_SIZE, BATLOG_UPLOAD_MAX, &last_seq);
        if (len == 0) break;
        bool ok = http_push_battery(buf, len);
        buddy_batlog_ack_upload(last_seq, ok);
        if (!ok) {
            ESP_LOGW(TAG, "Battery history upload failed (%lu pending)", (unsigned long)buddy_batlog_pending_count());
            break;
        }
    }
}

static bool is_running_on_battery(void)
{
    if (!buddy_power_is_ready()) return false;
    buddy_power_status_t pwr = {0};
    if (buddy_power_read(&pwr) != ESP_OK) return false;
    return (pwr.battery_connected && !pwr.vbus_in);
}

static void osvaldo_task(void *arg)
{
    (void)arg;
    char *resp_buf = heap_caps_malloc(OSVALDO_RESP_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!resp_buf) {
        resp_buf = malloc(OSVALDO_RESP_BUF_SIZE);
    }
    if (!resp_buf) {
        ESP_LOGE(TAG, "Failed to allocate HTTP response buffer");
        vTaskDelete(NULL);
        return;
    }

    char *batlog_buf = heap_caps_malloc(BATLOG_UPLOAD_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int64_t last_batlog_upload_us = 0;

    int fail_streak = 0;
    bool peer_warmed = false;

    while (1) {
        if (s_pause_req) {
            if (!s_paused_ack) {
                buddy_wifi_status_t wst_p = {0};
                buddy_ts_status_t tst_p = {0};
                buddy_wifi_get_status(&wst_p);
                buddy_tailscale_get_status(&tst_p);
                if (wst_p.state == BUDDY_WIFI_CONNECTED && tst_p.state == BUDDY_TS_CONNECTED &&
                    fail_streak == 0) {
                    maybe_upload_battery(batlog_buf, &last_batlog_upload_us, true, true);
                }
                peer_warmed = false;
                s_paused_ack = true;
                ESP_LOGI(TAG, "Osvaldo polling paused (Night Mode)");
                buddy_osvaldo_wake_cb_t wcb = s_wake_cb;
                if (wcb) wcb();
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            continue;
        }
        if (s_paused_ack) {
            s_paused_ack = false;
            last_batlog_upload_us = 0; // upload overnight batlog as soon as link comes back
            ESP_LOGI(TAG, "Osvaldo polling resumed");
        }

        buddy_wifi_status_t wst = {0};
        buddy_ts_status_t tst = {0};
        buddy_wifi_get_status(&wst);
        buddy_tailscale_get_status(&tst);

        if (wst.state != BUDDY_WIFI_CONNECTED || tst.state != BUDDY_TS_CONNECTED) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.reachable = false;
            xSemaphoreGive(s_lock);
            fail_streak = 0;
            peer_warmed = false;
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(3000));
            continue;
        }

        // Warm up WireGuard tunnel only on initial connect or after an error
        // (avoids an extra TCP handshake+teardown on every happy-path poll)
        if (!peer_warmed) {
            if (buddy_tailscale_ensure_peer_str(BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT, 3500) != ESP_OK) {
                fail_streak++;
                if (fail_streak >= 3) {
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_status.reachable = false;
                    xSemaphoreGive(s_lock);
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
                continue;
            }
            peer_warmed = true;
        }

        // Push pending project scope updates first
        bool dirty = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        dirty = s_scope_dirty;
        xSemaphoreGive(s_lock);
        if (dirty) {
            if (!http_push_scope(resp_buf, OSVALDO_RESP_BUF_SIZE)) {
                peer_warmed = false;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_scope_dirty = true; // retry next cycle
                xSemaphoreGive(s_lock);
            }
        }

        bool on_battery = is_running_on_battery();
        bool active_before = false;
        bool scope_pending = false;
        char sig_copy[40] = {0};
        xSemaphoreTake(s_lock, portMAX_DELAY);
        scope_pending = s_scope_dirty;
        active_before = (s_status.running > 0 || s_status.waiting > 0 || scope_pending);
        copy_str(sig_copy, sizeof(sig_copy), s_last_sig);
        xSemaphoreGive(s_lock);

        int lp_wait_s = 0;
        if (on_battery && !scope_pending && sig_copy[0] != '\0') {
            if (buddy_board_is_display_sleeping()) {
                lp_wait_s = OSVALDO_LONGPOLL_SLEEP_WAIT_S;
            } else if (active_before) {
                lp_wait_s = OSVALDO_LONGPOLL_WORK_WAIT_S;
            } else {
                lp_wait_s = OSVALDO_LONGPOLL_IDLE_WAIT_S;
            }
        }

        buddy_osvaldo_event_t alert_evt = BUDDY_OSVALDO_EVT_NONE;
        bool lp_supported = false;
        bool became_active = false;
        if (http_fetch_status(resp_buf, OSVALDO_RESP_BUF_SIZE, lp_wait_s, sig_copy,
                              &alert_evt, &lp_supported, &became_active)) {
            fail_streak = 0;
            if (alert_evt == BUDDY_OSVALDO_EVT_QUESTION) {
                ESP_LOGI(TAG, "Osvaldo event: pending question -> chime");
                buddy_audio_play_question_chime();
            } else if (alert_evt == BUDDY_OSVALDO_EVT_DONE) {
                ESP_LOGI(TAG, "Osvaldo event: thread completed -> celebration chime");
                buddy_audio_play_done_chime();
            } else if (alert_evt == BUDDY_OSVALDO_EVT_ERROR) {
                // No chime yet (phase 4 "voice"); the face shows it and the screen wakes
                ESP_LOGI(TAG, "Osvaldo event: run failed/interrupted");
            } else if (alert_evt == BUDDY_OSVALDO_EVT_NOTIFY) {
                buddy_osvaldo_notify_level_t lvl;
                bool silent;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                lvl = s_status.notify_level;
                silent = s_status.notify_silent;
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "Osvaldo event: notification (level %d%s)", (int)lvl, silent ? ", silent" : "");
                if (!silent) {
                    if (lvl == BUDDY_NOTIFY_OK) {
                        buddy_audio_play_done_chime();
                    } else if (lvl == BUDDY_NOTIFY_ERROR) {
                        buddy_audio_play_question_chime();
                    } else {
                        buddy_audio_play_chime();
                    }
                }
            }
            if (alert_evt != BUDDY_OSVALDO_EVT_NONE || became_active) {
                buddy_osvaldo_wake_cb_t wcb = s_wake_cb;
                if (wcb) wcb();
            }
            if (s_inbox_wanted && s_inbox_task) {
                bool stale = false;
                xSemaphoreTake(s_lock, portMAX_DELAY);
                // New signature, or a previous fetch failed while osvaldo was unreachable
                stale = (strcmp(s_inbox_sig, s_last_sig) != 0) ||
                        (s_inbox->state == BUDDY_INBOX_STATE_ERROR) ||
                        (s_inbox->state == BUDDY_INBOX_STATE_LOADING);
                xSemaphoreGive(s_lock);
                if (stale) xTaskNotifyGive(s_inbox_task);
            }
        } else {
            peer_warmed = false;
            fail_streak++;
            if (fail_streak >= 3) {
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_status.reachable = false;
                xSemaphoreGive(s_lock);
            }
        }

        if (fail_streak == 0) {
            maybe_upload_battery(batlog_buf, &last_batlog_upload_us, on_battery, false);
        }

        // Battery-aware polling interval
        bool active_work = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        active_work = (s_status.running > 0 || s_status.waiting > 0 || s_scope_dirty);
        xSemaphoreGive(s_lock);

        uint32_t wait_ms;
        if (on_battery && lp_wait_s > 0 && lp_supported) {
            // Server held the long-poll for us (wakes immediately on sig changes);
            // re-enter after a brief pause.
            wait_ms = OSVALDO_LONGPOLL_PAUSE_MS;
        } else if (active_work) {
            wait_ms = on_battery ? OSVALDO_POLL_BATT_BUSY_MS : OSVALDO_POLL_USB_BUSY_MS;
        } else if (on_battery) {
            // Older server without ?wait support: fall back to 20 s idle interval.
            wait_ms = OSVALDO_POLL_BATT_IDLE_MS;
        } else {
            wait_ms = OSVALDO_POLL_USB_IDLE_MS;
        }
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait_ms));
    }
}

static buddy_osvaldo_inbox_kind_t inbox_kind_from_str(const char *k)
{
    if (!k) return BUDDY_INBOX_DONE;
    if (strcmp(k, "question") == 0) return BUDDY_INBOX_QUESTION;
    if (strcmp(k, "approval") == 0) return BUDDY_INBOX_APPROVAL;
    if (strcmp(k, "auth") == 0) return BUDDY_INBOX_AUTH;
    if (strcmp(k, "error") == 0) return BUDDY_INBOX_ERROR;
    if (strcmp(k, "notify") == 0) return BUDDY_INBOX_NOTIFY;
    return BUDDY_INBOX_DONE;
}

static void inbox_set_state(buddy_osvaldo_inbox_state_t st)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_inbox->state != st) {
        s_inbox->state = st;
        s_inbox->gen++;
    }
    xSemaphoreGive(s_lock);
}

// GET (body == NULL) or POST a JSON body to an osvaldo path; the response body (any status)
// lands in buf. Returns the HTTP status (0 on transport error).
static int http_exchange_bin(const char *path, const void *body, size_t body_len, const char *content_type,
                             int timeout_ms, char *buf, size_t buf_size, int *out_len);

static int http_exchange(const char *path, const char *body, int timeout_ms,
                         char *buf, size_t buf_size, int *out_len)
{
    return http_exchange_bin(path, body, body ? strlen(body) : 0, "application/json",
                             timeout_ms, buf, buf_size, out_len);
}

static int http_exchange_bin(const char *path, const void *body, size_t body_len, const char *content_type,
                             int timeout_ms, char *buf, size_t buf_size, int *out_len)
{
    char url[96];
    snprintf(url, sizeof(url), "http://%s:%d%s", BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT, path);
    esp_http_client_config_t cfg = {
        .url = url,
        .method = body ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = timeout_ms,
    };
    *out_len = 0;
    buf[0] = '\0';
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return 0;
    if (body) esp_http_client_set_header(client, "Content-Type", content_type);
    if (esp_http_client_open(client, (int)body_len) != ESP_OK) {
        esp_http_client_cleanup(client);
        return 0;
    }
    // Large bodies (dictation audio, up to ~1 MB) go out in chunks
    const char *p = (const char *)body;
    size_t left = body ? body_len : 0;
    while (left > 0) {
        int chunk = (int)(left > 4096 ? 4096 : left);
        int w = esp_http_client_write(client, p, chunk);
        if (w <= 0) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return 0;
        }
        p += w;
        left -= (size_t)w;
    }
    esp_http_client_fetch_headers(client);
    int code = esp_http_client_get_status_code(client);
    int total = 0;
    while (total < (int)buf_size - 1) {
        int r = esp_http_client_read(client, buf + total, (int)buf_size - 1 - total);
        if (r <= 0) break;
        total += r;
    }
    buf[total] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    *out_len = total;
    return code;
}

static bool parse_inbox_json(const char *body, buddy_osvaldo_inbox_t *out, char *sig, size_t sig_len)
{
    cJSON *root = cJSON_Parse(body);
    if (!root) return false;
    const cJSON *j_items = cJSON_GetObjectItem(root, "items");
    const cJSON *j_count = cJSON_GetObjectItem(root, "count");
    const cJSON *j_sig = cJSON_GetObjectItem(root, "sig");
    if (!cJSON_IsArray(j_items)) {
        cJSON_Delete(root);
        return false;
    }
    memset(out, 0, sizeof(*out));
    const cJSON *it = NULL;
    cJSON_ArrayForEach(it, j_items) {
        if (out->item_count >= BUDDY_OSVALDO_INBOX_MAX) break;
        const cJSON *jid = cJSON_GetObjectItem(it, "id");
        if (!cJSON_IsString(jid)) continue;
        const cJSON *jti = cJSON_GetObjectItem(it, "title");
        const cJSON *jpr = cJSON_GetObjectItem(it, "project");
        const cJSON *jki = cJSON_GetObjectItem(it, "kind");
        const cJSON *jag = cJSON_GetObjectItem(it, "age_s");
        const cJSON *jtx = cJSON_GetObjectItem(it, "text");
        const cJSON *jkey = cJSON_GetObjectItem(it, "key");
        const cJSON *jlv = cJSON_GetObjectItem(it, "level");
        buddy_osvaldo_inbox_item_t *dst = &out->items[out->item_count++];
        copy_str(dst->id, sizeof(dst->id), jid->valuestring);
        copy_str(dst->key, sizeof(dst->key), cJSON_IsString(jkey) ? jkey->valuestring : "");
        copy_str(dst->title, sizeof(dst->title), cJSON_IsString(jti) ? jti->valuestring : "Thread");
        copy_str(dst->project, sizeof(dst->project), cJSON_IsString(jpr) ? jpr->valuestring : "");
        dst->kind = inbox_kind_from_str(cJSON_IsString(jki) ? jki->valuestring : NULL);
        dst->level = notify_level_from_str(cJSON_IsString(jlv) ? jlv->valuestring : NULL);
        dst->age_s = (cJSON_IsNumber(jag) && jag->valueint > 0) ? (uint32_t)jag->valueint : 0;
        copy_str(dst->text, sizeof(dst->text), cJSON_IsString(jtx) ? jtx->valuestring : "");
    }
    int count = cJSON_IsNumber(j_count) ? j_count->valueint : (int)out->item_count;
    out->count = (uint16_t)(count < 0 ? 0 : (count > 999 ? 999 : count));
    copy_str(sig, sig_len, cJSON_IsString(j_sig) ? j_sig->valuestring : "");
    cJSON_Delete(root);
    return true;
}

// ---------------- Request answering ----------------

static const char *json_str(const cJSON *obj, const char *name)
{
    const cJSON *j = cJSON_GetObjectItem(obj, name);
    return cJSON_IsString(j) ? j->valuestring : "";
}

// Applies a result only if the UI still wants this thread's request (it may have moved on).
static void req_finish(const char *key, buddy_osvaldo_req_state_t st, const char *err,
                       const buddy_osvaldo_request_t *loaded)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (strcmp(s_req->key, key) == 0 && s_req_action == REQ_ACT_NONE) {
        uint32_t gen = s_req->gen;
        if (loaded) *s_req = *loaded;
        s_req->state = st;
        s_req->gen = gen + 1;
        copy_str(s_req->error, sizeof(s_req->error), err ? err : "");
    }
    xSemaphoreGive(s_lock);
}

static bool parse_request_json(const char *body, const char *key, buddy_osvaldo_request_t *out, bool *answerable)
{
    cJSON *root = cJSON_Parse(body);
    if (!root) return false;
    memset(out, 0, sizeof(*out));
    copy_str(out->key, sizeof(out->key), key);
    copy_str(out->req_key, sizeof(out->req_key), json_str(root, "req_key"));
    out->approval = (strcmp(json_str(root, "kind"), "approval") == 0);
    copy_str(out->prompt, sizeof(out->prompt), json_str(root, "prompt"));
    out->voice = cJSON_IsTrue(cJSON_GetObjectItem(root, "voice")) && out->req_key[0] != '\0';
    const cJSON *j_ans = cJSON_GetObjectItem(root, "answerable");
    *answerable = cJSON_IsTrue(j_ans) && out->req_key[0] != '\0';

    const cJSON *q = NULL;
    cJSON_ArrayForEach(q, cJSON_GetObjectItem(root, "questions")) {
        if (out->question_count >= BUDDY_OSVALDO_REQ_MAX_Q) {
            *answerable = false;  // never send a partial answer set
            break;
        }
        buddy_osvaldo_req_question_t *dq = &out->questions[out->question_count++];
        copy_str(dq->header, sizeof(dq->header), json_str(q, "header"));
        copy_str(dq->question, sizeof(dq->question), json_str(q, "question"));
        dq->multi = cJSON_IsTrue(cJSON_GetObjectItem(q, "multi"));
        const cJSON *o = NULL;
        cJSON_ArrayForEach(o, cJSON_GetObjectItem(q, "options")) {
            if (dq->option_count >= BUDDY_OSVALDO_REQ_MAX_OPT) {
                *answerable = false;
                break;
            }
            buddy_osvaldo_req_option_t *dopt = &dq->options[dq->option_count++];
            copy_str(dopt->label, sizeof(dopt->label), json_str(o, "label"));
            copy_str(dopt->desc, sizeof(dopt->desc), json_str(o, "desc"));
        }
        if (dq->option_count == 0) *answerable = false;
    }
    if (!out->approval && out->question_count == 0) *answerable = false;
    out->options = *answerable && !out->approval;
    cJSON_Delete(root);
    return true;
}

static void request_load(const char *key, char *buf, size_t buf_size, buddy_osvaldo_request_t *tmp)
{
    char path[48];
    snprintf(path, sizeof(path), "/api/request/%s", key);
    int len = 0;
    int code = http_exchange(path, NULL, 5000, buf, buf_size, &len);
    bool answerable = false;
    if (code == 200 && len > 0 && parse_request_json(buf, key, tmp, &answerable)) {
        // A free-text question is still answerable here by voice
        req_finish(key, (answerable || tmp->voice) ? BUDDY_REQ_READY : BUDDY_REQ_UNANSWERABLE, NULL, tmp);
    } else if (code == 404) {
        req_finish(key, BUDDY_REQ_GONE, NULL, NULL);
    } else {
        ESP_LOGW(TAG, "Request fetch failed (HTTP %d, %d bytes)", code, len);
        req_finish(key, BUDDY_REQ_ERROR, code ? "osvaldo no pudo leerla" : "Sin conexion con osvaldo", NULL);
    }
}

static void request_send(const char *key, const char *req_key, const uint8_t *picks, uint8_t pick_count,
                         int8_t decision, char *buf, size_t buf_size)
{
    cJSON *req = cJSON_CreateObject();
    if (!req) {
        req_finish(key, BUDDY_REQ_ERROR, "Sin memoria", NULL);
        return;
    }
    cJSON_AddStringToObject(req, "key", key);
    cJSON_AddStringToObject(req, "req_key", req_key);
    if (decision >= 0) {
        cJSON_AddStringToObject(req, "decision", decision ? "accept" : "decline");
    } else {
        cJSON *answers = cJSON_AddArrayToObject(req, "answers");
        for (uint8_t i = 0; answers && i < pick_count; i++) {
            cJSON *one = cJSON_CreateArray();
            for (int b = 0; one && b < BUDDY_OSVALDO_REQ_MAX_OPT; b++) {
                if (picks[i] & (1u << b)) cJSON_AddItemToArray(one, cJSON_CreateNumber(b));
            }
            cJSON_AddItemToArray(answers, one);
        }
    }
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        req_finish(key, BUDDY_REQ_ERROR, "Sin memoria", NULL);
        return;
    }
    int len = 0;
    // The server relays to T3 over a WebSocket (up to ~10 s)
    int code = http_exchange("/api/respond", body, 15000, buf, buf_size, &len);
    free(body);

    char err[48] = {0};
    if (len > 0) {
        cJSON *root = cJSON_Parse(buf);
        if (root) {
            copy_str(err, sizeof(err), json_str(root, "error"));
            cJSON_Delete(root);
        }
    }
    switch (code) {
    case 200: req_finish(key, BUDDY_REQ_SENT, NULL, NULL); break;
    case 404: req_finish(key, BUDDY_REQ_GONE, NULL, NULL); break;
    case 409: req_finish(key, BUDDY_REQ_STALE, NULL, NULL); break;
    case 422: req_finish(key, BUDDY_REQ_UNANSWERABLE, NULL, NULL); break;
    case 403: req_finish(key, BUDDY_REQ_ERROR, "osvaldo no reconoce a minivaldo", NULL); break;
    case 0:   req_finish(key, BUDDY_REQ_ERROR, "Sin conexion con osvaldo", NULL); break;
    default:
        ESP_LOGW(TAG, "Respond failed (HTTP %d): %s", code, err);
        req_finish(key, BUDDY_REQ_ERROR, err[0] ? err : "T3 no acepto la respuesta", NULL);
        break;
    }
    if (code == 200) {
        ESP_LOGI(TAG, "Answered %s from the device", decision >= 0 ? "approval" : "question");
        if (s_task) xTaskNotifyGive(s_task);  // pick up the new status (and inbox) soon
    }
}

// Runs a pending load/send. Returns true if it did a load (the caller skips the inbox fetch).
static bool request_process(char *buf, size_t buf_size, buddy_osvaldo_request_t *tmp)
{
    char key[16];
    char req_key[16];
    uint8_t picks[BUDDY_OSVALDO_REQ_MAX_Q];
    uint8_t pick_count;
    int8_t decision;
    bool reachable;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    req_action_t act = s_req_action;
    s_req_action = REQ_ACT_NONE;
    copy_str(key, sizeof(key), s_req->key);
    copy_str(req_key, sizeof(req_key), s_req->req_key);
    memcpy(picks, s_req_picks, sizeof(picks));
    pick_count = s_req_pick_count;
    decision = s_req_decision;
    reachable = s_status.reachable;
    xSemaphoreGive(s_lock);

    if (act == REQ_ACT_NONE || key[0] == '\0') return false;
    if (!reachable) {
        req_finish(key, BUDDY_REQ_ERROR, "Sin conexion con osvaldo", NULL);
        return act == REQ_ACT_LOAD;
    }
    if (act == REQ_ACT_LOAD) {
        request_load(key, buf, buf_size, tmp);
        return true;
    }
    request_send(key, req_key, picks, pick_count, decision, buf, buf_size);
    return false;
}

// ---------------- Dictation ----------------

static void voice_finish(const char *key, buddy_osvaldo_voice_state_t st, const char *voice_id,
                         const char *text, const char *err)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (strcmp(s_voice->key, key) == 0 && s_voice_action == VOICE_ACT_NONE) {
        s_voice->state = st;
        s_voice->gen++;
        if (voice_id) copy_str(s_voice->voice_id, sizeof(s_voice->voice_id), voice_id);
        if (text) copy_str(s_voice->text, sizeof(s_voice->text), text);
        copy_str(s_voice->error, sizeof(s_voice->error), err ? err : "");
    }
    xSemaphoreGive(s_lock);
}

static const char *voice_http_error(int code, const char *server_err)
{
    if (code == 0) return "Sin conexion con osvaldo";
    if (code == 403) return "osvaldo no reconoce a minivaldo";
    if (code == 404) return "Ya no esta en pendientes";
    if (code == 409) return "La pregunta cambio";
    if (code == 410) return "El dictado expiro";
    return (server_err && server_err[0]) ? server_err : "osvaldo no pudo enviarlo";
}

// Returns true if it did something (the caller skips the inbox fetch this round).
static bool voice_process(char *buf, size_t buf_size)
{
    char key[16];
    char voice_id[16];
    char req_key[16];
    char project[64];
    const int16_t *pcm;
    size_t samples;
    voice_target_t target;
    bool reachable;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    voice_action_t act = s_voice_action;
    s_voice_action = VOICE_ACT_NONE;
    copy_str(key, sizeof(key), s_voice->key);
    copy_str(voice_id, sizeof(voice_id), s_voice->voice_id);
    copy_str(req_key, sizeof(req_key), s_voice_req_key);
    pcm = s_voice_pcm;
    samples = s_voice_samples;
    copy_str(project, sizeof(project), s_voice_project);
    target = s_voice_target;
    reachable = s_status.reachable;
    xSemaphoreGive(s_lock);

    if (act == VOICE_ACT_NONE || key[0] == '\0') return false;
    if (!reachable) {
        voice_finish(key, BUDDY_VOICE_ERROR, NULL, NULL, "Sin conexion con osvaldo");
        return true;
    }

    int len = 0;
    char err[48] = {0};
    if (act == VOICE_ACT_TRANSCRIBE) {
        int64_t t0 = esp_timer_get_time();
        // T3 transcribes on osvaldo's CPU: ~10 s per 30 s window, plus the upload
        int code = http_exchange_bin("/api/voice/transcribe", pcm, samples * sizeof(int16_t),
                                     "application/octet-stream", 60000, buf, buf_size, &len);
        ESP_LOGI(TAG, "Dictation: %u samples -> HTTP %d in %lld ms", (unsigned)samples, code,
                 (long long)((esp_timer_get_time() - t0) / 1000));
        cJSON *root = (len > 0) ? cJSON_Parse(buf) : NULL;
        if (root) copy_str(err, sizeof(err), json_str(root, "error"));
        if (code == 200 && root) {
            const char *text = json_str(root, "text");
            if (text[0]) {
                voice_finish(key, BUDDY_VOICE_REVIEW, json_str(root, "voice_id"), text, NULL);
            } else {
                voice_finish(key, BUDDY_VOICE_EMPTY, "", "", NULL);
            }
        } else {
            voice_finish(key, BUDDY_VOICE_ERROR, NULL, NULL,
                         code == 0 ? "Sin conexion con osvaldo" : (err[0] ? err : "No se pudo transcribir"));
        }
        if (root) cJSON_Delete(root);
        return true;
    }

    cJSON *req = cJSON_CreateObject();
    if (!req) {
        voice_finish(key, BUDDY_VOICE_ERROR, NULL, NULL, "Sin memoria");
        return true;
    }
    cJSON_AddStringToObject(req, "key", key);
    cJSON_AddStringToObject(req, "voice_id", voice_id);
    static const char *const targets[] = { "message", "answer", "new" };
    cJSON_AddStringToObject(req, "target", targets[target]);
    if (target == VOICE_TO_ANSWER) cJSON_AddStringToObject(req, "req_key", req_key);
    if (target == VOICE_TO_NEW) cJSON_AddStringToObject(req, "project", project);
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (!body) {
        voice_finish(key, BUDDY_VOICE_ERROR, NULL, NULL, "Sin memoria");
        return true;
    }
    // A new thread waits for T3 to create its worktree (server gives up after 40 s)
    int code = http_exchange("/api/voice/send", body, target == VOICE_TO_NEW ? 50000 : 15000, buf, buf_size, &len);
    free(body);
    if (len > 0) {
        cJSON *root = cJSON_Parse(buf);
        if (root) {
            copy_str(err, sizeof(err), json_str(root, "error"));
            cJSON_Delete(root);
        }
    }
    if (code == 200) {
        ESP_LOGI(TAG, "Dictated %s sent", targets[target]);
        voice_finish(key, BUDDY_VOICE_SENT, NULL, NULL, NULL);
        if (s_task) xTaskNotifyGive(s_task);
    } else {
        ESP_LOGW(TAG, "Dictation send failed (HTTP %d): %s", code, err);
        voice_finish(key, BUDDY_VOICE_ERROR, NULL, NULL,
                     (target == VOICE_TO_NEW && code != 0 && code != 403 && err[0]) ? err : voice_http_error(code, err));
    }
    return true;
}

// Returns true if it did something.
static bool dismiss_one_key(const char *key, char *buf, size_t buf_size)
{
    char body[48];
    snprintf(body, sizeof(body), "{\"key\":\"%s\"}", key);
    int len = 0;
    int code = http_exchange("/api/notify/dismiss", body, 5000, buf, buf_size, &len);
    if (code != 200 && code != 404) {
        ESP_LOGW(TAG, "Notification dismiss failed (HTTP %d)", code);
        return false;
    }
    // Gone on osvaldo (404: already dismissed or expired): drop it from the local inbox now
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (size_t i = 0; s_inbox && i < s_inbox->item_count; i++) {
        if (s_inbox->items[i].kind == BUDDY_INBOX_NOTIFY && strcmp(s_inbox->items[i].key, key) == 0) {
            memmove(&s_inbox->items[i], &s_inbox->items[i + 1],
                    (s_inbox->item_count - i - 1) * sizeof(s_inbox->items[0]));
            s_inbox->item_count--;
            if (s_inbox->count > 0) s_inbox->count--;
            if (s_status.notes > 0) s_status.notes--;
            s_inbox->gen++;
            break;
        }
    }
    xSemaphoreGive(s_lock);
    return true;
}

static bool dismiss_process(char *buf, size_t buf_size)
{
    char key[16];
    bool all = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(key, sizeof(key), s_dismiss_key);
    s_dismiss_key[0] = '\0';
    all = s_dismiss_all;
    s_dismiss_all = false;
    bool reachable = s_status.reachable;
    xSemaphoreGive(s_lock);
    if (!reachable || (!all && key[0] == '\0')) return false;

    if (key[0] != '\0') {
        dismiss_one_key(key, buf, buf_size);
    }
    if (all) {
        char keys[BUDDY_OSVALDO_INBOX_MAX][16];
        size_t n = 0;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (size_t i = 0; s_inbox && i < s_inbox->item_count && n < BUDDY_OSVALDO_INBOX_MAX; i++) {
            if (s_inbox->items[i].kind == BUDDY_INBOX_NOTIFY && s_inbox->items[i].key[0] != '\0') {
                copy_str(keys[n], sizeof(keys[n]), s_inbox->items[i].key);
                n++;
            }
        }
        xSemaphoreGive(s_lock);
        for (size_t i = 0; i < n; i++) {
            if (!dismiss_one_key(keys[i], buf, buf_size)) break;
        }
    }
    return true;
}

static void inbox_task(void *arg)
{
    (void)arg;
    char *buf = heap_caps_malloc(OSVALDO_INBOX_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    buddy_osvaldo_inbox_t *tmp = heap_caps_calloc(1, sizeof(*tmp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    buddy_osvaldo_request_t *req_tmp = heap_caps_calloc(1, sizeof(*req_tmp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf || !tmp || !req_tmp) {
        ESP_LOGE(TAG, "Inbox: out of memory");
        free(buf);
        free(tmp);
        free(req_tmp);
        s_inbox_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    while (1) {
        ulTaskNotifyTake(pdTRUE, s_inbox_wanted ? pdMS_TO_TICKS(OSVALDO_INBOX_REFRESH_MS) : portMAX_DELAY);
        // A loaded request is fresher than the inbox; the status task re-notifies if it is stale
        if (voice_process(buf, OSVALDO_INBOX_BUF_SIZE) || dismiss_process(buf, OSVALDO_INBOX_BUF_SIZE)) {
            xTaskNotifyGive(s_inbox_task);  // run any request action queued meanwhile
            continue;
        }
        if (request_process(buf, OSVALDO_INBOX_BUF_SIZE, req_tmp)) continue;
        if (!s_inbox_wanted) continue;

        bool reachable = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        reachable = s_status.reachable;
        if (s_inbox->state == BUDDY_INBOX_STATE_IDLE) {
            s_inbox->state = BUDDY_INBOX_STATE_LOADING;
            s_inbox->gen++;
        }
        xSemaphoreGive(s_lock);
        if (!reachable) {
            inbox_set_state(BUDDY_INBOX_STATE_ERROR);
            continue;  // the status task notifies us once osvaldo answers again
        }

        int len = 0;
        int code = http_exchange("/api/inbox", NULL, 5000, buf, OSVALDO_INBOX_BUF_SIZE, &len);
        if (code == 404) {
            inbox_set_state(BUDDY_INBOX_STATE_UNSUPPORTED);
            continue;
        }
        char sig[40] = {0};
        if (code != 200 || len <= 0 || !parse_inbox_json(buf, tmp, sig, sizeof(sig))) {
            ESP_LOGW(TAG, "Inbox fetch failed (HTTP %d, %d bytes)", code, len);
            inbox_set_state(BUDDY_INBOX_STATE_ERROR);
            continue;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        tmp->state = BUDDY_INBOX_STATE_OK;
        tmp->gen = s_inbox->gen + 1;
        *s_inbox = *tmp;
        copy_str(s_inbox_sig, sizeof(s_inbox_sig), sig);
        xSemaphoreGive(s_lock);
    }
}

void buddy_osvaldo_set_inbox_wanted(bool wanted)
{
    bool was = s_inbox_wanted;
    s_inbox_wanted = wanted;
    if (wanted && !was && s_inbox_task) {
        xTaskNotifyGive(s_inbox_task);  // fetch right away when the page opens
    }
}

static void request_kick(void)
{
    if (s_inbox_task) xTaskNotifyGive(s_inbox_task);
}

void buddy_osvaldo_request_load(const char *key)
{
    if (!s_lock || !s_req || !key || key[0] == '\0') return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t gen = s_req->gen;
    memset(s_req, 0, sizeof(*s_req));
    copy_str(s_req->key, sizeof(s_req->key), key);
    s_req->state = BUDDY_REQ_LOADING;
    s_req->gen = gen + 1;
    s_req_action = REQ_ACT_LOAD;
    xSemaphoreGive(s_lock);
    request_kick();
}

void buddy_osvaldo_request_clear(void)
{
    if (!s_lock || !s_req) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_req->key[0] = '\0';           // late results for the old thread are dropped
    s_req->state = BUDDY_REQ_IDLE;
    s_req->gen++;
    s_req_action = REQ_ACT_NONE;
    xSemaphoreGive(s_lock);
}

void buddy_osvaldo_get_request(buddy_osvaldo_request_t *out)
{
    if (!out) return;
    if (!s_lock || !s_req) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = *s_req;
    xSemaphoreGive(s_lock);
}

static bool request_queue_send(const uint8_t *picks, size_t count, int8_t decision)
{
    if (!s_lock || !s_req) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool shape_ok = (decision >= 0) ? s_req->approval
                                    : (s_req->options && count == s_req->question_count && count > 0);
    if (s_req->state == BUDDY_REQ_READY && shape_ok) {
        memset(s_req_picks, 0, sizeof(s_req_picks));
        if (picks) memcpy(s_req_picks, picks, count);
        s_req_pick_count = (uint8_t)count;
        s_req_decision = decision;
        s_req->state = BUDDY_REQ_SENDING;
        s_req->gen++;
        s_req_action = REQ_ACT_SEND;
        ok = true;
    }
    xSemaphoreGive(s_lock);
    if (ok) request_kick();
    return ok;
}

bool buddy_osvaldo_request_answer(const uint8_t *picks, size_t count)
{
    if (!picks || count > BUDDY_OSVALDO_REQ_MAX_Q) return false;
    for (size_t i = 0; i < count; i++) {
        if (picks[i] == 0) return false;
    }
    return request_queue_send(picks, count, -1);
}

bool buddy_osvaldo_request_decide(bool accept)
{
    return request_queue_send(NULL, 0, accept ? 1 : 0);
}

void buddy_osvaldo_voice_transcribe(const char *key, const int16_t *pcm, size_t samples)
{
    if (!s_lock || !s_voice || !key || key[0] == '\0') return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    uint32_t gen = s_voice->gen;
    memset(s_voice, 0, sizeof(*s_voice));
    copy_str(s_voice->key, sizeof(s_voice->key), key);
    s_voice->gen = gen + 1;
    if (pcm && samples > 0) {
        s_voice->state = BUDDY_VOICE_TRANSCRIBING;
        s_voice_pcm = pcm;
        s_voice_samples = samples;
        s_voice_action = VOICE_ACT_TRANSCRIBE;
    } else {
        s_voice->state = BUDDY_VOICE_EMPTY;
    }
    xSemaphoreGive(s_lock);
    request_kick();
}

bool buddy_osvaldo_voice_send(bool as_answer, const char *req_key)
{
    if (!s_lock || !s_voice) return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_voice->state == BUDDY_VOICE_REVIEW && s_voice->voice_id[0] && (!as_answer || (req_key && req_key[0]))) {
        s_voice_target = as_answer ? VOICE_TO_ANSWER : VOICE_TO_MESSAGE;
        copy_str(s_voice_req_key, sizeof(s_voice_req_key), as_answer ? req_key : "");
        s_voice->state = BUDDY_VOICE_SENDING;
        s_voice->gen++;
        s_voice_action = VOICE_ACT_SEND;
        ok = true;
    }
    xSemaphoreGive(s_lock);
    if (ok) request_kick();
    return ok;
}

bool buddy_osvaldo_voice_send_new(const char *project_id)
{
    if (!s_lock || !s_voice || !project_id || project_id[0] == '\0') return false;
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_voice->state == BUDDY_VOICE_REVIEW && s_voice->voice_id[0]) {
        s_voice_target = VOICE_TO_NEW;
        copy_str(s_voice_project, sizeof(s_voice_project), project_id);
        s_voice_req_key[0] = '\0';
        s_voice->state = BUDDY_VOICE_SENDING;
        s_voice->gen++;
        s_voice_action = VOICE_ACT_SEND;
        ok = true;
    }
    xSemaphoreGive(s_lock);
    if (ok) request_kick();
    return ok;
}

void buddy_osvaldo_notify_dismiss(const char *key)
{
    if (!s_lock || !key || key[0] == '\0') return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_str(s_dismiss_key, sizeof(s_dismiss_key), key);
    xSemaphoreGive(s_lock);
    request_kick();
}

void buddy_osvaldo_notify_dismiss_all(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_dismiss_all = true;
    xSemaphoreGive(s_lock);
    request_kick();
}

void buddy_osvaldo_voice_clear(void)
{
    if (!s_lock || !s_voice) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_voice->key[0] = '\0';         // late results are dropped
    s_voice->state = BUDDY_VOICE_IDLE;
    s_voice->gen++;
    s_voice_action = VOICE_ACT_NONE;
    s_voice_pcm = NULL;
    xSemaphoreGive(s_lock);
}

void buddy_osvaldo_get_voice(buddy_osvaldo_voice_t *out)
{
    if (!out) return;
    if (!s_lock || !s_voice) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = *s_voice;
    xSemaphoreGive(s_lock);
}

void buddy_osvaldo_get_inbox(buddy_osvaldo_inbox_t *out)
{
    if (!out) return;
    if (!s_lock || !s_inbox) {
        memset(out, 0, sizeof(*out));
        return;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = *s_inbox;
    xSemaphoreGive(s_lock);
}

esp_err_t buddy_osvaldo_init(void)
{
    if (s_lock) return ESP_OK;

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        osvaldo_task, "buddy_osvaldo", 6144, NULL, 3, &s_task, 0, MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(osvaldo_task, "buddy_osvaldo", 5120, NULL, 3, &s_task, 0);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start osvaldo monitor task");
        return ESP_ERR_NO_MEM;
    }

    s_inbox = heap_caps_calloc(1, sizeof(*s_inbox), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_req = heap_caps_calloc(1, sizeof(*s_req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_voice = heap_caps_calloc(1, sizeof(*s_voice), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_inbox && s_req && s_voice) {
        if (xTaskCreatePinnedToCoreWithCaps(inbox_task, "buddy_inbox", 5120, NULL, 2, &s_inbox_task, 0,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            s_inbox_task = NULL;
            ESP_LOGW(TAG, "Inbox task not started; Osvaldo inbox disabled");
        }
    }

    ESP_LOGI(TAG, "Osvaldo T3 Code monitor started (%s:%d)", BUDDY_TS_OSVALDO_IP, BUDDY_OSVALDO_PORT);
    return ESP_OK;
}

void buddy_osvaldo_get_status(buddy_osvaldo_status_t *out)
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

bool buddy_osvaldo_is_busy(void)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = s_status.reachable && (s_status.running > 0 || s_status.waiting > 0);
    xSemaphoreGive(s_lock);
    return busy;
}

void buddy_osvaldo_set_all_projects(bool all_projects)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.all_projects = all_projects;
    if (all_projects) {
        for (size_t i = 0; i < s_status.project_count; i++) {
            s_status.projects[i].enabled = true;
        }
    }
    s_status.projects_gen++;
    s_scope_dirty = true;
    xSemaphoreGive(s_lock);

    if (s_task) xTaskNotifyGive(s_task);
}

void buddy_osvaldo_toggle_project(const char *project_id)
{
    if (!s_lock || !project_id || project_id[0] == '\0') return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.all_projects) {
        // Switching from All Projects to custom: keep all others enabled, toggle the chosen one off
        s_status.all_projects = false;
        for (size_t i = 0; i < s_status.project_count; i++) {
            s_status.projects[i].enabled = (strcmp(s_status.projects[i].id, project_id) != 0);
        }
    } else {
        for (size_t i = 0; i < s_status.project_count; i++) {
            if (strcmp(s_status.projects[i].id, project_id) == 0) {
                s_status.projects[i].enabled = !s_status.projects[i].enabled;
                break;
            }
        }
    }
    s_status.projects_gen++;
    s_scope_dirty = true;
    xSemaphoreGive(s_lock);

    if (s_task) xTaskNotifyGive(s_task);
}

void buddy_osvaldo_register_wake_cb(buddy_osvaldo_wake_cb_t cb)
{
    s_wake_cb = cb;
}

void buddy_osvaldo_set_paused(bool paused)
{
    s_pause_req = paused;
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

bool buddy_osvaldo_is_paused(void)
{
    return s_pause_req && s_paused_ack;
}
