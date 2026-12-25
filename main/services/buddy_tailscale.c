#include "buddy_tailscale.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "nvs.h"
#include "microlink.h"
#include "buddy_wifi.h"

static const char *TAG = "buddy_ts";

#define NVS_NS_TS        "buddy_ts"
#define NVS_NS_TS_LEGACY "winton_ts"

static SemaphoreHandle_t s_lock = NULL;
static microlink_t *s_ml = NULL;
static bool s_started = false;
static bool s_busy = false;
static bool s_suspended = false;
static bool s_stop_pending = false;
static char s_auth_key[128] = {0};
static buddy_ts_status_t s_status = {0};

static void save_auth_key_to_nvs(const char *key);

static void load_auth_key_from_nvs(void)
{
    nvs_handle_t h;
    s_auth_key[0] = '\0';
    bool migrated = false;
    if (nvs_open(NVS_NS_TS, NVS_READONLY, &h) != ESP_OK) {
        if (nvs_open(NVS_NS_TS_LEGACY, NVS_READONLY, &h) != ESP_OK) return;
        migrated = true;
    }
    size_t len = sizeof(s_auth_key);
    if (nvs_get_str(h, "auth_key", s_auth_key, &len) != ESP_OK) {
        s_auth_key[0] = '\0';
    }
    nvs_close(h);
    if (migrated && s_auth_key[0] != '\0') {
        save_auth_key_to_nvs(s_auth_key);
        ESP_LOGI(TAG, "Migrated Tailscale auth key from legacy NVS namespace");
    }
}

static void save_auth_key_to_nvs(const char *key)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_TS, NVS_READWRITE, &h) != ESP_OK) return;
    if (key && key[0] != '\0') {
        nvs_set_str(h, "auth_key", key);
    } else {
        nvs_erase_key(h, "auth_key");
    }
    nvs_commit(h);
    nvs_close(h);

    if ((!key || key[0] == '\0') &&
        nvs_open(NVS_NS_TS_LEGACY, NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_key(h, "auth_key");
        nvs_commit(h);
        nvs_close(h);
    }
}

static void refresh_peer_snapshot_locked(void)
{
    if (!s_ml) return;
    uint32_t vpn_ip = microlink_get_vpn_ip(s_ml);
    if (vpn_ip != 0) {
        microlink_ip_to_str(vpn_ip, s_status.vpn_ip);
    }
    int cnt = microlink_get_peer_count(s_ml);
    s_status.peer_count = (cnt > 0) ? cnt : 0;

    uint32_t osvaldo_ip = microlink_resolve(s_ml, "osvaldo");
    if (osvaldo_ip == 0) {
        osvaldo_ip = microlink_parse_ip(BUDDY_TS_OSVALDO_IP);
    }
    microlink_ip_to_str(osvaldo_ip, s_status.osvaldo_ip);

    s_status.osvaldo_online = false;
    s_status.osvaldo_direct = false;
    for (int i = 0; i < cnt; i++) {
        microlink_peer_info_t info;
        if (microlink_get_peer_info(s_ml, i, &info) == ESP_OK) {
            if (info.vpn_ip == osvaldo_ip || strcasecmp(info.hostname, "osvaldo") == 0) {
                s_status.osvaldo_online = info.online;
                s_status.osvaldo_direct = info.direct_path;
                microlink_ip_to_str(info.vpn_ip, s_status.osvaldo_ip);
                break;
            }
        }
    }
}

static void ts_state_cb(microlink_t *ml, microlink_state_t state, void *user_data)
{
    (void)user_data;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    switch (state) {
        case ML_STATE_IDLE:
            s_status.state = BUDDY_TS_STOPPED;
            break;
        case ML_STATE_WIFI_WAIT:
            s_status.state = BUDDY_TS_WIFI_WAIT;
            break;
        case ML_STATE_CONNECTING:
        case ML_STATE_REGISTERING:
        case ML_STATE_RECONNECTING:
            s_status.state = BUDDY_TS_CONNECTING;
            break;
        case ML_STATE_NEEDS_LOGIN:
            s_status.state = BUDDY_TS_NEEDS_LOGIN;
            if (microlink_get_auth_url(ml, s_status.auth_url, sizeof(s_status.auth_url)) == ESP_OK) {
                ESP_LOGW(TAG, "Tailscale login required! Open or scan QR: %s", s_status.auth_url);
            }
            break;
        case ML_STATE_CONNECTED:
            s_status.state = BUDDY_TS_CONNECTED;
            s_status.auth_url[0] = '\0';
            refresh_peer_snapshot_locked();
            ESP_LOGI(TAG, "Tailscale CONNECTED! IP=%s peers=%d osvaldo=%s",
                     s_status.vpn_ip, s_status.peer_count, s_status.osvaldo_ip);
            break;
        case ML_STATE_AUTH_FAILED:
            s_status.state = BUDDY_TS_AUTH_FAILED;
            ESP_LOGE(TAG, "Tailscale authentication failed (expired/invalid key)");
            break;
        case ML_STATE_ERROR:
        default:
            s_status.state = BUDDY_TS_ERROR;
            break;
    }
    xSemaphoreGive(s_lock);
}

static void start_or_rebind_task(void *arg)
{
    bool reset_first = (bool)(uintptr_t)arg;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_busy || s_suspended) {
        xSemaphoreGive(s_lock);
        vTaskDelete(NULL);
        return;
    }
    s_busy = true;
    xSemaphoreGive(s_lock);

    if (reset_first) {
        if (s_ml) {
            microlink_stop(s_ml);
            microlink_destroy(s_ml);
            s_ml = NULL;
            s_started = false;
        }
        microlink_factory_reset();
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.vpn_ip[0] = '\0';
        s_status.auth_url[0] = '\0';
        s_status.peer_count = 0;
        s_status.state = BUDDY_TS_CONNECTING;
        xSemaphoreGive(s_lock);
    }

    buddy_wifi_status_t wst = {0};
    buddy_wifi_get_status(&wst);
    if (wst.state != BUDDY_WIFI_CONNECTED) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_TS_WIFI_WAIT;
        s_busy = false;
        xSemaphoreGive(s_lock);
        vTaskDelete(NULL);
        return;
    }

    if (s_ml && s_stop_pending) {
        ESP_LOGW(TAG, "Finishing deferred MicroLink stop before restart...");
        if (microlink_stop(s_ml) == ESP_OK) {
            s_stop_pending = false;
            s_started = false;
        } else {
            ESP_LOGE(TAG, "Deferred microlink_stop() still failed; aborting resume");
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.state = BUDDY_TS_ERROR;
            s_busy = false;
            xSemaphoreGive(s_lock);
            vTaskDelete(NULL);
            return;
        }
    }

    if (s_ml && s_started) {
        ESP_LOGI(TAG, "Rebinding MicroLink to refreshed Wi-Fi...");
        microlink_rebind(s_ml);
    } else {
        if (!s_ml) {
            microlink_config_t cfg = {0};
            cfg.auth_key = (s_auth_key[0] != '\0') ? s_auth_key : NULL;
            cfg.device_name = "minivaldo";
            cfg.enable_derp = true;
            cfg.enable_stun = true;
            cfg.enable_disco = true;
            cfg.max_peers = 8;
            cfg.priority_peer_ip = microlink_parse_ip(BUDDY_TS_OSVALDO_IP);
            // Relax periodic DISCO/STUN radio wakeups for better battery standby
            // (DISCO trust timeout in MicroLink is 15 s; 6 s gives 2x margin + full-ping retry).
            cfg.disco_heartbeat_ms = 6000;
            cfg.stun_interval_ms = 60000;

            ESP_LOGI(TAG, "Initializing MicroLink (hostname='minivaldo', auth_key=%s, priority=%s)...",
                     cfg.auth_key ? "set" : "interactive-QR", BUDDY_TS_OSVALDO_IP);

            s_ml = microlink_init(&cfg);
            if (!s_ml) {
                ESP_LOGE(TAG, "microlink_init() failed");
                xSemaphoreTake(s_lock, portMAX_DELAY);
                s_status.state = BUDDY_TS_ERROR;
                s_busy = false;
                xSemaphoreGive(s_lock);
                vTaskDelete(NULL);
                return;
            }
            microlink_set_state_callback(s_ml, ts_state_cb, NULL);
        }

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_TS_CONNECTING;
        xSemaphoreGive(s_lock);

        esp_err_t err = microlink_start(s_ml);
        if (err == ESP_OK) {
            s_started = true;
        } else {
            ESP_LOGE(TAG, "microlink_start() failed: %s", esp_err_to_name(err));
            xSemaphoreTake(s_lock, portMAX_DELAY);
            s_status.state = BUDDY_TS_ERROR;
            xSemaphoreGive(s_lock);
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_busy = false;
    xSemaphoreGive(s_lock);
    vTaskDelete(NULL);
}

static void on_wifi_net_change(bool connected, const char *ip_str)
{
    (void)ip_str;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool susp = s_suspended;
    xSemaphoreGive(s_lock);
    if (susp) return;

    if (connected) {
        xTaskCreatePinnedToCore(start_or_rebind_task, "ts_start", 4096, (void *)0, 4, NULL, 0);
    } else {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_TS_WIFI_WAIT;
        xSemaphoreGive(s_lock);
    }
}

esp_err_t buddy_tailscale_init(void)
{
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    load_auth_key_from_nvs();
    s_status.state = BUDDY_TS_WIFI_WAIT;
    strncpy(s_status.osvaldo_ip, BUDDY_TS_OSVALDO_IP, sizeof(s_status.osvaldo_ip) - 1);

    buddy_wifi_register_net_cb(on_wifi_net_change);
    ESP_LOGI(TAG, "Tailscale service initialized (waiting for Wi-Fi)");
    return ESP_OK;
}

void buddy_tailscale_get_status(buddy_ts_status_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_ml && s_status.state == BUDDY_TS_CONNECTED) {
        refresh_peer_snapshot_locked();
    }
    *out = s_status;
    xSemaphoreGive(s_lock);
}

esp_err_t buddy_tailscale_set_auth_key(const char *auth_key)
{
    if (!s_lock) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (auth_key && auth_key[0] != '\0') {
        strncpy(s_auth_key, auth_key, sizeof(s_auth_key) - 1);
        s_auth_key[sizeof(s_auth_key) - 1] = '\0';
    } else {
        s_auth_key[0] = '\0';
    }
    xSemaphoreGive(s_lock);

    save_auth_key_to_nvs(s_auth_key);
    return buddy_tailscale_reset_login();
}

esp_err_t buddy_tailscale_reconnect(void)
{
    if (xTaskCreatePinnedToCore(start_or_rebind_task, "ts_reconn", 4096, (void *)0, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t buddy_tailscale_reset_login(void)
{
    if (xTaskCreatePinnedToCore(start_or_rebind_task, "ts_reset", 4096, (void *)1, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t buddy_tailscale_suspend(void)
{
    if (!s_lock) return ESP_OK;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_suspended = true;
    xSemaphoreGive(s_lock);

    // Wait briefly if a start/rebind worker is already in flight
    for (int i = 0; i < 100; i++) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!s_busy) {
            s_busy = true;
            xSemaphoreGive(s_lock);
            break;
        }
        xSemaphoreGive(s_lock);
        vTaskDelay(pdMS_TO_TICKS(50));
        if (i == 99) {
            ESP_LOGW(TAG, "Suspend timed out waiting for Tailscale worker");
            return ESP_ERR_TIMEOUT;
        }
    }

    esp_err_t err = ESP_OK;
    if (s_ml && (s_started || s_stop_pending)) {
        ESP_LOGI(TAG, "Suspending MicroLink for Night Mode...");
        err = microlink_stop(s_ml);
        if (err == ESP_OK) {
            s_started = false;
            s_stop_pending = false;
        } else {
            s_stop_pending = true;
            ESP_LOGW(TAG, "microlink_stop returned %s (deferred)", esp_err_to_name(err));
        }
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (!s_started) {
        s_status.state = BUDDY_TS_STOPPED;
        s_status.osvaldo_online = false;
        s_status.osvaldo_direct = false;
    }
    s_busy = false;
    xSemaphoreGive(s_lock);
    return err;
}

void buddy_tailscale_resume(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool was_susp = s_suspended;
    s_suspended = false;
    if (was_susp && !s_started) {
        s_status.state = BUDDY_TS_WIFI_WAIT;
    }
    xSemaphoreGive(s_lock);

    if (!was_susp) return;

    buddy_wifi_status_t wst = {0};
    buddy_wifi_get_status(&wst);
    if (wst.state == BUDDY_WIFI_CONNECTED) {
        xTaskCreatePinnedToCore(start_or_rebind_task, "ts_resume", 4096, (void *)0, 4, NULL, 0);
    }
}

bool buddy_tailscale_is_tailnet_ip(const char *ip_str)
{
    if (!ip_str) return false;
    uint32_t ip = microlink_parse_ip(ip_str);
    // 100.64.0.0/10 -> (ip & 0xFFC00000) == 0x64400000
    return (ip & 0xFFC00000U) == 0x64400000U;
}

esp_err_t buddy_tailscale_ensure_peer_str(const char *ip_str, uint16_t port, uint32_t timeout_ms)
{
    if (!s_ml || !microlink_is_connected(s_ml)) {
        return ESP_ERR_INVALID_STATE;
    }
    uint32_t ip = microlink_parse_ip(ip_str);
    if (ip == 0) {
        ip = microlink_resolve(s_ml, ip_str);
    }
    if (ip == 0) return ESP_ERR_INVALID_ARG;

    microlink_tcp_socket_t *sock = microlink_tcp_connect(s_ml, ip, port, timeout_ms);
    if (!sock) {
        ESP_LOGW(TAG, "Tailscale WG tunnel warmup to %s:%u failed", ip_str, (unsigned)port);
        return ESP_ERR_TIMEOUT;
    }
    microlink_tcp_close(sock);
    return ESP_OK;
}
