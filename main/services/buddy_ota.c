#include "buddy_ota.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_pm.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "mbedtls/sha256.h"
#include "nvs.h"
#include "buddy_board.h"
#include "buddy_batlog.h"
#include "buddy_perf.h"
#include "buddy_tailscale.h"
#include "buddy_wifi.h"
#include "buddy_msg_service.h"

static const char *TAG = "buddy_ota";

#define NVS_NS_OTA "buddy_ota"
#define NVS_NS_OTA_LEGACY "winton_ota"

static SemaphoreHandle_t s_lock = NULL;
static httpd_handle_t s_httpd = NULL;
static buddy_ota_status_t s_status = {0};
static char s_remote_sha256[65] = {0};
static char s_last_installed_sha256[65] = {0};

// Builds are told apart by their ELF hash, not by version: a rebuild can keep the number.
#define APP_ID_LEN            16
#define OTA_MAX_TRIES         3                    // give up on a build that keeps coming back
#define OTA_FIRST_CHECK_US    (90LL * 1000000)
#define OTA_IDLE_RETRY_US     (3600LL * 1000000)
#define OTA_TRIAL_ONLINE_S    (10 * 60)            // on Wi-Fi but the relay never answers
#define OTA_TRIAL_OFFLINE_S   (20 * 60)            // not even Wi-Fi
#define OTA_MIN_BATTERY_PCT   15

static char s_app_id[APP_ID_LEN + 1] = {0};         // running
static char s_wanted_app[APP_ID_LEN + 1] = {0};     // announced by the relay
static char s_remote_app[APP_ID_LEN + 1] = {0};     // in the last manifest read
static char s_try_app[APP_ID_LEN + 1] = {0};        // last build installed, until it is confirmed
static uint8_t s_try_n = 0;
static char s_last_result[40] = {0};
static bool s_quiet_boot = false;
static int s_fail_streak = 0;
static int64_t s_next_try_us = OTA_FIRST_CHECK_US;
static bool s_on_usb = false;
static int s_battery_pct = -1;
#ifdef CONFIG_PM_ENABLE
static esp_pm_lock_handle_t s_cpu_lock = NULL;
#endif

static const char OTA_HTML_PAGE[] =
"<!doctype html><html lang='en'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>BuddyOS OTA</title><style>"
"body{background:#000;color:#f1f5f9;font-family:system-ui,sans-serif;max-width:520px;margin:24px auto;padding:0 16px}"
".card{background:#11161f;border:1px solid #263244;border-radius:14px;padding:16px;margin-bottom:14px}"
"h1{color:#22d3ee;margin:0 0 6px;font-size:22px}h2{color:#22d3ee;font-size:13px;letter-spacing:.06em;margin:0 0 10px}"
".muted{color:#94a3b8;font-size:13px}input[type=text],input[type=file]{width:100%;box-sizing:border-box;"
"background:#1b2432;color:#f1f5f9;border:1px solid #263244;border-radius:8px;padding:9px;margin:6px 0 10px}"
"button{background:#22d3ee;color:#000;border:0;border-radius:10px;padding:10px 16px;font-weight:700;cursor:pointer;width:100%}"
"button:disabled{opacity:.5}.bar{height:10px;background:#1b2432;border-radius:6px;overflow:hidden;margin-top:10px}"
".fill{height:100%;width:0;background:#34d399;transition:width .15s}"
"#log{margin-top:8px;font-size:13px;color:#94a3b8}"
"</style></head><body>"
"<h1>BuddyOS</h1><p class='muted' id='info'>Loading device info...</p>"
"<div class='card'><h2>PUSH FIRMWARE (.BIN)</h2>"
"<input type='file' id='fw' accept='.bin'>"
"<button id='btnUp' onclick='upload()'>Flash OTA over Wi-Fi / Tailscale</button>"
"<div class='bar'><div class='fill' id='fill'></div></div><div id='log'></div></div>"
"<div class='card'><h2>REMOTE OTA &amp; TAILSCALE</h2>"
"<label class='muted'>osvaldo Manifest URL</label><input type='text' id='otaUrl'>"
"<label class='muted'>Tailscale Auth Key (optional, leave empty for QR)</label>"
"<input type='text' id='tsKey' placeholder='tskey-auth-...'>"
"<label class='muted'>Mensajes Relay URL (optional)</label><input type='text' id='msgUrl'>"
"<label class='muted'>Mensajes Device Token (optional)</label><input type='text' id='msgTok' placeholder='device token'>"
"<button onclick='saveCfg()'>Save Settings</button><div id='cfgLog' class='muted' style='margin-top:8px'></div></div>"
"<script>"
"fetch('/api/info').then(r=>r.json()).then(d=>{"
"document.getElementById('info').textContent=`v${d.version} (${d.partition}) | Wi-Fi ${d.wifi_ip} | TS ${d.tailscale_ip||'--'}`;"
"document.getElementById('otaUrl').value=d.ota_url||'';"
"if(d.msg_url)document.getElementById('msgUrl').value=d.msg_url;});"
"function upload(){const f=document.getElementById('fw').files[0];if(!f)return;"
"const btn=document.getElementById('btnUp');btn.disabled=true;"
"const x=new XMLHttpRequest();x.open('POST','/api/ota',true);"
"x.upload.onprogress=e=>{if(e.lengthComputable){const p=Math.round(e.loaded*100/e.total);"
"document.getElementById('fill').style.width=p+'%';document.getElementById('log').textContent=`Flashing ${p}%...`;}};"
"x.onload=()=>{document.getElementById('log').textContent=x.status===200?'Success! Rebooting BuddyOS...':'Error: '+x.responseText;btn.disabled=false;};"
"x.onerror=()=>{document.getElementById('log').textContent='Upload failed';btn.disabled=false;};"
"x.send(f);}"
"function saveCfg(){fetch('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},"
"body:JSON.stringify({ota_url:document.getElementById('otaUrl').value,ts_auth_key:document.getElementById('tsKey').value,"
"msg_url:document.getElementById('msgUrl').value,msg_token:document.getElementById('msgTok').value})})"
".then(r=>r.text()).then(t=>document.getElementById('cfgLog').textContent=t);}"
"</script></body></html>";

static void load_ota_nvs(void)
{
    strncpy(s_status.manifest_url, BUDDY_OTA_DEFAULT_MANIFEST_URL, sizeof(s_status.manifest_url) - 1);
    nvs_handle_t h;
    bool migrated = false;
    if (nvs_open(NVS_NS_OTA, NVS_READONLY, &h) != ESP_OK) {
        if (nvs_open(NVS_NS_OTA_LEGACY, NVS_READONLY, &h) != ESP_OK) return;
        migrated = true;
    }

    size_t len = sizeof(s_status.manifest_url);
    bool has_url = (nvs_get_str(h, "manifest_url", s_status.manifest_url, &len) == ESP_OK &&
                    s_status.manifest_url[0] != '\0');
    if (!has_url) {
        strncpy(s_status.manifest_url, BUDDY_OTA_DEFAULT_MANIFEST_URL, sizeof(s_status.manifest_url) - 1);
    }

    size_t slen = sizeof(s_last_installed_sha256);
    bool has_sha = (nvs_get_str(h, "last_sha256", s_last_installed_sha256, &slen) == ESP_OK &&
                    s_last_installed_sha256[0] != '\0');
    if (!has_sha) {
        s_last_installed_sha256[0] = '\0';
    }
    size_t tlen = sizeof(s_try_app);
    if (nvs_get_str(h, "try_app", s_try_app, &tlen) != ESP_OK) s_try_app[0] = '\0';
    nvs_get_u8(h, "try_n", &s_try_n);
    uint8_t quiet = 0;
    nvs_get_u8(h, "quiet", &quiet);
    s_quiet_boot = (quiet != 0);
    size_t rlen = sizeof(s_last_result);
    if (nvs_get_str(h, "last_res", s_last_result, &rlen) != ESP_OK) s_last_result[0] = '\0';
    nvs_close(h);

    if (migrated && (has_url || has_sha)) {
        nvs_handle_t hw;
        if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &hw) == ESP_OK) {
            if (has_url) nvs_set_str(hw, "manifest_url", s_status.manifest_url);
            if (has_sha) nvs_set_str(hw, "last_sha256", s_last_installed_sha256);
            nvs_commit(hw);
            nvs_close(hw);
        }
        ESP_LOGI(TAG, "Migrated OTA config from legacy NVS namespace");
    }
}

static void save_manifest_url_nvs(const char *url)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "manifest_url", url);
    nvs_commit(h);
    nvs_close(h);
}

static void save_installed_sha256_nvs(const char *sha)
{
    if (!sha || sha[0] == '\0') return;
    nvs_handle_t h;
    if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "last_sha256", sha);
    nvs_commit(h);
    nvs_close(h);
}

static void app_id_of(const esp_app_desc_t *desc, char out[APP_ID_LEN + 1])
{
    for (int i = 0; i < APP_ID_LEN / 2; i++) {
        snprintf(out + i * 2, 3, "%02x", desc->app_elf_sha256[i]);
    }
}

static void save_trial_nvs(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "try_app", s_try_app);
    nvs_set_u8(h, "try_n", s_try_n);
    nvs_set_str(h, "last_res", s_last_result);
    nvs_commit(h);
    nvs_close(h);
}

static void set_quiet_next_boot(bool quiet)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_OTA, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "quiet", quiet ? 1 : 0);
    nvs_commit(h);
    nvs_close(h);
}

// Written before switching slots, so that whatever happens next (crash, power cut, rollback)
// the image that ends up running knows what was tried.
static void remember_trial(const esp_partition_t *part)
{
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(part, &desc) != ESP_OK) return;
    char id[APP_ID_LEN + 1];
    app_id_of(&desc, id);
    s_try_n = (strcmp(id, s_try_app) == 0) ? (uint8_t)(s_try_n + 1) : 1;
    strlcpy(s_try_app, id, sizeof(s_try_app));
    save_trial_nvs();
}

static bool boot_is_unconfirmed(void)
{
    esp_ota_img_states_t st;
    const esp_partition_t *running = esp_ota_get_running_partition();
    return running && esp_ota_get_state_partition(running, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
}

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

// Parse host & port from http(s)://host[:port]/path
static bool parse_url_host_port(const char *url, char *host_out, size_t host_len, uint16_t *port_out)
{
    const char *p = strstr(url, "://");
    if (!p) return false;
    bool is_https = (strncmp(url, "https://", 8) == 0);
    p += 3;
    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');
    if (colon && (!slash || colon < slash)) {
        size_t hlen = (size_t)(colon - p);
        if (hlen >= host_len) hlen = host_len - 1;
        memcpy(host_out, p, hlen);
        host_out[hlen] = '\0';
        *port_out = (uint16_t)atoi(colon + 1);
    } else {
        size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
        if (hlen >= host_len) hlen = host_len - 1;
        memcpy(host_out, p, hlen);
        host_out[hlen] = '\0';
        *port_out = is_https ? 443 : 80;
    }
    return host_out[0] != '\0';
}

static esp_err_t ensure_tailscale_if_needed(const char *url)
{
    char host[64] = {0};
    uint16_t port = 80;
    if (!parse_url_host_port(url, host, sizeof(host), &port)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (buddy_tailscale_is_tailnet_ip(host)) {
        ESP_LOGI(TAG, "Warming up Tailscale tunnel to %s:%u...", host, (unsigned)port);
        return buddy_tailscale_ensure_peer_str(host, port, 12000);
    }
    return ESP_OK;
}

static void reboot_delayed_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(1500));
    ESP_LOGI(TAG, "Rebooting into new OTA firmware...");
    esp_restart();
}

// ---------------- Embedded HTTP Server (Push OTA + Config) ----------------

static esp_err_t http_get_root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, OTA_HTML_PAGE, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t http_get_info_handler(httpd_req_t *req)
{
    buddy_wifi_status_t wst = {0};
    buddy_ts_status_t tst = {0};
    buddy_ota_status_t ost = {0};
    buddy_wifi_get_status(&wst);
    buddy_tailscale_get_status(&tst);
    buddy_ota_get_status(&ost);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "version", ost.current_version);
    cJSON_AddStringToObject(root, "partition", ost.running_partition);
    cJSON_AddStringToObject(root, "app", s_app_id);
    cJSON_AddBoolToObject(root, "ota_confirmed", !ost.unconfirmed);
    cJSON_AddStringToObject(root, "ota_last", s_last_result);
    cJSON_AddBoolToObject(root, "ota_quiet_boot", s_quiet_boot);
    cJSON_AddStringToObject(root, "ota_wanted", s_wanted_app);
    cJSON_AddStringToObject(root, "ota_message", ost.message);
    cJSON_AddStringToObject(root, "wifi_ssid", wst.ssid);
    cJSON_AddNumberToObject(root, "wifi_saved", wst.saved_count);
    cJSON_AddStringToObject(root, "wifi_ip", wst.ip);
    cJSON_AddStringToObject(root, "tailscale_ip", tst.vpn_ip);
    cJSON_AddStringToObject(root, "ota_url", ost.manifest_url);
#if CONFIG_BUDDY_PLUGIN_MESSAGES
    buddy_msg_status_t mst = {0};
    buddy_msg_get_status(&mst);
    cJSON_AddStringToObject(root, "msg_url", mst.base_url);
    cJSON_AddBoolToObject(root, "msg_configured", mst.configured);
    cJSON_AddBoolToObject(root, "msg_reachable", mst.reachable);
    cJSON_AddNumberToObject(root, "msg_unread", (double)mst.unread);
    cJSON_AddNumberToObject(root, "msg_media_ms", (double)mst.media_ms);
    cJSON_AddNumberToObject(root, "msg_media_bytes", (double)mst.media_bytes);
    cJSON_AddNumberToObject(root, "msg_save_ms", (double)mst.save_ms);
#endif
    cJSON_AddNumberToObject(root, "free_internal_kb", (double)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    cJSON_AddNumberToObject(root, "free_psram_kb", (double)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024));

    if (buddy_imu_is_ready()) {
        static const char *const mode_names[] = { "off", "motion", "wom", "full" };
        buddy_imu_stats_t ims;
        buddy_imu_get_stats(&ims);
        cJSON *imu = cJSON_AddObjectToObject(root, "imu");
        if (imu) {
            cJSON_AddStringToObject(imu, "mode", ((unsigned)ims.mode < 4) ? mode_names[ims.mode] : "?");
            cJSON_AddNumberToObject(imu, "ax_g", (double)ims.ax_g);
            cJSON_AddNumberToObject(imu, "ay_g", (double)ims.ay_g);
            cJSON_AddNumberToObject(imu, "az_g", (double)ims.az_g);
            cJSON_AddNumberToObject(imu, "wom_irqs", (double)ims.wom_irqs);
            cJSON_AddNumberToObject(imu, "peak_dev_g", (double)ims.peak_dev_g);
        }
    }

    char *json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
    free(json);
    return err;
}

// IDF SLEEP mode means sleep is permitted. Report timed sleeps separately.
static esp_err_t http_get_pm_handler(httpd_req_t *req)
{
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (!f) {
        return httpd_resp_send_500(req);
    }
    int64_t automatic_us, night_us;
    bool tracked = buddy_board_sleep_times(&automatic_us, &night_us);
    int64_t now_us = esp_timer_get_time();
    fprintf(f, "uptime_s: %lld\nuptime_us: %lld\nboot_id: %08lx\nfw: %s\n",
            (long long)(now_us / 1000000LL), (long long)now_us,
            (unsigned long)buddy_batlog_boot_id(), esp_app_get_description()->version);
    if (tracked) fprintf(f, "auto_sleep_us: %lld\n", (long long)automatic_us);
    fprintf(f, "night_sleep_us: %lld\nrecordings: %lu\npanel_off: %d\n",
            (long long)night_us, (unsigned long)buddy_audio_recordings(), buddy_board_is_display_sleeping());
    buddy_panel_stats_t panel = buddy_board_panel_stats();
    fprintf(f, "panel_sleeps: %lu\npanel_wakes: %lu\npanel_errors: %lu\n",
            (unsigned long)panel.sleeps, (unsigned long)panel.wakes, (unsigned long)panel.errors);
    buddy_perf_dump(f);
#ifdef CONFIG_PM_ENABLE
    esp_pm_dump_locks(f);
#else
    fprintf(f, "CONFIG_PM_ENABLE is off\n");
#endif
    fclose(f);
    if (!buf) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "text/plain");
    esp_err_t err = httpd_resp_send(req, buf, (ssize_t)len);
    free(buf);
    return err;
}

static esp_err_t http_post_config_handler(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 1024) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body size");
        return ESP_FAIL;
    }
    char buf[1025] = {0};
    int r = httpd_req_recv(req, buf, req->content_len);
    if (r <= 0) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Read failed");
        return ESP_FAIL;
    }
    buf[r] = '\0';

    cJSON *root = cJSON_Parse(buf);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    const cJSON *j_url = cJSON_GetObjectItem(root, "ota_url");
    if (cJSON_IsString(j_url) && j_url->valuestring[0] != '\0') {
        buddy_ota_set_manifest_url(j_url->valuestring);
    }

    const cJSON *j_ts = cJSON_GetObjectItem(root, "ts_auth_key");
    if (cJSON_IsString(j_ts) && j_ts->valuestring[0] != '\0') {
        buddy_tailscale_set_auth_key(j_ts->valuestring);
    }

#if CONFIG_BUDDY_PLUGIN_MESSAGES
    const cJSON *j_murl = cJSON_GetObjectItem(root, "msg_url");
    const cJSON *j_mtok = cJSON_GetObjectItem(root, "msg_token");
    const char *murl = (cJSON_IsString(j_murl) && j_murl->valuestring[0] != '\0') ? j_murl->valuestring : NULL;
    const char *mtok = (cJSON_IsString(j_mtok) && j_mtok->valuestring[0] != '\0') ? j_mtok->valuestring : NULL;
    if (murl || mtok) {
        buddy_msg_set_config(murl, mtok);
    }
#endif

    cJSON_Delete(root);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "Saved!");
}

static esp_err_t http_post_ota_handler(httpd_req_t *req)
{
    if (req->content_len <= 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty firmware");
        return ESP_FAIL;
    }

    const esp_partition_t *update_part = esp_ota_get_next_update_partition(NULL);
    if (!update_part) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "No OTA partition");
        return ESP_FAIL;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.state == BUDDY_OTA_FLASHING) {
        xSemaphoreGive(s_lock);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA already in progress");
        return ESP_FAIL;
    }
    s_status.state = BUDDY_OTA_FLASHING;
    s_status.is_push_ota = true;
    s_status.automatic = false;
    s_status.progress_pct = 0;
    s_status.bytes_written = 0;
    s_status.total_bytes = (uint32_t)req->content_len;
    snprintf(s_status.message, sizeof(s_status.message), "Receiving Push OTA...");
    xSemaphoreGive(s_lock);

    buddy_board_set_cpu_boost(true);
    buddy_wifi_set_power_save(false);

    ESP_LOGI(TAG, "Push OTA started: %d bytes -> partition '%s'", req->content_len, update_part->label);

    esp_ota_handle_t ota_h = 0;
    esp_err_t err = esp_ota_begin(update_part, OTA_WITH_SEQUENTIAL_WRITES, &ota_h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_OTA_ERROR;
        snprintf(s_status.message, sizeof(s_status.message), "OTA begin err: %s", esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "esp_ota_begin failed");
        return ESP_FAIL;
    }

    uint8_t *buf = malloc(4096);
    if (!buf) {
        esp_ota_abort(ota_h);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    int remaining = req->content_len;
    uint32_t written = 0;
    bool failed = false;

    while (remaining > 0) {
        int to_read = (remaining > 4096) ? 4096 : remaining;
        int r = httpd_req_recv(req, (char *)buf, to_read);
        if (r < 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            ESP_LOGE(TAG, "Push OTA recv error: %d", r);
            failed = true;
            break;
        }
        if (r == 0) break;

        err = esp_ota_write(ota_h, buf, (size_t)r);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write failed: %s", esp_err_to_name(err));
            failed = true;
            break;
        }
        remaining -= r;
        written += (uint32_t)r;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.bytes_written = written;
        s_status.progress_pct = (int)((uint64_t)written * 100ULL / (uint64_t)req->content_len);
        snprintf(s_status.message, sizeof(s_status.message), "Flashing Push OTA: %d%%", s_status.progress_pct);
        xSemaphoreGive(s_lock);
    }

    free(buf);

    if (failed || remaining > 0) {
        esp_ota_abort(ota_h);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_OTA_ERROR;
        snprintf(s_status.message, sizeof(s_status.message), "Push OTA interrupted");
        xSemaphoreGive(s_lock);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA transfer failed");
        return ESP_FAIL;
    }

    err = esp_ota_end(ota_h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_end failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_OTA_ERROR;
        snprintf(s_status.message, sizeof(s_status.message), "Invalid image (%s)", esp_err_to_name(err));
        xSemaphoreGive(s_lock);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid firmware image");
        return ESP_FAIL;
    }

    remember_trial(update_part);
    err = esp_ota_set_boot_partition(update_part);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_set_boot_partition failed: %s", esp_err_to_name(err));
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_OTA_ERROR;
        snprintf(s_status.message, sizeof(s_status.message), "Set boot failed");
        xSemaphoreGive(s_lock);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = BUDDY_OTA_REBOOTING;
    s_status.progress_pct = 100;
    snprintf(s_status.message, sizeof(s_status.message), "Update complete! Rebooting...");
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Push OTA complete (%u bytes). Scheduling reboot...", (unsigned)written);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"rebooting\":true}");

    xTaskCreate(reboot_delayed_task, "ota_reboot", 2048, NULL, 5, NULL);
    return ESP_OK;
}

static void start_http_server(void)
{
    if (s_httpd) return;
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.stack_size = 6144;
    cfg.recv_wait_timeout = 15;
    cfg.send_wait_timeout = 15;
    cfg.max_uri_handlers = 8;

    if (httpd_start(&s_httpd, &cfg) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start OTA HTTP server");
        return;
    }

    const httpd_uri_t uris[] = {
        { .uri = "/",           .method = HTTP_GET,  .handler = http_get_root_handler },
        { .uri = "/api/info",   .method = HTTP_GET,  .handler = http_get_info_handler },
        { .uri = "/api/pm",     .method = HTTP_GET,  .handler = http_get_pm_handler },
        { .uri = "/api/config", .method = HTTP_POST, .handler = http_post_config_handler },
        { .uri = "/api/ota",    .method = HTTP_POST, .handler = http_post_ota_handler },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(s_httpd, &uris[i]);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.server_running = true;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Push OTA HTTP server listening on port 80 (LAN + Tailscale)");
}

// ---------------- Pull OTA Client (osvaldo / Remote Manifest) ----------------

static esp_err_t ota_fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = BUDDY_OTA_ERROR;
    vsnprintf(s_status.message, sizeof(s_status.message), fmt, ap);
    ESP_LOGW(TAG, "%s", s_status.message);
    xSemaphoreGive(s_lock);
    va_end(ap);
    return ESP_FAIL;
}

// Opens a GET and reads the headers. The board's own token goes only to its relay.
static esp_http_client_handle_t open_get(const char *url, int timeout_ms, int *status, int64_t *length)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = timeout_ms,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return NULL;
    char auth[BUDDY_MSG_TOKEN_MAX + 16];
    if (buddy_msg_auth_for(url, auth, sizeof(auth))) {
        esp_http_client_set_header(client, "Authorization", auth);
    }
    if (esp_http_client_open(client, 0) != ESP_OK) {
        esp_http_client_cleanup(client);
        return NULL;
    }
    *length = esp_http_client_fetch_headers(client);
    *status = esp_http_client_get_status_code(client);
    return client;
}

static void copy_json(const cJSON *root, const char *key, char *dst, size_t dst_sz)
{
    const cJSON *j = cJSON_GetObjectItem(root, key);
    strlcpy(dst, cJSON_IsString(j) ? j->valuestring : "", dst_sz);
}

#define MANIFEST_MAX 1024

static esp_err_t check_update(void)
{
    char url[160];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(url, s_status.manifest_url, sizeof(url));
    s_status.state = BUDDY_OTA_CHECKING;
    snprintf(s_status.message, sizeof(s_status.message), "Buscando...");
    xSemaphoreGive(s_lock);

    if (ensure_tailscale_if_needed(url) != ESP_OK) return ota_fail("Tailscale no esta listo");

    int status = 0;
    int64_t length = 0;
    esp_http_client_handle_t client = open_get(url, 10000, &status, &length);
    if (!client) return ota_fail("Sin conexion con el servidor");

    char *body = heap_caps_calloc(1, MANIFEST_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int got = 0;
    while (body && status == 200 && got < MANIFEST_MAX - 1) {
        int r = esp_http_client_read(client, body + got, MANIFEST_MAX - 1 - got);
        if (r <= 0) break;
        got += r;
    }
    esp_http_client_cleanup(client);
    cJSON *root = (got > 0) ? cJSON_Parse(body) : NULL;
    heap_caps_free(body);

    if (status == 404) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_OTA_UP_TO_DATE;
        s_status.remote_bin_url[0] = '\0';
        snprintf(s_status.message, sizeof(s_status.message), "Al dia (v%s)", s_status.current_version);
        xSemaphoreGive(s_lock);
        return ESP_OK;
    }
    if (!root) return ota_fail("Respuesta invalida (HTTP %d)", status);
    if (!cJSON_IsString(cJSON_GetObjectItem(root, "version")) || !cJSON_IsString(cJSON_GetObjectItem(root, "url"))) {
        cJSON_Delete(root);
        return ota_fail("Manifiesto incompleto");
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    copy_json(root, "version", s_status.remote_version, sizeof(s_status.remote_version));
    copy_json(root, "url", s_status.remote_bin_url, sizeof(s_status.remote_bin_url));
    copy_json(root, "notes", s_status.remote_notes, sizeof(s_status.remote_notes));
    copy_json(root, "sha256", s_remote_sha256, sizeof(s_remote_sha256));
    copy_json(root, "app", s_remote_app, sizeof(s_remote_app));

    bool newer;
    if (s_remote_app[0] != '\0') {
        newer = strcmp(s_remote_app, s_app_id) != 0;
    } else {
        newer = strcmp(s_status.remote_version, s_status.current_version) != 0 ||
                (s_remote_sha256[0] != '\0' && strcmp(s_remote_sha256, s_last_installed_sha256) != 0);
    }
    if (newer) {
        s_status.state = BUDDY_OTA_UPDATE_AVAILABLE;
        snprintf(s_status.message, sizeof(s_status.message), "Lista: v%s", s_status.remote_version);
    } else {
        s_status.state = BUDDY_OTA_UP_TO_DATE;
        snprintf(s_status.message, sizeof(s_status.message), "Al dia (v%s)", s_status.current_version);
    }
    ESP_LOGI(TAG, "Manifest: remote=v%s/%s current=v%s/%s",
             s_status.remote_version, s_remote_app, s_status.current_version, s_app_id);
    xSemaphoreGive(s_lock);
    cJSON_Delete(root);
    return ESP_OK;
}

// Streams the image into the idle slot. Nothing changes for the running one until the whole
// file arrived, its SHA-256 matches the manifest and IDF validated the image.
static esp_err_t download_image(const char *url, const char *want_sha, const esp_partition_t *part)
{
    int status = 0;
    int64_t total = 0;
    esp_http_client_handle_t client = open_get(url, 15000, &status, &total);
    if (!client) return ota_fail("No se pudo descargar");
    if (status != 200) {
        esp_http_client_cleanup(client);
        return ota_fail("Descarga HTTP %d", status);
    }

    esp_ota_handle_t ota = 0;
    if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &ota) != ESP_OK) {
        esp_http_client_cleanup(client);
        return ota_fail("No se pudo preparar la memoria");
    }

    uint8_t *buf = heap_caps_malloc(4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    uint32_t written = 0;
    int stalls = 0;
    bool ok = (buf != NULL);
    while (ok) {
        int r = esp_http_client_read(client, (char *)buf, 4096);
        if (r == -ESP_ERR_HTTP_EAGAIN && ++stalls < 4) continue;  // slow Wi-Fi: wait up to a minute
        if (r < 0) ok = false;
        if (r <= 0) break;
        stalls = 0;
        mbedtls_sha256_update(&sha, buf, (size_t)r);
        ok = (esp_ota_write(ota, buf, (size_t)r) == ESP_OK);
        written += (uint32_t)r;

        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.bytes_written = written;
        s_status.total_bytes = (total > 0) ? (uint32_t)total : written;
        s_status.progress_pct = (total > 0) ? (int)((uint64_t)written * 100ULL / (uint64_t)total) : 0;
        snprintf(s_status.message, sizeof(s_status.message), "Descargando (%u KB)", (unsigned)(written / 1024));
        xSemaphoreGive(s_lock);
    }
    heap_caps_free(buf);
    esp_http_client_cleanup(client);

    uint8_t digest[32];
    char hex[65];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);

    if (!ok || written == 0 || (total > 0 && written != (uint32_t)total)) {
        esp_ota_abort(ota);
        return ota_fail("Descarga interrumpida (%u KB)", (unsigned)(written / 1024));
    }
    if (want_sha[0] != '\0' && strcasecmp(want_sha, hex) != 0) {
        esp_ota_abort(ota);
        return ota_fail("La descarga llego danada");
    }
    if (esp_ota_end(ota) != ESP_OK) return ota_fail("Imagen invalida");
    return ESP_OK;
}

// Restarts into the new image on success; returns only on failure.
static esp_err_t pull_update(bool automatic)
{
    char bin_url[160];
    char target_sha[65];

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_status.remote_bin_url[0] == '\0') {
        xSemaphoreGive(s_lock);
        return ota_fail("Primero toca Buscar");
    }
    strlcpy(bin_url, s_status.remote_bin_url, sizeof(bin_url));
    strlcpy(target_sha, s_remote_sha256, sizeof(target_sha));
    s_status.state = BUDDY_OTA_FLASHING;
    s_status.is_push_ota = false;
    s_status.automatic = automatic;
    s_status.progress_pct = 0;
    s_status.bytes_written = 0;
    s_status.total_bytes = 0;
    snprintf(s_status.message, sizeof(s_status.message), "Conectando...");
    xSemaphoreGive(s_lock);

    if (ensure_tailscale_if_needed(bin_url) != ESP_OK) return ota_fail("Tailscale no esta listo");
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part) return ota_fail("Sin particion OTA");

    transfer_hold(true);
    esp_err_t err = download_image(bin_url, target_sha, part);
    transfer_hold(false);
    if (err != ESP_OK) return err;

    remember_trial(part);
    if (esp_ota_set_boot_partition(part) != ESP_OK) return ota_fail("No se pudo activar");
    save_installed_sha256_nvs(target_sha);
    if (automatic) set_quiet_next_boot(true);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.state = BUDDY_OTA_REBOOTING;
    s_status.progress_pct = 100;
    snprintf(s_status.message, sizeof(s_status.message), "Lista! Reiniciando...");
    xSemaphoreGive(s_lock);
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
    return ESP_OK;
}

static void check_update_task(void *arg)
{
    (void)arg;
    check_update();
    vTaskDelete(NULL);
}

static void pull_update_task(void *arg)
{
    (void)arg;
    pull_update(false);
    vTaskDelete(NULL);
}

// Tasks that write flash keep their stack in internal RAM.
static esp_err_t start_flash_task(TaskFunction_t fn, const char *name)
{
#if CONFIG_BUDDY_PLUGIN_TAILSCALE
    const uint32_t stack = 5120;   // plain HTTP over the VPN, and little internal RAM to spare
#else
    const uint32_t stack = 8192;   // TLS
#endif
    if (xTaskCreatePinnedToCore(fn, name, stack, NULL, 4, NULL, 0) == pdPASS) return ESP_OK;
    ota_fail("Poca RAM (%u KB)", (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024));
    return ESP_ERR_NO_MEM;
}

static void accept_running_image(void)
{
    if (!boot_is_unconfirmed() || esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) return;
    ESP_LOGI(TAG, "New firmware accepted");
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_status.unconfirmed = false;
    snprintf(s_last_result, sizeof(s_last_result), "ok:%s", s_app_id);
    s_try_app[0] = '\0';
    s_try_n = 0;
    xSemaphoreGive(s_lock);
    save_trial_nvs();
}

// ---------------- Remote-managed boards: automatic install & trial period ----------------

#if CONFIG_BUDDY_OTA_REMOTE

static void auto_update_task(void *arg)
{
    (void)arg;
    esp_err_t err = check_update();
    if (err == ESP_OK) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        bool available = (s_status.state == BUDDY_OTA_UPDATE_AVAILABLE);
        xSemaphoreGive(s_lock);
        if (available) err = pull_update(true);
    }
    // Still here: nothing installed. Try again later, less and less often.
    if (err != ESP_OK && s_fail_streak < 4) s_fail_streak++;
    int64_t wait_us = (err == ESP_OK) ? OTA_IDLE_RETRY_US : (int64_t)(5 << (2 * (s_fail_streak - 1))) * 60 * 1000000LL;
    if (wait_us > OTA_IDLE_RETRY_US) wait_us = OTA_IDLE_RETRY_US;
    s_next_try_us = esp_timer_get_time() + wait_us;
    vTaskDelete(NULL);
}

void buddy_ota_auto_tick(bool on_usb, int battery_pct, bool idle)
{
    s_on_usb = on_usb;
    s_battery_pct = battery_pct;
    if (!s_lock || !on_usb || !idle || (battery_pct >= 0 && battery_pct < OTA_MIN_BATTERY_PCT)) return;

    int64_t now_us = esp_timer_get_time();
    if (now_us < s_next_try_us) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool same_build = (strcmp(s_wanted_app, s_try_app) == 0);
    bool go = s_wanted_app[0] != '\0' && strcmp(s_wanted_app, s_app_id) != 0 &&
              !s_status.unconfirmed &&
              s_status.state != BUDDY_OTA_CHECKING && s_status.state != BUDDY_OTA_FLASHING &&
              s_status.state != BUDDY_OTA_REBOOTING;
    // A build that was already rolled back gets a few more chances, hours apart: maybe the
    // internet was down that time.
    if (go && same_build) {
        go = s_try_n < OTA_MAX_TRIES && now_us >= (int64_t)s_try_n * OTA_IDLE_RETRY_US;
    }
    if (go) s_status.state = BUDDY_OTA_CHECKING;
    xSemaphoreGive(s_lock);
    if (!go) return;

    ESP_LOGI(TAG, "Installing the announced build %s by itself", s_wanted_app);
    s_next_try_us = now_us + OTA_IDLE_RETRY_US;
    start_flash_task(auto_update_task, "ota_auto");
}

// The new image already booted and drew the screen; now it has to prove that it can be reached
// for the next update. Without that nobody could repair it from far away.
static void trial_task(void *arg)
{
    (void)arg;
    int online_s = 0, offline_s = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        EXT_RAM_BSS_ATTR static buddy_msg_status_t mst;
        buddy_msg_get_status(&mst);
        if (!mst.configured || mst.reachable) break;

        buddy_wifi_portal_status_t portal = {0};
        buddy_wifi_portal_get_status(&portal);
        if (buddy_msg_is_paused() || portal.active) continue;  // night mode, or choosing a Wi-Fi
        buddy_wifi_status_t wst = {0};
        buddy_wifi_get_status(&wst);
        if (wst.state == BUDDY_WIFI_CONNECTED) online_s++;
        else offline_s++;
        if (online_s >= OTA_TRIAL_ONLINE_S || online_s + offline_s >= OTA_TRIAL_OFFLINE_S) {
            ESP_LOGE(TAG, "No contact with the relay (%d s online, %d s offline): going back", online_s, offline_s);
            set_quiet_next_boot(true);
            esp_ota_mark_app_invalid_rollback_and_reboot();
            break;  // only if there is nothing to go back to
        }
    }
    accept_running_image();
    vTaskDelete(NULL);
}

#else

void buddy_ota_auto_tick(bool on_usb, int battery_pct, bool idle)
{
    (void)idle;
    s_on_usb = on_usb;
    s_battery_pct = battery_pct;
}

#endif

bool buddy_ota_quiet_boot(void)
{
    return s_quiet_boot;
}

void buddy_ota_note_remote(const char *app_id)
{
    if (!s_lock || !app_id) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (strcmp(s_wanted_app, app_id) != 0) {
        strlcpy(s_wanted_app, app_id, sizeof(s_wanted_app));
        s_fail_streak = 0;
        int64_t soon = esp_timer_get_time();
        s_next_try_us = (soon > OTA_FIRST_CHECK_US) ? soon : OTA_FIRST_CHECK_US;
    }
    xSemaphoreGive(s_lock);
}

void buddy_ota_state_line(char *out, size_t out_sz)
{
    buddy_wifi_status_t wst = {0};
    buddy_wifi_get_status(&wst);
    snprintf(out, out_sz, "fw=%s;app=%s;slot=%s;ok=%d;usb=%d;bat=%d;rssi=%d;up=%lld;last=%s",
             s_status.current_version, s_app_id, s_status.running_partition, s_status.unconfirmed ? 0 : 1,
             s_on_usb ? 1 : 0, s_battery_pct, (int)wst.rssi, (long long)(esp_timer_get_time() / 1000000LL),
             s_last_result);
}

static void on_wifi_net_change(bool connected, const char *ip_str)
{
    (void)ip_str;
    if (connected) {
        start_http_server();
    }
}

esp_err_t buddy_ota_init(void)
{
    if (s_lock) return ESP_OK;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;

    const esp_app_desc_t *desc = esp_app_get_description();
    if (desc) {
        snprintf(s_status.current_version, sizeof(s_status.current_version), "%s", desc->version);
        app_id_of(desc, s_app_id);
    } else {
        snprintf(s_status.current_version, sizeof(s_status.current_version), "0.2.0");
    }

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running) {
        strlcpy(s_status.running_partition, running->label, sizeof(s_status.running_partition));
    }

#ifdef CONFIG_PM_ENABLE
    esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "buddy_ota", &s_cpu_lock);
#endif
    load_ota_nvs();
    if (s_quiet_boot) set_quiet_next_boot(false);
    s_status.unconfirmed = boot_is_unconfirmed();
    if (s_try_app[0] != '\0' && strcmp(s_try_app, s_app_id) != 0) {
        // The last build installed is not the one running: it crashed or was sent back.
        char res[sizeof(s_last_result)];
        snprintf(res, sizeof(res), "rollback:%s:%u", s_try_app, (unsigned)s_try_n);
        if (strcmp(res, s_last_result) != 0) {
            strlcpy(s_last_result, res, sizeof(s_last_result));
            save_trial_nvs();
        }
        ESP_LOGW(TAG, "Previous update did not work out (%s)", s_last_result);
    }
    snprintf(s_status.message, sizeof(s_status.message), "Ready (v%s on %s)",
             s_status.current_version, s_status.running_partition);

    buddy_wifi_register_net_cb(on_wifi_net_change);
    ESP_LOGI(TAG, "OTA service initialized: v%s partition=%s manifest=%s",
             s_status.current_version, s_status.running_partition, s_status.manifest_url);
    return ESP_OK;
}

void buddy_ota_confirm_boot(void)
{
    if (!s_status.unconfirmed) return;
#if CONFIG_BUDDY_OTA_REMOTE
    if (xTaskCreatePinnedToCore(trial_task, "ota_trial", 3584, NULL, 2, NULL, 0) == pdPASS) return;
#endif
    accept_running_image();
}

void buddy_ota_get_status(buddy_ota_status_t *out)
{
    if (!out || !s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_status;
    xSemaphoreGive(s_lock);
}

esp_err_t buddy_ota_set_manifest_url(const char *url)
{
    if (!url || url[0] == '\0' || !s_lock) return ESP_ERR_INVALID_ARG;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strncpy(s_status.manifest_url, url, sizeof(s_status.manifest_url) - 1);
    s_status.manifest_url[sizeof(s_status.manifest_url) - 1] = '\0';
    xSemaphoreGive(s_lock);
    save_manifest_url_nvs(url);
    return ESP_OK;
}

esp_err_t buddy_ota_check_update(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = (s_status.state == BUDDY_OTA_CHECKING || s_status.state == BUDDY_OTA_FLASHING ||
                 s_status.state == BUDDY_OTA_REBOOTING);
    xSemaphoreGive(s_lock);
    if (busy) return ESP_ERR_INVALID_STATE;

    // check_update_task does HTTP + JSON only (no SPI flash writes), so PSRAM stack is safe
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        check_update_task, "ota_check", 6144, NULL, 4, NULL, 0, MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(check_update_task, "ota_check", 6144, NULL, 4, NULL, 0);
    }
    if (ok != pdPASS) {
        unsigned free_kb = (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
        ESP_LOGE(TAG, "Failed to spawn ota_check task (internal free=%u KB)", free_kb);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_status.state = BUDDY_OTA_ERROR;
        snprintf(s_status.message, sizeof(s_status.message), "Low RAM (%u KB)", free_kb);
        xSemaphoreGive(s_lock);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t buddy_ota_start_pull_update(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool busy = (s_status.state == BUDDY_OTA_CHECKING || s_status.state == BUDDY_OTA_FLASHING ||
                 s_status.state == BUDDY_OTA_REBOOTING);
    xSemaphoreGive(s_lock);
    if (busy) return ESP_ERR_INVALID_STATE;

    return start_flash_task(pull_update_task, "ota_pull");
}
