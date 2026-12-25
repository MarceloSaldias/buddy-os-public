#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BUDDY_WIFI_MAX_SCAN_APS 16
#define BUDDY_WIFI_MAX_SAVED    8   // Saved networks kept in NVS (MRU order, oldest evicted)

typedef enum {
    BUDDY_WIFI_DISCONNECTED = 0,
    BUDDY_WIFI_CONNECTING,
    BUDDY_WIFI_CONNECTED,
} buddy_wifi_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
    bool saved;     // SSID is in the saved-networks list (tap connects without a password)
} buddy_wifi_ap_t;

typedef struct {
    char ssid[33];
    bool secured;   // has a stored password
} buddy_wifi_saved_t;

typedef struct {
    buddy_wifi_state_t state;
    char ssid[33];
    char ip[16];
    int8_t rssi;
    bool has_saved_creds;   // saved_count > 0
    uint8_t saved_count;
    uint32_t saved_gen;     // bumps whenever the saved-networks list changes
    bool scanning;
    bool time_synced;
    uint32_t scan_gen;
    char last_error[64];
} buddy_wifi_status_t;

typedef struct {
    bool active;
    bool client_connected;
    char ap_ssid[32];
    char portal_url[48];
    char qr_payload[96];
    uint32_t submitted_gen;
} buddy_wifi_portal_status_t;

typedef void (*buddy_wifi_net_cb_t)(bool connected, const char *ip_str);

esp_err_t buddy_wifi_init(void);

// Connects to `ssid`. With save_to_nvs=true the network is added to (or moved to the
// front of) the saved list once it gets an IP, so a wrong password is never stored.
// password == NULL reuses the stored password of an already saved network.
esp_err_t buddy_wifi_connect(const char *ssid, const char *password, bool save_to_nvs);
esp_err_t buddy_wifi_connect_saved(const char *ssid);

// Saved networks (most recently used first). Auto-connect picks the strongest visible one.
size_t buddy_wifi_get_saved(buddy_wifi_saved_t *out, size_t max_count);
esp_err_t buddy_wifi_forget_network(const char *ssid);
esp_err_t buddy_wifi_forget(void); // forgets ALL saved networks

esp_err_t buddy_wifi_scan_start(void);
size_t buddy_wifi_get_scan_results(buddy_wifi_ap_t *out, size_t max_count);
void buddy_wifi_get_status(buddy_wifi_status_t *out);
void buddy_wifi_register_net_cb(buddy_wifi_net_cb_t cb);

// Temporary SoftAP + Captive Portal for easy QR Wi-Fi setup from a phone
esp_err_t buddy_wifi_portal_start(const char *preselected_ssid);
esp_err_t buddy_wifi_portal_stop(void);
void buddy_wifi_portal_get_status(buddy_wifi_portal_status_t *out);

// Switches Wi-Fi modem sleep between WIFI_PS_MAX_MODEM (max_ps=true, uses
// listen_interval=6 beacons for deep idle savings) and WIFI_PS_MIN_MODEM.
void buddy_wifi_set_power_save(bool max_ps);

// Keeps the radio fully awake during a short transfer (counted: pair every true with a false).
void buddy_wifi_hold_awake(bool hold);

// Suspends the Wi-Fi radio (esp_wifi_stop) for Night Mode and resumes auto-connect afterwards.
esp_err_t buddy_wifi_suspend(void);
esp_err_t buddy_wifi_resume(void);

#ifdef __cplusplus
}
#endif
