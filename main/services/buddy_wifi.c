#include "buddy_wifi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"
#include "nvs.h"

static const char *TAG = "buddy_wifi";

#define NVS_NS_WIFI        "buddy_wifi"
#define NVS_NS_WIFI_LEGACY "winton_wifi"
#define NVS_KEY_NETS       "nets"   // blob: saved_net_t[count], MRU order
#define NVS_KEY_SSID       "ssid"   // single-network keys (<= v0.4.8), mirrored with MRU[0] for OTA rollback
#define NVS_KEY_PASS       "pass"
#define MAX_NET_CBS        4
#ifdef CONFIG_BUDDY_AP_SSID
#define PORTAL_AP_SSID     CONFIG_BUDDY_AP_SSID
#else
#define PORTAL_AP_SSID     "BuddyOS-Setup"
#endif

#define PENDING_MAX_TRIES  3        // attempts for a new/manual network before falling back to saved ones
#define NEXT_CAND_DELAY_MS 400      // pause before trying the next visible saved network

// ---------------- Saved networks (multi-SSID) ----------------
//
// Up to BUDDY_WIFI_MAX_SAVED networks live in NVS in most-recently-used order. When the
// station is not connected, an "auto round" scans once, ranks the saved networks that are
// visible by RSSI and tries them in that order. If none is visible (hidden SSID, missed
// beacons) it tries MRU[0] blindly. A manual connect is "pending" until it gets an IP; only
// then is it saved, so a mistyped password never replaces a working one.

typedef struct {
    char ssid[33];
    char pass[65];
} saved_net_t;

typedef struct {
    saved_net_t saved[BUDDY_WIFI_MAX_SAVED];
    char cand[BUDDY_WIFI_MAX_SAVED][33];
} wifi_store_t;

static wifi_store_t *s_store = NULL;      // PSRAM: keeps passwords and round state off internal SRAM
static size_t s_saved_count = 0;
static size_t s_cand_count = 0;
static size_t s_cand_pos = 0;

static SemaphoreHandle_t s_lock = NULL;
static SemaphoreHandle_t s_nvs_lock = NULL;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static esp_timer_handle_t s_reconn_timer = NULL;

static buddy_wifi_status_t s_status = {0};
static buddy_wifi_ap_t s_scan_aps[BUDDY_WIFI_MAX_SCAN_APS];
static size_t s_scan_count = 0;

static buddy_wifi_portal_status_t s_portal = {0};
static char s_portal_prefill_ssid[33] = {0};
static httpd_handle_t s_portal_httpd = NULL;
static volatile bool s_dns_running = false;
static int s_dns_sock = -1;
static TaskHandle_t s_dns_task = NULL;
static int s_ap_client_cnt = 0;

// Network currently being attempted / connected
static char s_target_ssid[33] = {0};
static char s_target_pass[65] = {0};

// Manual connect waiting for its first IP
static bool s_pending_active = false;
static bool s_pending_save = false;
static uint8_t s_pending_fails = 0;
static char s_pending_ssid[33] = {0};
static char s_pending_pass[65] = {0};

static bool s_auto_scan = false;       // current scan was started by the auto round
static bool s_manual_busy = false;     // a connect/forget worker is reconfiguring the STA
static bool s_expect_leave = false;    // we called esp_wifi_disconnect() ourselves
static bool s_sntp_started = false;
static bool s_wifi_started = false;
static bool s_suspended = false;
static bool s_resume_pending = false;
static bool s_max_ps = false;
static int s_awake_holds = 0;
static uint32_t s_retry_count = 0;

static buddy_wifi_net_cb_t s_net_cbs[MAX_NET_CBS] = {0};
static size_t s_net_cb_count = 0;

static void auto_step(void);
static void schedule_reconnect(void);

typedef struct {
    bool connected;
    char ip[16];
} net_cb_msg_t;

static void net_cb_worker_task(void *arg)
{
    net_cb_msg_t *msg = (net_cb_msg_t *)arg;
    for (size_t i = 0; i < s_net_cb_count; i++) {
        if (s_net_cbs[i]) {
            s_net_cbs[i](msg->connected, msg->ip);
        }
    }
    free(msg);
    vTaskDelete(NULL);
}

static void notify_net_cbs(bool connected, const char *ip_str)
{
    net_cb_msg_t *msg = calloc(1, sizeof(net_cb_msg_t));
    if (!msg) return;
    msg->connected = connected;
    if (ip_str) {
        strlcpy(msg->ip, ip_str, sizeof(msg->ip));
    }
    if (xTaskCreatePinnedToCore(net_cb_worker_task, "wifi_net_cb", 6144, msg, 4, NULL, 0) != pdPASS) {
        free(msg);
    }
}

static void start_sntp_once(void)
{
    if (s_sntp_started) return;
    s_sntp_started = true;

    // Chile continental (America/Santiago): UTC-4 winter, UTC-3 summer
    // DST starts 1st Saturday of September 24:00, ends 1st Saturday of April 24:00.
    setenv("TZ", "CLT4CLST,M9.1.6/24,M4.1.6/24", 1);
    tzset();

    esp_sntp_config_t cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    esp_netif_sntp_init(&cfg);
    ESP_LOGI(TAG, "SNTP time sync started (pool.ntp.org, TZ=America/Santiago)");
}

// ---------------- Saved-list helpers (caller holds s_lock) ----------------

static int saved_find_locked(const char *ssid)
{
    if (!ssid || ssid[0] == '\0') return -1;
    for (size_t i = 0; i < s_saved_count; i++) {
        if (strcmp(s_store->saved[i].ssid, ssid) == 0) return (int)i;
    }
    return -1;
}

static void round_reset_locked(void)
{
    s_cand_count = 0;
    s_cand_pos = 0;
}

static void saved_changed_locked(void)
{
    s_status.saved_count = (uint8_t)s_saved_count;
    s_status.has_saved_creds = (s_saved_count > 0);
    s_status.saved_gen++;
    round_reset_locked();
}

// Inserts or moves `ssid` to the front (MRU). Evicts the least recently used entry when full.
// Returns true if the list changed.
static bool saved_upsert_front_locked(const char *ssid, const char *pass)
{
    int idx = saved_find_locked(ssid);
    if (idx == 0 && strcmp(s_store->saved[0].pass, pass ? pass : "") == 0) {
        return false;
    }
    size_t shift_len;
    if (idx > 0) {
        shift_len = (size_t)idx;
    } else if (idx < 0) {
        if (s_saved_count < BUDDY_WIFI_MAX_SAVED) s_saved_count++;
        shift_len = s_saved_count - 1;
    } else {
        shift_len = 0;
    }
    if (shift_len > 0) {
        memmove(&s_store->saved[1], &s_store->saved[0], shift_len * sizeof(saved_net_t));
    }
    memset(&s_store->saved[0], 0, sizeof(saved_net_t));
    strlcpy(s_store->saved[0].ssid, ssid, sizeof(s_store->saved[0].ssid));
    strlcpy(s_store->saved[0].pass, pass ? pass : "", sizeof(s_store->saved[0].pass));
    return true;
}

static bool saved_remove_locked(const char *ssid)
{
    int idx = saved_find_locked(ssid);
    if (idx < 0) return false;
    size_t tail = s_saved_count - (size_t)idx - 1;
    if (tail > 0) {
        memmove(&s_store->saved[idx], &s_store->saved[idx + 1], tail * sizeof(saved_net_t));
    }
    s_saved_count--;
    memset(&s_store->saved[s_saved_count], 0, sizeof(saved_net_t));
    return true;
}

static bool auto_enabled_locked(void)
{
    return s_saved_count > 0 || s_pending_active;
}

static void set_target_locked(const char *ssid, const char *pass)
{
    strlcpy(s_target_ssid, ssid, sizeof(s_target_ssid));
    strlcpy(s_target_pass, pass ? pass : "", sizeof(s_target_pass));
    strlcpy(s_status.ssid, ssid, sizeof(s_status.ssid));
    s_status.state = BUDDY_WIFI_CONNECTING;
}

// Pops the next candidate of the current round that is still saved. Returns false when exhausted.
static bool next_candidate_locked(void)
{
    while (s_cand_pos < s_cand_count) {
        int idx = saved_find_locked(s_store->cand[s_cand_pos++]);
        if (idx >= 0) {
            set_target_locked(s_store->saved[idx].ssid, s_store->saved[idx].pass);
            return true;
        }
    }
    return false;
}

// Builds a round from scan records: visible saved networks by RSSI desc, else MRU[0] blind.
static void build_round_locked(const wifi_ap_record_t *recs, uint16_t n_recs)
{
    int8_t best[BUDDY_WIFI_MAX_SAVED];
    bool seen[BUDDY_WIFI_MAX_SAVED] = {0};
    for (size_t s = 0; s < s_saved_count; s++) {
        for (uint16_t r = 0; r < n_recs; r++) {
            if (strcmp((const char *)recs[r].ssid, s_store->saved[s].ssid) == 0 &&
                (!seen[s] || recs[r].rssi > best[s])) {
                best[s] = recs[r].rssi;
                seen[s] = true;
            }
        }
    }

    round_reset_locked();
    // Selection sort by RSSI desc; ties keep MRU order (lower index first).
    for (;;) {
        int pick = -1;
        for (size_t s = 0; s < s_saved_count; s++) {
            if (seen[s] && (pick < 0 || best[s] > best[pick])) pick = (int)s;
        }
        if (pick < 0) break;
        seen[pick] = false;
        strlcpy(s_store->cand[s_cand_count++], s_store->saved[pick].ssid, sizeof(s_store->cand[0]));
    }

    if (s_cand_count == 0 && s_saved_count > 0) {
        strlcpy(s_store->cand[s_cand_count++], s_store->saved[0].ssid, sizeof(s_store->cand[0]));
        ESP_LOGI(TAG, "Auto-connect: no saved network visible, trying '%s' blindly", s_store->saved[0].ssid);
    } else if (s_cand_count > 0) {
        ESP_LOGI(TAG, "Auto-connect: %u saved network(s) visible, best '%s'",
                 (unsigned)s_cand_count, s_store->cand[0]);
    }
}

// ---------------- NVS persistence ----------------

static void persist_saved(void)
{
    if (!s_store || !s_nvs_lock) return;
    saved_net_t *snap = heap_caps_calloc(BUDDY_WIFI_MAX_SAVED, sizeof(saved_net_t),
                                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!snap) return;

    xSemaphoreTake(s_nvs_lock, portMAX_DELAY);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = s_saved_count;
    memcpy(snap, s_store->saved, n * sizeof(saved_net_t));
    xSemaphoreGive(s_lock);

    nvs_handle_t h;
    if (nvs_open(NVS_NS_WIFI, NVS_READWRITE, &h) == ESP_OK) {
        if (n > 0) {
            nvs_set_blob(h, NVS_KEY_NETS, snap, n * sizeof(saved_net_t));
            // Older firmware (rollback target) only knows a single network: mirror MRU[0].
            nvs_set_str(h, NVS_KEY_SSID, snap[0].ssid);
            nvs_set_str(h, NVS_KEY_PASS, snap[0].pass);
        } else {
            nvs_erase_key(h, NVS_KEY_NETS);
            nvs_erase_key(h, NVS_KEY_SSID);
            nvs_erase_key(h, NVS_KEY_PASS);
        }
        nvs_commit(h);
        nvs_close(h);
    }
    xSemaphoreGive(s_nvs_lock);

    memset(snap, 0, BUDDY_WIFI_MAX_SAVED * sizeof(saved_net_t));
    free(snap);
    ESP_LOGI(TAG, "Saved networks persisted (%u)", (unsigned)n);
}

static void persist_worker_task(void *arg)
{
    (void)arg;
    persist_saved();
    vTaskDelete(NULL);
}

static void persist_saved_async(void)
{
    if (xTaskCreatePinnedToCore(persist_worker_task, "wifi_persist", 4096, NULL, 3, NULL, 0) != pdPASS) {
        ESP_LOGW(TAG, "Could not spawn persist task; saved list not written");
    }
}

static bool read_single_creds(nvs_handle_t h, char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    size_t slen = ssid_len;
    size_t plen = pass_len;
    ssid[0] = '\0';
    pass[0] = '\0';
    if (nvs_get_str(h, NVS_KEY_SSID, ssid, &slen) != ESP_OK || ssid[0] == '\0') {
        ssid[0] = '\0';
        return false;
    }
    if (nvs_get_str(h, NVS_KEY_PASS, pass, &plen) != ESP_OK) {
        pass[0] = '\0';
    }
    return true;
}

// Called once from buddy_wifi_init() (before Wi-Fi starts, no concurrency yet).
static void load_saved_from_nvs(void)
{
    char ssid[33];
    char pass[65];
    bool dirty = false;
    nvs_handle_t h;

    s_saved_count = 0;
    if (nvs_open(NVS_NS_WIFI, NVS_READONLY, &h) == ESP_OK) {
        size_t len = sizeof(s_store->saved);
        if (nvs_get_blob(h, NVS_KEY_NETS, s_store->saved, &len) == ESP_OK &&
            len % sizeof(saved_net_t) == 0) {
            size_t n = len / sizeof(saved_net_t);
            // Sanitize: force termination, drop empty/duplicate entries.
            for (size_t i = 0; i < n; i++) {
                saved_net_t e = s_store->saved[i];
                e.ssid[sizeof(e.ssid) - 1] = '\0';
                e.pass[sizeof(e.pass) - 1] = '\0';
                if (e.ssid[0] == '\0' || saved_find_locked(e.ssid) >= 0) {
                    dirty = true;
                    continue;
                }
                s_store->saved[s_saved_count++] = e;
            }
        }
        if (s_saved_count < BUDDY_WIFI_MAX_SAVED) {
            memset(&s_store->saved[s_saved_count], 0,
                   (BUDDY_WIFI_MAX_SAVED - s_saved_count) * sizeof(saved_net_t));
        }

        // Single-network keys: migration from <= v0.4.8, or a network set while rolled back.
        if (read_single_creds(h, ssid, sizeof(ssid), pass, sizeof(pass))) {
            int idx = saved_find_locked(ssid);
            if (idx < 0 || strcmp(s_store->saved[idx].pass, pass) != 0) {
                saved_upsert_front_locked(ssid, pass);
                dirty = true;
            }
        }
        nvs_close(h);
    }

    if (s_saved_count == 0 && nvs_open(NVS_NS_WIFI_LEGACY, NVS_READONLY, &h) == ESP_OK) {
        if (read_single_creds(h, ssid, sizeof(ssid), pass, sizeof(pass))) {
            saved_upsert_front_locked(ssid, pass);
            dirty = true;
            ESP_LOGI(TAG, "Migrated Wi-Fi credentials from legacy NVS namespace");
        }
        nvs_close(h);
    }

    memset(pass, 0, sizeof(pass));
    s_status.saved_count = (uint8_t)s_saved_count;
    s_status.has_saved_creds = (s_saved_count > 0);
    if (dirty) {
        persist_saved();
    }
    ESP_LOGI(TAG, "Loaded %u saved Wi-Fi network(s)", (unsigned)s_saved_count);
}

// ---------------- Connection engine ----------------

static void connect_target(void)
{
    wifi_config_t wcfg = {0};
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy((char *)wcfg.sta.ssid, s_target_ssid, sizeof(wcfg.sta.ssid));
    strlcpy((char *)wcfg.sta.password, s_target_pass, sizeof(wcfg.sta.password));
    bool has_pass = (s_target_pass[0] != '\0');
    xSemaphoreGive(s_lock);

    if (wcfg.sta.ssid[0] == '\0') return;
    wcfg.sta.threshold.authmode = has_pass ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
    wcfg.sta.pmf_cfg.capable = true;
    wcfg.sta.pmf_cfg.required = false;
    wcfg.sta.listen_interval = 6;
    // Mesh/multi-AP homes: pick the strongest BSSID of this SSID, not the first one found.
    wcfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wcfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;

    ESP_LOGI(TAG, "Connecting to '%s'...", (const char *)wcfg.sta.ssid);
    esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    esp_err_t err = esp_wifi_connect();
    memset(&wcfg, 0, sizeof(wcfg));
    if (err != ESP_OK) {
        // No STA_DISCONNECTED event will follow: don't stay stuck in CONNECTING.
        ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_WIFI_DISCONNECTED;
        xSemaphoreGive(s_lock);
        schedule_reconnect();
    }
}

static void schedule_after_ms(uint32_t delay_ms)
{
    if (!s_reconn_timer) return;
    esp_timer_stop(s_reconn_timer);
    esp_timer_start_once(s_reconn_timer, (uint64_t)delay_ms * 1000ULL);
}

static void schedule_reconnect(void)
{
    uint32_t delay_ms = (s_retry_count < 3)  ? 2000  :
                        (s_retry_count < 8)  ? 5000  :
                        (s_retry_count < 20) ? 12000 : 30000;
    s_retry_count++;
    schedule_after_ms(delay_ms);
}

static void start_auto_scan(void)
{
    wifi_scan_config_t scfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scfg, false);
    if (err == ESP_OK) return;

    // Scan unavailable: fall back to trying every saved network in MRU order.
    ESP_LOGW(TAG, "Auto-connect scan failed (%s); trying saved networks in order", esp_err_to_name(err));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_auto_scan = false;
    s_status.scanning = false;
    round_reset_locked();
    for (size_t i = 0; i < s_saved_count; i++) {
        strlcpy(s_store->cand[s_cand_count++], s_store->saved[i].ssid, sizeof(s_store->cand[0]));
    }
    bool go = next_candidate_locked();
    xSemaphoreGive(s_lock);
    if (go) {
        connect_target();
    } else {
        schedule_reconnect();
    }
}

// Advances the auto-connect state machine by one step. Safe to call from the event
// handler, the reconnect timer or worker tasks (never with s_lock held).
static void auto_step(void)
{
    enum { STEP_NONE, STEP_CONNECT, STEP_SCAN } step = STEP_NONE;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_suspended || s_manual_busy || !auto_enabled_locked() || s_status.scanning ||
        s_status.state != BUDDY_WIFI_DISCONNECTED) {
        xSemaphoreGive(s_lock);
        return;
    }
    if (s_portal.active) {
        // QR setup SoftAP is open: scans/connect attempts hop channels and drop the phone.
        xSemaphoreGive(s_lock);
        schedule_after_ms(5000);
        return;
    }
    if (s_pending_active) {
        set_target_locked(s_pending_ssid, s_pending_pass);
        step = STEP_CONNECT;
    } else if (next_candidate_locked()) {
        step = STEP_CONNECT;
    } else if (s_saved_count == 1) {
        set_target_locked(s_store->saved[0].ssid, s_store->saved[0].pass);
        step = STEP_CONNECT;
    } else {
        s_status.scanning = true;
        s_auto_scan = true;
        step = STEP_SCAN;
    }
    xSemaphoreGive(s_lock);

    if (step == STEP_CONNECT) {
        connect_target();
    } else if (step == STEP_SCAN) {
        start_auto_scan();
    }
}

static void reconnect_timer_cb(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool retry_start = s_resume_pending;
    xSemaphoreGive(s_lock);
    if (retry_start) {
        buddy_wifi_resume();
        return;
    }
    auto_step();
}

static int cmp_ap_rssi_desc(const void *a, const void *b)
{
    const buddy_wifi_ap_t *pa = (const buddy_wifi_ap_t *)a;
    const buddy_wifi_ap_t *pb = (const buddy_wifi_ap_t *)b;
    return (int)pb->rssi - (int)pa->rssi;
}

static void handle_scan_done(void)
{
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num > 32) ap_num = 32;

    wifi_ap_record_t *recs = NULL;
    if (ap_num > 0) {
        recs = calloc(ap_num, sizeof(wifi_ap_record_t));
    }

    buddy_wifi_ap_t *dedup = calloc(BUDDY_WIFI_MAX_SCAN_APS, sizeof(buddy_wifi_ap_t));
    uint16_t n_recs = 0;

    if (recs && dedup && esp_wifi_scan_get_ap_records(&ap_num, recs) == ESP_OK) {
        n_recs = ap_num;
        size_t count = 0;

        for (uint16_t i = 0; i < ap_num; i++) {
            const char *ssid = (const char *)recs[i].ssid;
            if (ssid[0] == '\0') continue;

            // Deduplicate SSID keeping strongest RSSI
            bool found = false;
            for (size_t j = 0; j < count; j++) {
                if (strcmp(dedup[j].ssid, ssid) == 0) {
                    if (recs[i].rssi > dedup[j].rssi) {
                        dedup[j].rssi = recs[i].rssi;
                        dedup[j].secured = (recs[i].authmode != WIFI_AUTH_OPEN);
                    }
                    found = true;
                    break;
                }
            }
            if (!found && count < BUDDY_WIFI_MAX_SCAN_APS) {
                strncpy(dedup[count].ssid, ssid, sizeof(dedup[count].ssid) - 1);
                dedup[count].ssid[sizeof(dedup[count].ssid) - 1] = '\0';
                dedup[count].rssi = recs[i].rssi;
                dedup[count].secured = (recs[i].authmode != WIFI_AUTH_OPEN);
                count++;
            }
        }

        if (count > 1) {
            qsort(dedup, count, sizeof(buddy_wifi_ap_t), cmp_ap_rssi_desc);
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        memcpy(s_scan_aps, dedup, count * sizeof(buddy_wifi_ap_t));
        s_scan_count = count;
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "Wi-Fi scan complete: %u unique APs", (unsigned)count);
    } else if (ap_num == 0) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_scan_count = 0;
        xSemaphoreGive(s_lock);
    } else {
        esp_wifi_clear_ap_list(); // allocation failed: release the driver's AP records
    }

    // Any finished scan while offline (auto round or the user's "Buscar") re-ranks the
    // saved networks and resumes auto-connect right away.
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.scanning = false;
    s_status.scan_gen++;
    s_auto_scan = false;
    bool resume = !s_manual_busy && auto_enabled_locked() && s_status.state != BUDDY_WIFI_CONNECTED;
    if (resume && !s_pending_active) {
        build_round_locked(recs, n_recs);
    }
    xSemaphoreGive(s_lock);

    free(dedup);
    free(recs);

    if (resume) {
        auto_step();
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        switch (id) {
            case WIFI_EVENT_STA_START:
                auto_step();
                break;

            case WIFI_EVENT_STA_DISCONNECTED: {
                wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
                enum { ACT_NONE, ACT_NEXT, ACT_BACKOFF } act = ACT_NONE;
                bool auth_fail = (ev->reason == WIFI_REASON_AUTH_FAIL ||
                                  ev->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT ||
                                  ev->reason == WIFI_REASON_HANDSHAKE_TIMEOUT);

                xSemaphoreTake(s_lock, portMAX_DELAY);
                bool was_connected = (s_status.state == BUDDY_WIFI_CONNECTED);
                bool local = s_suspended || (s_expect_leave && ev->reason == WIFI_REASON_ASSOC_LEAVE);
                s_expect_leave = false;
                s_status.state = BUDDY_WIFI_DISCONNECTED;
                s_status.ip[0] = '\0';
                s_status.rssi = 0;

                if (!local) {
                    if (auth_fail) {
                        snprintf(s_status.last_error, sizeof(s_status.last_error),
                                 "Clave incorrecta en %s", s_target_ssid);
                    } else if (ev->reason == WIFI_REASON_NO_AP_FOUND) {
                        snprintf(s_status.last_error, sizeof(s_status.last_error),
                                 "%s no esta al alcance", s_target_ssid);
                    } else {
                        snprintf(s_status.last_error, sizeof(s_status.last_error),
                                 "%s: desconectado (codigo %d)", s_target_ssid, (int)ev->reason);
                    }
                }

                if (!local && !s_manual_busy && !s_status.scanning && auto_enabled_locked()) {
                    if (was_connected) {
                        // Link lost: start a fresh round (may roam to another saved network).
                        round_reset_locked();
                        s_retry_count = 0;
                        if (s_pending_active) s_pending_fails = 0;
                        act = ACT_BACKOFF;
                    } else if (s_pending_active) {
                        if (++s_pending_fails >= PENDING_MAX_TRIES) {
                            ESP_LOGW(TAG, "Giving up on '%s' after %u attempts", s_pending_ssid,
                                     (unsigned)s_pending_fails);
                            snprintf(s_status.last_error, sizeof(s_status.last_error),
                                     auth_fail ? "Clave incorrecta en %s" : "No se pudo conectar a %s",
                                     s_pending_ssid);
                            s_pending_active = false;
                            memset(s_pending_pass, 0, sizeof(s_pending_pass));
                            round_reset_locked();
                            s_retry_count = 0;
                            act = (s_saved_count > 0) ? ACT_NEXT : ACT_NONE;
                        } else {
                            act = ACT_BACKOFF;
                        }
                    } else if (s_cand_pos < s_cand_count) {
                        act = ACT_NEXT;
                    } else {
                        act = ACT_BACKOFF;
                    }
                }
                xSemaphoreGive(s_lock);

                ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%d%s)", (int)ev->reason, local ? ", local" : "");
                if (was_connected) {
                    notify_net_cbs(false, "");
                }
                if (act == ACT_NEXT) {
                    schedule_after_ms(NEXT_CAND_DELAY_MS);
                } else if (act == ACT_BACKOFF) {
                    schedule_reconnect();
                }
                break;
            }

            case WIFI_EVENT_SCAN_DONE:
                handle_scan_done();
                break;

            case WIFI_EVENT_AP_STACONNECTED:
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_ap_client_cnt++;
                s_portal.client_connected = (s_ap_client_cnt > 0);
                if (s_portal.active && s_portal.portal_url[0]) {
                    strlcpy(s_portal.qr_payload, s_portal.portal_url, sizeof(s_portal.qr_payload));
                }
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "Setup AP client connected (count=%d)", s_ap_client_cnt);
                break;

            case WIFI_EVENT_AP_STADISCONNECTED:
                xSemaphoreTake(s_lock, portMAX_DELAY);
                if (s_ap_client_cnt > 0) s_ap_client_cnt--;
                s_portal.client_connected = (s_ap_client_cnt > 0);
                if (s_portal.active && !s_portal.client_connected) {
                    snprintf(s_portal.qr_payload, sizeof(s_portal.qr_payload),
                             "WIFI:T:nopass;S:%s;;", s_portal.ap_ssid);
                }
                xSemaphoreGive(s_lock);
                ESP_LOGI(TAG, "Setup AP client disconnected (count=%d)", s_ap_client_cnt);
                break;

            default:
                break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        char ip_buf[16];
        char ssid_log[33];
        snprintf(ip_buf, sizeof(ip_buf), IPSTR, IP2STR(&ev->ip_info.ip));

        wifi_ap_record_t ap_info = {0};
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            rssi = ap_info.rssi;
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_WIFI_CONNECTED;
        strlcpy(s_status.ip, ip_buf, sizeof(s_status.ip));
        strlcpy(s_status.ssid, s_target_ssid, sizeof(s_status.ssid));
        strlcpy(ssid_log, s_target_ssid, sizeof(ssid_log));
        s_status.rssi = rssi;
        s_status.last_error[0] = '\0';
        s_retry_count = 0;

        bool dirty = false;
        if (s_pending_active && strcmp(s_pending_ssid, s_target_ssid) == 0) {
            if (s_pending_save) {
                // Confirmed working credentials: save (or refresh password) as MRU.
                dirty = saved_upsert_front_locked(s_target_ssid, s_target_pass);
                s_pending_active = false;
                memset(s_pending_pass, 0, sizeof(s_pending_pass));
            } else {
                s_pending_fails = 0; // session-only network: keep retrying it on drops
            }
        } else if (saved_find_locked(s_target_ssid) > 0) {
            dirty = saved_upsert_front_locked(s_target_ssid, s_target_pass);
        }
        if (dirty) {
            saved_changed_locked();
        }
        round_reset_locked();
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "Wi-Fi connected! SSID='%s' IP=%s RSSI=%d", ssid_log, ip_buf, (int)rssi);
        if (dirty) {
            persist_saved_async();
        }
        start_sntp_once();
        notify_net_cbs(true, ip_buf);
    }
}

esp_err_t buddy_wifi_init(void)
{
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    s_nvs_lock = xSemaphoreCreateMutex();
    if (!s_lock || !s_nvs_lock) return ESP_ERR_NO_MEM;

    s_store = heap_caps_calloc(1, sizeof(wifi_store_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_store) {
        s_store = calloc(1, sizeof(wifi_store_t));
    }
    if (!s_store) return ESP_ERR_NO_MEM;

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    if (!s_sta_netif) return ESP_FAIL;
#ifdef CONFIG_BUDDY_DEVICE_NAME
    esp_netif_set_hostname(s_sta_netif, CONFIG_BUDDY_DEVICE_NAME);
#else
    esp_netif_set_hostname(s_sta_netif, "minivaldo");
#endif

    ESP_LOGI(TAG, "Before esp_wifi_init: free internal=%u KB, free PSRAM=%u KB",
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        snprintf(s_status.last_error, sizeof(s_status.last_error), "Wi-Fi init failed (%s)", esp_err_to_name(err));
        return err;
    }
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    const esp_timer_create_args_t t_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&t_args, &s_reconn_timer));

    load_saved_from_nvs();
    if (s_saved_count > 0) {
        strlcpy(s_status.ssid, s_store->saved[0].ssid, sizeof(s_status.ssid));
    }

    s_wifi_started = true;
    ESP_ERROR_CHECK(esp_wifi_start()); // WIFI_EVENT_STA_START kicks off auto_step()
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    s_max_ps = false;

    ESP_LOGI(TAG, "Wi-Fi service initialized (saved networks=%u)", (unsigned)s_saved_count);
    return ESP_OK;
}

// ---------------- Manual connect / forget ----------------

typedef struct {
    char ssid[33];
    char pass[65];
    bool use_saved_pass;
    bool save;
} connect_req_t;

// Drops the current association (if any) so the caller can reconfigure the STA.
// Call with s_manual_busy already set so the event handler does not schedule retries.
static void leave_current_network(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = (s_status.state != BUDDY_WIFI_DISCONNECTED);
    if (active) s_expect_leave = true;
    xSemaphoreGive(s_lock);

    esp_timer_stop(s_reconn_timer);
    esp_wifi_scan_stop();
    if (active) {
        esp_wifi_disconnect();
        // Wait (<= 1 s) for the STA_DISCONNECTED event so net callbacks see the drop
        // before the next connection attempt changes the state again.
        for (int i = 0; i < 20; i++) {
            vTaskDelay(pdMS_TO_TICKS(50));
            xSemaphoreTake(s_lock, portMAX_DELAY);
            bool pending = s_expect_leave;
            xSemaphoreGive(s_lock);
            if (!pending) break;
        }
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_expect_leave = false;
        xSemaphoreGive(s_lock);
    } else {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    esp_timer_stop(s_reconn_timer);
}

static void connect_worker_task(void *arg)
{
    connect_req_t *req = (connect_req_t *)arg;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (req->use_saved_pass) {
        int idx = saved_find_locked(req->ssid);
        if (idx < 0) {
            xSemaphoreGive(s_lock);
            ESP_LOGW(TAG, "connect_saved: '%s' is not saved", req->ssid);
            goto out;
        }
        strlcpy(req->pass, s_store->saved[idx].pass, sizeof(req->pass));
        if (s_status.state == BUDDY_WIFI_CONNECTED && strcmp(s_status.ssid, req->ssid) == 0) {
            xSemaphoreGive(s_lock);
            goto out; // already on it
        }
    }
    s_manual_busy = true;
    xSemaphoreGive(s_lock);

    leave_current_network();

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_pending_ssid, req->ssid, sizeof(s_pending_ssid));
    strlcpy(s_pending_pass, req->pass, sizeof(s_pending_pass));
    s_pending_save = req->save;
    s_pending_fails = 0;
    s_pending_active = true;
    round_reset_locked();
    s_retry_count = 0;
    s_auto_scan = false;
    s_status.scanning = false;
    s_status.last_error[0] = '\0';
    set_target_locked(s_pending_ssid, s_pending_pass);
    s_manual_busy = false;
    xSemaphoreGive(s_lock);

    connect_target();

out:
    memset(req, 0, sizeof(*req));
    free(req);
    vTaskDelete(NULL);
}

static esp_err_t spawn_connect(const char *ssid, const char *password, bool use_saved, bool save)
{
    if (!s_lock || !ssid || ssid[0] == '\0') return ESP_ERR_INVALID_ARG;
    connect_req_t *req = calloc(1, sizeof(connect_req_t));
    if (!req) return ESP_ERR_NO_MEM;
    strlcpy(req->ssid, ssid, sizeof(req->ssid));
    if (password) {
        strlcpy(req->pass, password, sizeof(req->pass));
    }
    req->use_saved_pass = use_saved;
    req->save = save;

    if (xTaskCreatePinnedToCore(connect_worker_task, "wifi_conn", 6144, req, 4, NULL, 0) != pdPASS) {
        free(req);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t buddy_wifi_connect(const char *ssid, const char *password, bool save_to_nvs)
{
    return spawn_connect(ssid, password, password == NULL, save_to_nvs);
}

esp_err_t buddy_wifi_connect_saved(const char *ssid)
{
    return spawn_connect(ssid, NULL, true, true);
}

size_t buddy_wifi_get_saved(buddy_wifi_saved_t *out, size_t max_count)
{
    if (!out || max_count == 0 || !s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = (s_saved_count < max_count) ? s_saved_count : max_count;
    for (size_t i = 0; i < n; i++) {
        strlcpy(out[i].ssid, s_store->saved[i].ssid, sizeof(out[i].ssid));
        out[i].secured = (s_store->saved[i].pass[0] != '\0');
    }
    xSemaphoreGive(s_lock);
    return n;
}

typedef struct {
    bool all;
    char ssid[33];
} forget_req_t;

static void forget_worker_task(void *arg)
{
    forget_req_t *req = (forget_req_t *)arg;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool changed = false;
    bool drop_current;
    if (req->all) {
        changed = (s_saved_count > 0);
        memset(s_store->saved, 0, sizeof(s_store->saved));
        s_saved_count = 0;
        s_pending_active = false;
        drop_current = true;
    } else {
        changed = saved_remove_locked(req->ssid);
        if (s_pending_active && strcmp(s_pending_ssid, req->ssid) == 0) {
            s_pending_active = false;
        }
        drop_current = (strcmp(s_target_ssid, req->ssid) == 0);
    }
    if (!s_pending_active) {
        memset(s_pending_pass, 0, sizeof(s_pending_pass));
    }
    saved_changed_locked();
    drop_current = drop_current && (s_status.state != BUDDY_WIFI_DISCONNECTED || s_target_ssid[0] != '\0');
    if (drop_current) {
        s_manual_busy = true;
    }
    xSemaphoreGive(s_lock);

    if (changed || req->all) {
        persist_saved();
    }
    if (req->all) {
        nvs_handle_t h;
        if (nvs_open(NVS_NS_WIFI_LEGACY, NVS_READWRITE, &h) == ESP_OK) {
            nvs_erase_all(h);
            nvs_commit(h);
            nvs_close(h);
        }
    }

    if (drop_current) {
        leave_current_network();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_target_ssid[0] = '\0';
        memset(s_target_pass, 0, sizeof(s_target_pass));
        s_status.state = BUDDY_WIFI_DISCONNECTED;
        s_status.ip[0] = '\0';
        s_status.ssid[0] = '\0';
        s_status.last_error[0] = '\0';
        s_status.scanning = false;
        s_auto_scan = false;
        s_retry_count = 0;
        s_manual_busy = false;
        bool again = auto_enabled_locked();
        xSemaphoreGive(s_lock);
        if (again) {
            schedule_after_ms(NEXT_CAND_DELAY_MS); // roam to another saved network
        }
    }

    ESP_LOGI(TAG, "Forgot %s", req->all ? "all saved networks" : req->ssid);
    free(req);
    vTaskDelete(NULL);
}

static esp_err_t spawn_forget(bool all, const char *ssid)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    forget_req_t *req = calloc(1, sizeof(forget_req_t));
    if (!req) return ESP_ERR_NO_MEM;
    req->all = all;
    if (ssid) strlcpy(req->ssid, ssid, sizeof(req->ssid));
    if (xTaskCreatePinnedToCore(forget_worker_task, "wifi_forget", 4096, req, 4, NULL, 0) != pdPASS) {
        free(req);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t buddy_wifi_forget_network(const char *ssid)
{
    if (!ssid || ssid[0] == '\0') return ESP_ERR_INVALID_ARG;
    return spawn_forget(false, ssid);
}

esp_err_t buddy_wifi_forget(void)
{
    return spawn_forget(true, NULL);
}

// ---------------- Scan / status ----------------

static void scan_worker_task(void *arg)
{
    (void)arg;
    esp_timer_stop(s_reconn_timer);

    // If mid-connect (not yet connected), cancel pending connect so scan succeeds
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_connecting = (s_status.state == BUDDY_WIFI_CONNECTING);
    if (was_connecting) {
        s_expect_leave = true;
        s_status.state = BUDDY_WIFI_DISCONNECTED; // aborted; scan-done resumes auto-connect
    }
    s_status.scanning = true;
    xSemaphoreGive(s_lock);

    if (was_connecting) {
        esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(80));
    }

    wifi_scan_config_t scfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
    };
    esp_err_t err = esp_wifi_scan_start(&scfg, false);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.scanning = false;
        bool resume = auto_enabled_locked() && s_status.state != BUDDY_WIFI_CONNECTED;
        xSemaphoreGive(s_lock);
        if (resume) schedule_reconnect();
    }
    vTaskDelete(NULL);
}

esp_err_t buddy_wifi_scan_start(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool already = s_status.scanning;
    xSemaphoreGive(s_lock);
    if (already) return ESP_OK;

    if (xTaskCreatePinnedToCore(scan_worker_task, "wifi_scan", 4096, NULL, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

size_t buddy_wifi_get_scan_results(buddy_wifi_ap_t *out, size_t max_count)
{
    if (!out || max_count == 0 || !s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t n = (s_scan_count < max_count) ? s_scan_count : max_count;
    memcpy(out, s_scan_aps, n * sizeof(buddy_wifi_ap_t));
    for (size_t i = 0; i < n; i++) {
        out[i].saved = (saved_find_locked(out[i].ssid) >= 0);
    }
    xSemaphoreGive(s_lock);
    return n;
}

void buddy_wifi_get_status(buddy_wifi_status_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state == BUDDY_WIFI_CONNECTED) {
        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_status.rssi = ap.rssi;
        }
        time_t now = 0;
        time(&now);
        s_status.time_synced = (now > 1700000000);
    }
    *out = s_status;
    xSemaphoreGive(s_lock);
}

void buddy_wifi_register_net_cb(buddy_wifi_net_cb_t cb)
{
    if (!cb || s_net_cb_count >= MAX_NET_CBS) return;
    s_net_cbs[s_net_cb_count++] = cb;

    if (s_lock) {
        char ip_copy[16] = {0};
        bool is_conn = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (s_status.state == BUDDY_WIFI_CONNECTED) {
            is_conn = true;
            snprintf(ip_copy, sizeof(ip_copy), "%s", s_status.ip);
        }
        xSemaphoreGive(s_lock);
        if (is_conn) {
            cb(true, ip_copy);
        }
    }
}

// Single place that decides the modem sleep mode, serialized so a late call cannot leave the radio awake.
static void apply_power_save(void)
{
    static StaticSemaphore_t mem;
    static SemaphoreHandle_t ps_lock = NULL;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!ps_lock) ps_lock = xSemaphoreCreateMutexStatic(&mem);
    xSemaphoreGive(s_lock);

    xSemaphoreTake(ps_lock, portMAX_DELAY);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    wifi_ps_type_t ps = s_max_ps ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM;
    if (s_awake_holds > 0 || s_portal.active) ps = WIFI_PS_NONE;
    xSemaphoreGive(s_lock);
    esp_wifi_set_ps(ps);
    xSemaphoreGive(ps_lock);
}

void buddy_wifi_set_power_save(bool max_ps)
{
    if (!s_lock || !s_wifi_started) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_portal.active) {
        max_ps = false;
    }
    bool changed = (s_max_ps != max_ps);
    bool susp = s_suspended;
    if (changed) {
        s_max_ps = max_ps;
    }
    xSemaphoreGive(s_lock);

    if (changed && !susp) {
        apply_power_save();
        ESP_LOGI(TAG, "Wi-Fi power save -> %s", max_ps ? "MAX_MODEM" : "MIN_MODEM");
    }
}

void buddy_wifi_hold_awake(bool hold)
{
    if (!s_lock || !s_wifi_started) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (hold) s_awake_holds++;
    else if (s_awake_holds > 0) s_awake_holds--;
    bool susp = s_suspended;
    xSemaphoreGive(s_lock);
    if (!susp) apply_power_save();
}

esp_err_t buddy_wifi_suspend(void)
{
    if (!s_lock || !s_wifi_started) return ESP_OK;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_portal.active || s_manual_busy) {
        xSemaphoreGive(s_lock);
        return ESP_ERR_INVALID_STATE;
    }
    if (s_suspended) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    bool was_conn = (s_status.state == BUDDY_WIFI_CONNECTED);
    s_suspended = true;
    s_expect_leave = true;
    s_status.scanning = false;
    s_auto_scan = false;
    s_status.state = BUDDY_WIFI_DISCONNECTED;
    s_status.ip[0] = '\0';
    s_status.rssi = 0;
    xSemaphoreGive(s_lock);

    if (s_reconn_timer) {
        esp_timer_stop(s_reconn_timer);
    }
    esp_wifi_scan_stop();
    esp_err_t err = esp_wifi_stop();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_stop failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_suspended = false;
        xSemaphoreGive(s_lock);
        return err;
    }

    if (was_conn) {
        notify_net_cbs(false, "");
    }
    ESP_LOGI(TAG, "Wi-Fi suspended for Night Mode");
    return ESP_OK;
}

esp_err_t buddy_wifi_resume(void)
{
    if (!s_lock || !s_wifi_started) return ESP_OK;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_suspended && !s_resume_pending) {
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    s_suspended = false;
    s_resume_pending = false;
    s_expect_leave = false;
    s_retry_count = 0;
    round_reset_locked();
    xSemaphoreGive(s_lock);

    esp_err_t err = esp_wifi_start();
    if (err == ESP_OK) {
        apply_power_save();
        ESP_LOGI(TAG, "Wi-Fi resumed from Night Mode");
    } else {
        ESP_LOGW(TAG, "esp_wifi_start failed on resume (%s); retrying in 2 s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_resume_pending = true;
        snprintf(s_status.last_error, sizeof(s_status.last_error), "Reintentando Wi-Fi...");
        xSemaphoreGive(s_lock);
        schedule_after_ms(2000);
    }
    return err;
}

// ---------------- Temporary SoftAP + Captive Portal for QR Wi-Fi Setup ----------------

static const char WIFI_PORTAL_HTML[] =
"<!doctype html><html lang='es'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>BuddyOS Wi-Fi</title><style>"
"*{box-sizing:border-box}body{margin:0;background:#000;color:#F4F0E6;"
"font-family:-apple-system,BlinkMacSystemFont,sans-serif;padding:20px;max-width:440px;margin:0 auto}"
"h1{font-size:24px;margin:0 0 6px}p{color:#8E897F;font-size:14px;margin:0 0 18px}"
".card{background:#141311;border:1px solid #2E2B25;border-radius:18px;padding:16px;margin-bottom:14px}"
"label{display:block;font-size:13px;color:#8E897F;margin:10px 0 6px}"
"input{width:100%;padding:13px 14px;font-size:16px;border-radius:12px;border:1px solid #2E2B25;"
"background:#211F1B;color:#F4F0E6;outline:none}input:focus{border-color:#98C7B3}"
"button{width:100%;margin-top:14px;padding:14px;font-size:16px;font-weight:700;border:0;"
"border-radius:14px;background:#F4F0E6;color:#000;cursor:pointer}"
".net{display:flex;justify-content:space-between;align-items:center;padding:12px 14px;"
"background:#211F1B;border-radius:12px;margin-bottom:8px;cursor:pointer;font-size:15px}"
".net span:last-child{color:#98C7B3;font-size:13px}#msg{margin-top:12px;font-size:14px;color:#98C7B3}"
"</style></head><body>"
"<h1>BuddyOS Wi-Fi</h1><p>Elige una red 2.4 GHz o escríbela y pega la contraseña.</p>"
"<div class='card'><label>Red Wi-Fi (SSID)</label><input id='ssid' placeholder='Nombre de tu Wi-Fi'>"
"<label>Contraseña</label><input id='pass' type='password' placeholder='Clave Wi-Fi'>"
"<label style='display:flex;align-items:center;gap:8px;margin-top:10px;color:#D8D0BF'>"
"<input type='checkbox' style='width:auto' onchange=\"document.getElementById('pass').type=this.checked?'text':'password'\">Mostrar contraseña</label>"
"<button id='btn' onclick='go()'>Conectar BuddyOS</button><div id='msg'></div></div>"
"<div class='card'><div style='font-size:13px;color:#8E897F;margin-bottom:10px'>REDES CERCANAS</div>"
"<div id='list'>Buscando...</div></div>"
"<script>"
"fetch('/api/wifi').then(r=>r.json()).then(d=>{"
"if(d.prefill)document.getElementById('ssid').value=d.prefill;"
"const l=document.getElementById('list');l.innerHTML='';"
"(d.aps||[]).forEach(a=>{const e=document.createElement('div');e.className='net';"
"e.innerHTML='<span>'+a.ssid.replace(/</g,'&lt;')+'</span><span>'+a.rssi+' dBm</span>';"
"e.onclick=()=>{document.getElementById('ssid').value=a.ssid;document.getElementById('pass').focus();};l.appendChild(e);});"
"if(!l.children.length)l.textContent='Sin redes escaneadas aún.';});"
"function go(){const s=document.getElementById('ssid').value.trim();const p=document.getElementById('pass').value;"
"if(!s){document.getElementById('msg').textContent='Ingresa el nombre de la red.';return;}"
"document.getElementById('btn').disabled=true;document.getElementById('msg').textContent='Conectando...';"
"fetch('/api/wifi',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:s,pass:p})})"
".then(r=>r.json()).then(()=>{document.getElementById('msg').textContent='Listo! BuddyOS se está conectando. Ya puedes cerrar esta página.';})"
".catch(()=>{document.getElementById('msg').textContent='Error al enviar.';document.getElementById('btn').disabled=false;});}"
"</script></body></html>";

static void portal_delayed_stop_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));
    buddy_wifi_portal_stop();
    vTaskDelete(NULL);
}

static esp_err_t portal_get_root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, WIFI_PORTAL_HTML, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t portal_get_wifi_handler(httpd_req_t *req)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return httpd_resp_send_500(req);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddStringToObject(root, "prefill", s_portal_prefill_ssid);
    cJSON *arr = cJSON_CreateArray();
    for (size_t i = 0; i < s_scan_count; i++) {
        cJSON *item = cJSON_CreateObject();
        cJSON_AddStringToObject(item, "ssid", s_scan_aps[i].ssid);
        cJSON_AddNumberToObject(item, "rssi", s_scan_aps[i].rssi);
        cJSON_AddBoolToObject(item, "secured", s_scan_aps[i].secured);
        cJSON_AddItemToArray(arr, item);
    }
    xSemaphoreGive(s_lock);
    cJSON_AddItemToObject(root, "aps", arr);

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, json);
    free(json);
    return err;
}

static esp_err_t portal_post_wifi_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 512) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Bad body");
    }
    char buf[513] = {0};
    int r = httpd_req_recv(req, buf, req->content_len);
    if (r <= 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Read failed");
    }
    buf[r] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    }
    const cJSON *j_ssid = cJSON_GetObjectItem(root, "ssid");
    const cJSON *j_pass = cJSON_GetObjectItem(root, "pass");
    char ssid[33] = {0};
    char pass[65] = {0};
    if (cJSON_IsString(j_ssid) && j_ssid->valuestring[0] != '\0') {
        strlcpy(ssid, j_ssid->valuestring, sizeof(ssid));
    }
    if (cJSON_IsString(j_pass)) {
        strlcpy(pass, j_pass->valuestring, sizeof(pass));
    }
    cJSON_Delete(root);

    if (ssid[0] == '\0') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing SSID");
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_portal.submitted_gen++;
    xSemaphoreGive(s_lock);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");

    buddy_wifi_connect(ssid, pass, true);
    xTaskCreatePinnedToCore(portal_delayed_stop_task, "wifi_pstop", 3072, NULL, 3, NULL, 0);
    return ESP_OK;
}

static esp_err_t portal_404_redirect(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, "Redirecting to BuddyOS Setup", HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static void captive_dns_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (sock < 0) {
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct timeval tv = { .tv_sec = 0, .tv_usec = 300000 };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in bind_addr = {
        .sin_family = AF_INET,
        .sin_port = htons(53),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        close(sock);
        s_dns_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    s_dns_sock = sock;
    uint8_t pkt[256];

    while (s_dns_running) {
        struct sockaddr_in src = {0};
        socklen_t slen = sizeof(src);
        int len = recvfrom(sock, pkt, sizeof(pkt) - 16, 0, (struct sockaddr *)&src, &slen);
        if (len < 12) continue;

        // Build minimal DNS A-record response pointing to 192.168.4.1
        pkt[2] = 0x81; // QR=1, RD=1
        pkt[3] = 0x80; // RA=1, RCODE=0
        pkt[6] = 0x00; pkt[7] = 0x01; // ANCOUNT=1
        pkt[8] = 0x00; pkt[9] = 0x00; // NSCOUNT=0
        pkt[10] = 0x00; pkt[11] = 0x00; // ARCOUNT=0

        // Find end of QNAME + QTYPE + QCLASS
        int pos = 12;
        while (pos < len && pkt[pos] != 0) {
            int jump = pkt[pos] + 1;
            if (pos + jump >= len) { pos = len + 1; break; }
            pos += jump;
        }
        pos += 5; // null terminator + QTYPE(2) + QCLASS(2)
        if (pos > len || pos + 16 > (int)sizeof(pkt)) continue;

        static const uint8_t ans[16] = {
            0xC0, 0x0C,       // Name pointer to offset 12
            0x00, 0x01,       // Type A
            0x00, 0x01,       // Class IN
            0x00, 0x00, 0x00, 0x3C, // TTL 60s
            0x00, 0x04,       // RDLENGTH 4
            192, 168, 4, 1    // 192.168.4.1
        };
        memcpy(&pkt[pos], ans, sizeof(ans));
        sendto(sock, pkt, pos + sizeof(ans), 0, (struct sockaddr *)&src, slen);
    }

    close(sock);
    s_dns_sock = -1;
    s_dns_task = NULL;
    vTaskDelete(NULL);
}

static void portal_start_worker(void *arg)
{
    (void)arg;
    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }

    wifi_config_t ap_cfg = {0};
    strlcpy((char *)ap_cfg.ap.ssid, PORTAL_AP_SSID, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = strlen(PORTAL_AP_SSID);
    ap_cfg.ap.channel = 1;
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;

    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);

    uint16_t port = 80;
    if (!s_portal_httpd) {
        httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
        hcfg.server_port = 80;
        hcfg.ctrl_port = 32769;
        hcfg.stack_size = 5120;
        hcfg.max_uri_handlers = 6;
        if (httpd_start(&s_portal_httpd, &hcfg) != ESP_OK) {
            port = 8080;
            hcfg.server_port = 8080;
            hcfg.ctrl_port = 32770;
            if (httpd_start(&s_portal_httpd, &hcfg) != ESP_OK) {
                ESP_LOGE(TAG, "Failed to start Wi-Fi portal HTTP server");
                s_portal_httpd = NULL;
            }
        }
        if (s_portal_httpd) {
            const httpd_uri_t uris[] = {
                { .uri = "/",         .method = HTTP_GET,  .handler = portal_get_root_handler },
                { .uri = "/api/wifi", .method = HTTP_GET,  .handler = portal_get_wifi_handler },
                { .uri = "/api/wifi", .method = HTTP_POST, .handler = portal_post_wifi_handler },
            };
            for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
                httpd_register_uri_handler(s_portal_httpd, &uris[i]);
            }
            if (port == 80) {
                httpd_register_err_handler(s_portal_httpd, HTTPD_404_NOT_FOUND, portal_404_redirect);
            }
        }
    }

    if (port == 80 && !s_dns_running) {
        s_dns_running = true;
        xTaskCreatePinnedToCore(captive_dns_task, "wifi_dns", 3072, NULL, 3, &s_dns_task, 0);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_ap_client_cnt = 0;
    s_portal.active = true;
    s_portal.client_connected = false;
    strlcpy(s_portal.ap_ssid, PORTAL_AP_SSID, sizeof(s_portal.ap_ssid));
    if (port == 80) {
        strlcpy(s_portal.portal_url, "http://192.168.4.1/", sizeof(s_portal.portal_url));
    } else {
        strlcpy(s_portal.portal_url, "http://192.168.4.1:8080/", sizeof(s_portal.portal_url));
    }
    snprintf(s_portal.qr_payload, sizeof(s_portal.qr_payload), "WIFI:T:nopass;S:%s;;", PORTAL_AP_SSID);
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Wi-Fi QR Setup Portal started: AP='%s' URL=%s", PORTAL_AP_SSID, s_portal.portal_url);
    vTaskDelete(NULL);
}

static void portal_stop_worker(void *arg)
{
    (void)arg;
    s_dns_running = false;
    if (s_portal_httpd) {
        httpd_stop(s_portal_httpd);
        s_portal_httpd = NULL;
    }
    esp_wifi_set_mode(WIFI_MODE_STA);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_portal.active = false;
    s_portal.client_connected = false;
    s_ap_client_cnt = 0;
    xSemaphoreGive(s_lock);
    apply_power_save();

    ESP_LOGI(TAG, "Wi-Fi QR Setup Portal stopped");
    vTaskDelete(NULL);
}

esp_err_t buddy_wifi_portal_start(const char *preselected_ssid)
{
    if (!s_lock || !s_wifi_started) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_portal_prefill_ssid, preselected_ssid ? preselected_ssid : "", sizeof(s_portal_prefill_ssid));
    bool already = s_portal.active;
    xSemaphoreGive(s_lock);
    if (already) return ESP_OK;

    if (xTaskCreatePinnedToCore(portal_start_worker, "wifi_pstart", 4096, NULL, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t buddy_wifi_portal_stop(void)
{
    if (!s_lock) return ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool active = s_portal.active || (s_portal_httpd != NULL) || s_dns_running;
    xSemaphoreGive(s_lock);
    if (!active) return ESP_OK;

    if (xTaskCreatePinnedToCore(portal_stop_worker, "wifi_pstop", 4096, NULL, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void buddy_wifi_portal_get_status(buddy_wifi_portal_status_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_portal;
    xSemaphoreGive(s_lock);
}
