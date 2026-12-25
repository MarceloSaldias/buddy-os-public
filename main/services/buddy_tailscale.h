#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BUDDY_TS_OSVALDO_IP "100.64.0.1"

typedef enum {
    BUDDY_TS_STOPPED = 0,
    BUDDY_TS_WIFI_WAIT,
    BUDDY_TS_CONNECTING,
    BUDDY_TS_NEEDS_LOGIN,
    BUDDY_TS_CONNECTED,
    BUDDY_TS_AUTH_FAILED,
    BUDDY_TS_ERROR,
} buddy_ts_state_t;

typedef struct {
    buddy_ts_state_t state;
    char vpn_ip[16];
    char auth_url[256];
    int peer_count;
    bool osvaldo_online;
    bool osvaldo_direct;
    char osvaldo_ip[16];
} buddy_ts_status_t;

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
esp_err_t buddy_tailscale_init(void);
void buddy_tailscale_get_status(buddy_ts_status_t *out);
esp_err_t buddy_tailscale_set_auth_key(const char *auth_key);
esp_err_t buddy_tailscale_reconnect(void);
esp_err_t buddy_tailscale_reset_login(void);

// Cleanly stops MicroLink tasks/sockets for Night Mode and resumes afterwards.
esp_err_t buddy_tailscale_suspend(void);
void buddy_tailscale_resume(void);

// Ensures a WireGuard tunnel is established to peer_ip (host byte order or dotted IP string)
// before making standard lwIP / esp_http_client connections to 100.64.0.0/10.
esp_err_t buddy_tailscale_ensure_peer_str(const char *ip_str, uint16_t port, uint32_t timeout_ms);
bool buddy_tailscale_is_tailnet_ip(const char *ip_str);
#else
static inline esp_err_t buddy_tailscale_init(void) { return ESP_OK; }
static inline void buddy_tailscale_get_status(buddy_ts_status_t *out) { if (out) memset(out, 0, sizeof(*out)); }
static inline esp_err_t buddy_tailscale_set_auth_key(const char *auth_key) { (void)auth_key; return ESP_ERR_NOT_SUPPORTED; }
static inline esp_err_t buddy_tailscale_reconnect(void) { return ESP_OK; }
static inline esp_err_t buddy_tailscale_reset_login(void) { return ESP_OK; }
static inline esp_err_t buddy_tailscale_suspend(void) { return ESP_OK; }
static inline void buddy_tailscale_resume(void) {}
static inline esp_err_t buddy_tailscale_ensure_peer_str(const char *ip_str, uint16_t port, uint32_t timeout_ms)
{
    (void)ip_str; (void)port; (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
}
static inline bool buddy_tailscale_is_tailnet_ip(const char *ip_str) { (void)ip_str; return false; }
#endif

#ifdef __cplusplus
}
#endif
