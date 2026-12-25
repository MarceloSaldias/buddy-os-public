#pragma once

#include <stdbool.h>
#include "lvgl.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_BUDDY_PLUGIN_TUTORIAL

// Guided tour on top of the real avatar: the person tries each gesture on it and sees it react.
// Built on start and deleted on stop, so it costs no memory the rest of the time.
// The Pebble view must be the active screen. Call all of these under buddy_display_lock().
void buddy_plugin_tutorial_start(lv_obj_t *screen);
void buddy_plugin_tutorial_stop(void);
bool buddy_plugin_tutorial_is_active(void);

#else

static inline void buddy_plugin_tutorial_start(lv_obj_t *screen) { (void)screen; }
static inline void buddy_plugin_tutorial_stop(void) {}
static inline bool buddy_plugin_tutorial_is_active(void) { return false; }

#endif

#ifdef __cplusplus
}
#endif
