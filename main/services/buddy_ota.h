#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_BUDDY_OTA_DEFAULT_URL
#define BUDDY_OTA_DEFAULT_MANIFEST_URL CONFIG_BUDDY_OTA_DEFAULT_URL
#else
#define BUDDY_OTA_DEFAULT_MANIFEST_URL "http://100.64.0.1:8787/manifest.json"
#endif

typedef enum {
    BUDDY_OTA_IDLE = 0,
    BUDDY_OTA_CHECKING,
    BUDDY_OTA_UPDATE_AVAILABLE,
    BUDDY_OTA_UP_TO_DATE,
    BUDDY_OTA_FLASHING,
    BUDDY_OTA_REBOOTING,
    BUDDY_OTA_ERROR,
} buddy_ota_state_t;

typedef struct {
    buddy_ota_state_t state;
    char current_version[32];
    char running_partition[16];
    char manifest_url[160];
    char remote_version[32];
    char remote_notes[96];
    char remote_bin_url[160];
    int progress_pct;       // 0..100
    uint32_t bytes_written;
    uint32_t total_bytes;
    bool server_running;
    bool is_push_ota;
    bool automatic;         // started by itself (charging and nobody around): no need to light up the room
    bool unconfirmed;       // new image on trial: the previous one comes back unless this one proves itself
    char message[80];
} buddy_ota_status_t;

esp_err_t buddy_ota_init(void);

// Called once everything started. A freshly installed image is accepted right away, or with
// CONFIG_BUDDY_OTA_REMOTE only after it reaches the relay; otherwise the previous one comes back.
void buddy_ota_confirm_boot(void);

// True if this boot follows an automatic update or a rollback: start dark, it may be night.
bool buddy_ota_quiet_boot(void);

// The relay announces which build this board should run (first 16 hex of its ELF SHA-256).
void buddy_ota_note_remote(const char *app_id);

// Periodic, cheap: installs the announced build when `idle` (nobody using it) and on USB power.
void buddy_ota_auto_tick(bool on_usb, int battery_pct, bool idle);

// "fw=0.5.8;app=...;slot=ota_1;ok=1;..." reported to the relay with every poll.
void buddy_ota_state_line(char *out, size_t out_sz);

void buddy_ota_get_status(buddy_ota_status_t *out);
esp_err_t buddy_ota_set_manifest_url(const char *url);
esp_err_t buddy_ota_check_update(void);
esp_err_t buddy_ota_start_pull_update(void);

#ifdef __cplusplus
}
#endif
