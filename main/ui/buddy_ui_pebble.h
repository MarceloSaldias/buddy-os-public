#pragma once

#include <stdbool.h>
#include "lvgl.h"
#include "buddy_board.h"
#include "buddy_wifi.h"
#include "buddy_tailscale.h"
#include "buddy_ota.h"
#include "buddy_osvaldo.h"
#include "buddy_msg_service.h"
#include "buddy_face.h"
#include "buddy_mood.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PEBBLE_ACTION_OPEN_HUB = 0,
    PEBBLE_ACTION_OPEN_T3,
    PEBBLE_ACTION_OPEN_NOTIFY,
    PEBBLE_ACTION_OPEN_SYSTEM,
    PEBBLE_ACTION_OPEN_WIFI,
    PEBBLE_ACTION_OPEN_TAILSCALE,
    PEBBLE_ACTION_OPEN_OTA,
    PEBBLE_ACTION_OPEN_MESSAGES,
} buddy_pebble_action_t;

typedef enum {
    PEBBLE_POWER_AWAKE = 0,     // Full user brightness, 30 FPS
    PEBBLE_POWER_WORK_DIM = 1,  // On battery during long WORKING run: dimmed, ~12 FPS
    PEBBLE_POWER_SLEEP = 2,     // Idle sleep: ultra-dim, animation paused once settled
} buddy_pebble_power_mode_t;

// Gestures done on the avatar, reported to a guided tour (see buddy_ui_pebble_set_coach).
typedef enum {
    PEBBLE_COACH_TAP = 0,
    PEBBLE_COACH_PAT,
    PEBBLE_COACH_RUB,
    PEBBLE_COACH_SHAKE,
    PEBBLE_COACH_SWIPE_UP,
    PEBBLE_COACH_SWIPE_DOWN,
    PEBBLE_COACH_SWIPE_LEFT,
    PEBBLE_COACH_SWIPE_RIGHT,
} buddy_pebble_coach_evt_t;
typedef void (*buddy_pebble_coach_cb_t)(buddy_pebble_coach_evt_t evt);

typedef void (*buddy_pebble_action_cb_t)(buddy_pebble_action_t action);
typedef void (*buddy_pebble_power_cb_t)(buddy_pebble_power_mode_t mode);

// Builds the full-screen 480x480 Pebble companion view inside parent.
void buddy_ui_pebble_build(lv_obj_t *parent,
                            buddy_pebble_action_cb_t on_action,
                            buddy_pebble_power_cb_t on_power_change);

// While a tour listens, the avatar reacts as always but swipes and zone taps do not navigate,
// and it stays awake. NULL ends it.
void buddy_ui_pebble_set_coach(buddy_pebble_coach_cb_t cb);

// Shows/hides the Pebble view and pauses/resumes its animation timer.
void buddy_ui_pebble_set_visible(bool visible);

// Returns true when Pebble is visible and currently in idle sleep (DIM) mode.
bool buddy_ui_pebble_is_sleeping(void);
bool buddy_ui_pebble_work_off_due(void);
void buddy_ui_pebble_observe(bool eco, bool ota);
bool buddy_ui_pebble_confetti_active(void);

// Returns Pebble's current power mode (AWAKE if Pebble is not visible).
buddy_pebble_power_mode_t buddy_ui_pebble_get_power_mode(void);

// Copies the slow mood (energy / humor / affection) so the caller can persist it.
// Call under buddy_display_lock(); save to NVS after unlocking.
void buddy_ui_pebble_get_mood(buddy_mood_t *out);

// Wakes Pebble from auto-sleep / eco-dim and optionally triggers a joyful greeting smile.
void buddy_ui_pebble_wake(bool greet);

// Plugged in, by day, on a board configured as a desk companion: sleeps later and brighter.
bool buddy_ui_pebble_on_desk(void);

// Goes straight to sleep, as if nobody had touched it for a long time.
void buddy_ui_pebble_doze(void);

// Motion input from the IMU classifier (buddy_motion.h): a bitmask of buddy_motion_evt_t,
// the gaze tilt (-1..1) and whether the screen faces the table. Shake -> dizzy, pick-up or
// turning it over -> wakes up, face down -> sleeps, tilt -> eyes slide downhill.
// Must be called under buddy_display_lock().
void buddy_ui_pebble_motion(uint32_t evts, float tilt_x, float tilt_y, bool face_down);

// Syncs real OS telemetry (Wi-Fi, Tailscale, OTA, Power, Clock, Osvaldo T3) into Pebble.
// Must be called under buddy_display_lock().
void buddy_ui_pebble_sync(const buddy_power_status_t *pwr, bool pwr_ok,
                           const buddy_wifi_status_t *wst,
                           const buddy_ts_status_t *tst,
                           const buddy_ota_status_t *ost,
                           const buddy_osvaldo_status_t *osv);

// Syncs incoming messaging status into Pebble (top heart pill + warm alert mood).
// Must be called under buddy_display_lock().
void buddy_ui_pebble_sync_messages(const buddy_msg_status_t *msg);

// Sets / gets the active Avatar visual style (applied immediately under buddy_display_lock()).
void buddy_ui_avatar_set_style(avatar_style_t style);
avatar_style_t buddy_ui_avatar_get_style(void);

#ifdef __cplusplus
}
#endif
