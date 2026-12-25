#pragma once

#include <stdbool.h>
#include "lvgl.h"
#include "sdkconfig.h"
#include "buddy_msg_service.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*buddy_messages_exit_cb_t)(void);

#if CONFIG_BUDDY_PLUGIN_MESSAGES

// Builds the full-screen 480x480 Messages + QR page container (no heavy PSRAM buffers yet).
void buddy_plugin_messages_build(lv_obj_t *page, buddy_messages_exit_cb_t on_exit);

// Enters the Messages page (if start_qr=true, opens directly on the magic-link QR screen).
// Must be called under buddy_display_lock().
void buddy_plugin_messages_enter(bool start_qr);

// Stops playback timer and frees all PSRAM MJPEG/RGB565 buffers immediately.
// Must be called under buddy_display_lock().
void buddy_plugin_messages_leave(void);

// Syncs updated message list / cache / QR state while the page is visible.
// Must be called under buddy_display_lock().
void buddy_plugin_messages_update(const buddy_msg_status_t *st);

// True while the QR screen or an animated MJPEG clip is actively displayed
// (prevents 60 s auto-return to Pebble while scanning QR or watching a clip).
bool buddy_plugin_messages_prevent_auto_return(void);

#else

static inline void buddy_plugin_messages_build(lv_obj_t *page, buddy_messages_exit_cb_t on_exit) { (void)page; (void)on_exit; }
static inline void buddy_plugin_messages_enter(bool start_qr) { (void)start_qr; }
static inline void buddy_plugin_messages_leave(void) {}
static inline void buddy_plugin_messages_update(const buddy_msg_status_t *st) { (void)st; }
static inline bool buddy_plugin_messages_prevent_auto_return(void) { return false; }

#endif

#ifdef __cplusplus
}
#endif
