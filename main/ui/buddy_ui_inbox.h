#pragma once

#include <stdbool.h>
#include "lvgl.h"
#include "sdkconfig.h"
#include "buddy_osvaldo.h"

#ifdef __cplusplus
extern "C" {
#endif

// Separated T3 Code threads screen and Avisos (buddy-notify) screen.
// Both read from buddy_osvaldo_get_inbox() and filter by item kind.
// All functions must run under buddy_display_lock() (or inside LVGL callbacks).

#if CONFIG_BUDDY_PLUGIN_T3
void buddy_ui_t3_build(lv_obj_t *page, lv_event_cb_t back_cb, lv_event_cb_t scope_cb);
lv_obj_t *buddy_ui_t3_get_main_page(void);
void buddy_ui_t3_open_new_thread(void);
void buddy_ui_notify_build(lv_obj_t *page, lv_event_cb_t back_cb);
void buddy_ui_t3_set_visible(bool visible);
void buddy_ui_notify_set_visible(bool visible);
bool buddy_ui_t3_is_voice_open(void);
void buddy_ui_t3_update(const buddy_osvaldo_status_t *osv);
void buddy_ui_notify_update(void);
#else
static inline void buddy_ui_t3_build(lv_obj_t *page, lv_event_cb_t back_cb, lv_event_cb_t scope_cb) { (void)page; (void)back_cb; (void)scope_cb; }
static inline lv_obj_t *buddy_ui_t3_get_main_page(void) { return NULL; }
static inline void buddy_ui_t3_open_new_thread(void) {}
static inline void buddy_ui_notify_build(lv_obj_t *page, lv_event_cb_t back_cb) { (void)page; (void)back_cb; }
static inline void buddy_ui_t3_set_visible(bool visible) { (void)visible; }
static inline void buddy_ui_notify_set_visible(bool visible) { (void)visible; }
static inline bool buddy_ui_t3_is_voice_open(void) { return false; }
static inline void buddy_ui_t3_update(const buddy_osvaldo_status_t *osv) { (void)osv; }
static inline void buddy_ui_notify_update(void) {}
#endif

#ifdef __cplusplus
}
#endif
