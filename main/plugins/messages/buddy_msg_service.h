#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BUDDY_MSG_MAX_ITEMS      8
#define BUDDY_MSG_TEXT_MAX       256
#define BUDDY_MSG_URL_MAX        128
#define BUDDY_MSG_TOKEN_MAX      96
#define BUDDY_MSG_NAME_MAX       32

typedef struct {
    uint32_t id;
    char     from[BUDDY_MSG_NAME_MAX];
    char     kind[12];            // "text", "photo", "gif", "video"
    char     text[BUDDY_MSG_TEXT_MAX];
    bool     has_media;
    uint16_t media_w;
    uint16_t media_h;
    uint16_t frames;
    uint16_t fps_x10;
    uint32_t media_size;
    int64_t  created_at;
    bool     seen;
} buddy_msg_item_t;

typedef struct {
    bool             configured;
    bool             reachable;
    uint16_t         unread;
    uint32_t         latest_id;
    uint32_t         event_seq;   // increments when a new incoming message arrives
    uint32_t         list_gen;    // increments whenever the list changes or media becomes ready
    bool             list_ready;  // the history was read at least once: an empty list really is empty
    uint32_t         media_ms;    // last download: time, size, and time spent saving it to flash
    uint32_t         media_bytes;
    uint32_t         save_ms;
    char             device_name[BUDDY_MSG_NAME_MAX];
    char             partner_name[BUDDY_MSG_NAME_MAX];
    char             base_url[BUDDY_MSG_URL_MAX];
    char             qr_url[BUDDY_MSG_URL_MAX];
    char             last_error[64];
    buddy_msg_item_t latest;
} buddy_msg_status_t;

typedef void (*buddy_msg_wake_cb_t)(void);

#if CONFIG_BUDDY_PLUGIN_MESSAGES

esp_err_t buddy_msg_service_init(void);

void buddy_msg_get_status(buddy_msg_status_t *out);

// Copies up to max_items recent messages (newest first). Returns count copied.
size_t buddy_msg_get_list(buddy_msg_item_t *out, size_t max_items);

// Persists relay URL / device Bearer token to NVS ("buddy_msg") and wakes poll task.
esp_err_t buddy_msg_set_config(const char *base_url, const char *token);

// "Bearer <token>" for a URL of the configured relay; false (and nothing written) for any other.
bool buddy_msg_auth_for(const char *url, char *out, size_t out_sz);

// Requests immediate refresh of /api/messages (non-blocking, executed on IO worker).
void buddy_msg_request_refresh(void);

// Copy (PSRAM, free with heap_caps_free) of the .bmj if it is ready in memory, else NULL.
// Never touches flash or network, so it is safe on the LVGL thread.
uint8_t *buddy_msg_media_dup(uint32_t msg_id, size_t *len);

// Makes the .bmj ready in the background (flash cache or download); list_gen moves when it is.
void buddy_msg_request_media(uint32_t msg_id);

// Marks a message as seen here at once and tells the relay in the background.
void buddy_msg_mark_seen(uint32_t msg_id);

// While the message screen is open, flash writes wait so they do not stall playback.
void buddy_msg_set_viewing(bool viewing);

// Night Mode clean pause / resume (matches buddy_osvaldo_set_paused semantics).
void buddy_msg_set_paused(bool paused);
bool buddy_msg_is_paused(void);

// Callback invoked when a new message arrives or Night Mode pause finishes.
void buddy_msg_register_wake_cb(buddy_msg_wake_cb_t cb);

// Plays a tender 2-note chime for new incoming messages (respects audio alerts toggle).
void buddy_msg_play_chime(void);

#else

static inline esp_err_t buddy_msg_service_init(void) { return ESP_OK; }
static inline void buddy_msg_get_status(buddy_msg_status_t *out) { if (out) *out = (buddy_msg_status_t){0}; }
static inline size_t buddy_msg_get_list(buddy_msg_item_t *out, size_t max_items) { (void)out; (void)max_items; return 0; }
static inline esp_err_t buddy_msg_set_config(const char *base_url, const char *token) { (void)base_url; (void)token; return ESP_ERR_NOT_SUPPORTED; }
static inline bool buddy_msg_auth_for(const char *url, char *out, size_t out_sz) { (void)url; (void)out; (void)out_sz; return false; }
static inline void buddy_msg_request_refresh(void) {}
static inline uint8_t *buddy_msg_media_dup(uint32_t msg_id, size_t *len) { (void)msg_id; (void)len; return NULL; }
static inline void buddy_msg_request_media(uint32_t msg_id) { (void)msg_id; }
static inline void buddy_msg_mark_seen(uint32_t msg_id) { (void)msg_id; }
static inline void buddy_msg_set_viewing(bool viewing) { (void)viewing; }
static inline void buddy_msg_set_paused(bool paused) { (void)paused; }
static inline bool buddy_msg_is_paused(void) { return true; }
static inline void buddy_msg_register_wake_cb(buddy_msg_wake_cb_t cb) { (void)cb; }
static inline void buddy_msg_play_chime(void) {}

#endif

#ifdef __cplusplus
}
#endif
