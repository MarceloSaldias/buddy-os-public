#include "buddy_ui_pebble.h"
#include "buddy_ui_common.h"
#include "fonts/buddy_fonts.h"
#include "buddy_face.h"
#include "buddy_confetti.h"
#include "buddy_mood.h"
#include "buddy_motion.h"
#include "buddy_standby.h"
#include "buddy_observe.h"
#include "buddy_voice.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"

#define PEBBLE_CENTER_X      (BSP_LCD_H_RES / 2)
#define PEBBLE_CENTER_Y      232

#define PEBBLE_STIFFNESS     115.0f
#define PEBBLE_DAMPING       16.0f

#define PEBBLE_ACTIVE_MS     33   // ~30 FPS smooth when awake
#define PEBBLE_BURST_MS      16   // ~60 FPS while confetti flies (60 Hz anim_boost is on)
#define PEBBLE_WORK_DIM_MS   80   // ~12.5 FPS eco rate during long working runs on battery
#define PEBBLE_SLEEP_MS      250  // 4 FPS while settling into sleep (then paused)
#define PEBBLE_IDLE_SLEEP_S   45.0f
#define PEBBLE_QUESTION_DIM_S 90.0f // eco-dim unattended QUESTION on battery
#define PEBBLE_DONE_HOLD_S   7.5f
#define PEBBLE_ERROR_HOLD_S  8.0f
#define PEBBLE_NOTIFY_HOLD_S 9.0f

// Confetti burst when a thread finishes (buddy_confetti.h, "estallido" from the done check)
#define PEBBLE_CONFETTI_N          32      // pieces of a normal celebration
#define PEBBLE_CONFETTI_PROUD_N    24      // proud: two bursts of this many, 1.2 s apart
#define PEBBLE_CONFETTI_COOLDOWN_S 20.0f   // threads finishing back to back: one burst
#define PEBBLE_CONFETTI_DELAY_S    0.2f    // let the panel wake / brighten first
#define PEBBLE_CONFETTI_OX         240.0f  // burst origin: the done check above the eyes
#define PEBBLE_CONFETTI_OY         118.0f

// Personality timings (seconds)
#define PEBBLE_BORED_S       20.0f   // idle without touch -> bored
#define PEBBLE_YAWN_S        38.0f   // one yawn shortly before falling asleep
#define PEBBLE_IMPATIENT_S   120.0f  // a question waiting this long -> impatient
#define PEBBLE_SAD_OFFLINE_S 90.0f   // offline this long -> sad
#define PEBBLE_PROUD_RUN_S   300.0f  // a run this long finishing -> proud
#define PEBBLE_THINK_S       1.8f    // "thinking" before the working face
#define PEBBLE_LOW_BATT_PCT  15
// Sleepy schedule (night 23-07 or low mood energy): shorter idle timeline
#define PEBBLE_SLEEPY_BORED_S 12.0f
#define PEBBLE_SLEEPY_YAWN_S  20.0f
#define PEBBLE_SLEEPY_SLEEP_S 25.0f
// On a desk (plugged in, by day): the same steps, much later
#define PEBBLE_DESK_SLEEP_S   600.0f
#define PEBBLE_DESK_YAWN_S    590.0f
#define PEBBLE_DESK_BORED_S   300.0f
#define PEBBLE_LOW_ENERGY     0.2f

// Motion (IMU) gestures
#define PEBBLE_TILT_ACTIVE    0.3f    // tilting this much counts as being handled
#define PEBBLE_PICKUP_HELLO_S 20.0f   // min gap between "picked up" greetings while awake
#define PEBBLE_DIZZY_WINDOW_S 30.0f
#define PEBBLE_DIZZY_ANNOY    3       // this many shakes within the window -> annoyed

// Tone voice (buddy_voice.h): a burst of a few chirps, then ~1 every 15 s sustained
#define PEBBLE_VOICE_BURST    5.0f
#define PEBBLE_VOICE_REFILL_S 15.0f
#define PEBBLE_VOICE_MIN_GAP_S 1.2f

// Gestures
#define PEBBLE_TOP_ZONE_Y    72
#define PEBBLE_BOTTOM_ZONE_Y 380
#define PEBBLE_SWIPE_MIN_DY  64
#define PEBBLE_SWIPE_MIN_DX  68
#define PEBBLE_TAP_MAX_MOVE  26
#define PEBBLE_DOUBLE_TAP_S  0.35f
#define PEBBLE_ANNOY_TAPS    4       // this many taps within PEBBLE_ANNOY_WINDOW_S -> annoyed
#define PEBBLE_ANNOY_WINDOW_S 2.0f
#define PEBBLE_LONG_PRESS_S  0.8f
#define PEBBLE_RUB_STEP_PX   6
#define PEBBLE_RUB_FLIPS     4       // horizontal direction changes within 1 s -> giggle
#define PEBBLE_EYE_HIT_PAD   8

#define PEBBLE_MAX_CODE_PANES 4
#define PEBBLE_CODE_ROWS      4
#define PEBBLE_CODE_PANE_Y    294
#define PEBBLE_CODE_PANE_H    68
#define PEBBLE_GLASSES_W      122
#define PEBBLE_GLASSES_H      66
#define PEBBLE_GLASSES_BRIDGE 56

typedef enum {
    PEBBLE_MOOD_IDLE = 0,
    PEBBLE_MOOD_CONNECTING,
    PEBBLE_MOOD_OFFLINE,
    PEBBLE_MOOD_NEEDS_QR,
    PEBBLE_MOOD_WORKING,
    PEBBLE_MOOD_QUESTION,
    PEBBLE_MOOD_DONE,
    PEBBLE_MOOD_ERROR,       // a run just failed: sad for a moment
    PEBBLE_MOOD_NOTIFY,      // buddy-notify: shows the title for a moment
    PEBBLE_MOOD_MESSAGE,     // incoming buddy-relay message: happy heart alert
} pebble_mood_t;

typedef struct {
    int32_t x, y, w, h, r;
    int32_t mx, my, mw, mh;
    int32_t bx, by, bw, bh, brot;
    int32_t lx, ly, lw, lh;
    bool mask_vis;
    bool brow_vis;
    bool lid_vis;
    face_palette_t palette;
} eye_cache_t;

typedef struct {
    int32_t x, y, w, h;
    lv_opa_t opa;
    uint32_t col_hex;
    bool vis;
} code_line_cache_t;

// Confetti simulation, draw cache and pool (~4.5 KB), kept in PSRAM, not in s_peb's internal BSS
typedef struct {
    confetti_t sim;
    confetti_geom_t cache[CONFETTI_MAX];
    lv_obj_t *obj[CONFETTI_MAX];
} pebble_confetti_t;

typedef struct {
    lv_obj_t *box;
    lv_obj_t *dot;
    lv_obj_t *lines[PEBBLE_CODE_ROWS];
    lv_obj_t *cursor;
    code_line_cache_t lcache[PEBBLE_CODE_ROWS];
    int32_t cur_x, cur_y, cur_h;
    lv_opa_t cur_opa;
    bool cur_vis;
    bool box_vis;
    bool dot_vis;
    lv_opa_t dot_opa;
    lv_opa_t box_opa;
    bool focused;
    int32_t bx, bw, brad;
} code_pane_ui_t;

static EXT_RAM_BSS_ATTR struct {
    lv_obj_t *root;
    lv_obj_t *eyes[2];
    lv_obj_t *eye_glint_big[2];
    lv_obj_t *eye_glint_sm[2];
    lv_obj_t *eye_scan[2][2];
    lv_obj_t *brows[2];
    lv_obj_t *lids[2];
    lv_obj_t *masks[2];
    // Avatar style accessories (hidden when unused by active style)
    lv_obj_t *ear_outer[2];
    lv_obj_t *ear_inner[2];
    lv_obj_t *ant_stem;
    lv_obj_t *ant_bulb;
    lv_obj_t *ghost_sparks[2];
    lv_obj_t *cheek_blush[2];
    lv_obj_t *snout_bg;
    lv_obj_t *nose_obj;
    lv_obj_t *mouth_l;
    lv_obj_t *mouth_r;
    code_pane_ui_t panes[PEBBLE_MAX_CODE_PANES];
    lv_obj_t *glasses_lens[2];
    lv_obj_t *glasses_bridge;
    lv_obj_t *q_badge;
    lv_obj_t *done_check;
    lv_obj_t *done_dots[2];
    lv_obj_t *status_dot;
    lv_obj_t *notify_pill;
    lv_obj_t *notify_pill_lbl;
    lv_obj_t *t3_edge_bar;
    lv_obj_t *lbl_whisper;
    lv_obj_t *lbl_sub;
    lv_obj_t *bar_cpu;
    lv_obj_t *bar_ram;
    lv_obj_t *handle_bar;
    lv_timer_t *timer;

    buddy_pebble_action_cb_t on_action;
    buddy_pebble_power_cb_t on_power_change;

    bool visible;
    bool sleeping;
    bool on_battery;
    bool sleep_frozen;
    buddy_pebble_power_mode_t power_mode;
    uint32_t timer_period_ms;

    // Live OS & Osvaldo T3 state
    pebble_mood_t mood;
    bool wifi_connected;
    bool ts_connected;
    bool ota_available;
    bool time_synced;
    bool osv_reachable;
    uint8_t osv_cpu;
    uint8_t osv_ram;
    uint16_t osv_running;
    uint16_t osv_waiting;
    int16_t osv_inbox;
    uint16_t osv_notes;
    bool has_seen_event;
    uint32_t last_event_seq;
    float done_until_s;
    float notify_until_s;
    char notify_title[64];
    char notify_source[24];
    buddy_osvaldo_notify_level_t notify_level;
    uint16_t msg_unread;
    bool has_seen_msg_event;
    uint32_t last_msg_event_seq;
    float msg_until_s;
    char msg_from[32];
    char msg_preview[64];
    float error_until_s;
    char error_title[36];

    // Inputs for personality triggers
    bool synced_once;
    bool vbus_prev;
    bool battery_low;
    bool was_offline;        // lost Wi-Fi and has not come back yet
    float question_since_s;
    float offline_since_s;
    float work_since_s;
    float think_until_s;
    bool done_proud;
    uint16_t done_run_min;
    pebble_confetti_t *cf;       // NULL if the PSRAM allocation failed: no confetti
    float confetti_pending_at;   // >= 0: start a burst at this time (once awake)
    float confetti_last_s;       // last burst start, for the cooldown
    uint8_t confetti_n, confetti_n2;
    bool outage_counted;     // long-outage mood hit applied for this outage

    // Time of day (valid when time_synced)
    bool night;
    int8_t hour;
    int16_t yday;
    int16_t greeted_yday;

    // Slow mood (energy / humor / affection), persisted by buddy_ui via NVS
    buddy_mood_t feel;
    int64_t feel_saved_epoch;  // epoch of the NVS save, pending catch-up until time syncs
    int64_t feel_last_us;
    buddy_mood_ctx_t feel_ctx;

    char clock_text[16];
    char power_text[16];
    char ota_ver[24];
    char active_title[36];
    char waiting_title[36];
    char done_title[36];
    char last_whisper[56];
    char last_sub[48];

    // Face model (see buddy_face.h)
    avatar_style_t avatar_style;
    bool avatar_style_dirty;
    int32_t acc_ox, acc_oy;
    int32_t acc_ant_x;
    bool acc_face_vis;
    bool acc_blush_hi;
    face_life_t life;
    face_pose_t pose;        // blended expression pose
    face_pose_t draw_pose;   // pose + active reactions, what gets drawn
    face_palette_t palette;
    face_expr_t expr;
    float pose_delta;
    face_expr_t ov_expr;     // short expression override (gesture or local event)
    float ov_until_s;
    char ov_text[24];
    float next_micro_s;      // next idle micro-behaviour
    bool yawned;
    face_expr_t whisper_expr;
    const char *whisper_react;

    // Animation & physics state
    float now_s;
    int64_t last_tick_us;
    float last_activity_s;
    float touch_until_s;
    float tap_pop;
    float glasses_t;         // 0..1 slide-down progress for reading glasses
    float pane_prog[PEBBLE_MAX_CODE_PANES];
    int8_t focus_pane;       // -1 while peeking over glasses, else 0..3
    bool work_peeking;       // periodic glance over the reading glasses
    float blink;

    float gx, gy;
    float vx, vy;
    float tx, ty;

    // IMU motion (buddy_motion.h), fed by buddy_ui's motion task
    float tilt_x, tilt_y;
    bool face_down;
    float last_pickup_hello_s;
    float shakes[PEBBLE_DIZZY_ANNOY];
    uint8_t shake_idx;

    // Tone voice rate limit (token bucket) and jitter seed
    float voice_tokens;
    float voice_stamp_s;
    float voice_last_s;
    uint32_t voice_rng;

    float w_work;
    float w_question;
    float w_done;
    float w_sleep;
    float effort;

    buddy_pebble_coach_cb_t coach;

    // Pointer gesture tracking
    bool pointer_down;
    int32_t press_x, press_y;
    int32_t last_x, last_y;
    float press_s;
    bool press_moved;
    bool press_long;
    bool press_rubbed;
    bool press_startled;
    int32_t rub_last_x;
    int8_t rub_dir;
    float rub_flips[PEBBLE_RUB_FLIPS];
    uint8_t rub_flip_idx;
    uint8_t press_flips;
    float taps[PEBBLE_ANNOY_TAPS];
    uint8_t tap_count;

    // Dirty caches to minimize LVGL invalidations / QSPI flushes
    eye_cache_t cache[2];
    lv_opa_t last_dot_opa;
    uint32_t last_dot_hex;
    uint32_t last_whisper_col;
    uint32_t last_sub_col;
    bool last_has_sub;
    bool panes_active;
    bool glasses_vis;
    int32_t glasses_ox;
    int32_t glasses_oy;
    lv_opa_t glasses_opa;
    uint32_t glasses_hex;
    bool bars_visible;
    uint8_t last_bar_cpu;
    uint8_t last_bar_ram;
} s_peb;

typedef struct {
    float w;
    float ind;
    uint32_t col;
} code_pattern_t;

#define PEBBLE_CODE_PAT_LEN 6
static const code_pattern_t s_pane_pats[PEBBLE_MAX_CODE_PANES][PEBBLE_CODE_PAT_LEN] = {
    {
        { 0.72f, 0.00f, 0xA8A093 }, { 0.56f, 0.12f, 0x98C7B3 }, { 0.80f, 0.12f, 0x8E897F },
        { 0.44f, 0.24f, 0xE09668 }, { 0.66f, 0.12f, 0xA8A093 }, { 0.38f, 0.00f, 0x8E897F },
    },
    {
        { 0.62f, 0.00f, 0xE09668 }, { 0.78f, 0.14f, 0xA8A093 }, { 0.48f, 0.14f, 0x98C7B3 },
        { 0.70f, 0.24f, 0x8E897F }, { 0.52f, 0.00f, 0xA8A093 }, { 0.64f, 0.14f, 0x98C7B3 },
    },
    {
        { 0.54f, 0.00f, 0x98C7B3 }, { 0.76f, 0.12f, 0x8E897F }, { 0.64f, 0.22f, 0xE09668 },
        { 0.42f, 0.12f, 0xA8A093 }, { 0.74f, 0.00f, 0x98C7B3 }, { 0.50f, 0.12f, 0xD8D0BF },
    },
    {
        { 0.68f, 0.00f, 0xD8D0BF }, { 0.50f, 0.14f, 0xE09668 }, { 0.74f, 0.14f, 0x98C7B3 },
        { 0.44f, 0.22f, 0x8E897F }, { 0.60f, 0.00f, 0xA8A093 }, { 0.56f, 0.14f, 0x98C7B3 },
    },
};

static const uint32_t s_pane_accents[PEBBLE_MAX_CODE_PANES] = {
    0x98C7B3, 0xE09668, 0xD8D0BF, 0x98C7B3,
};

static const float s_pane_speed[PEBBLE_MAX_CODE_PANES] = {
    1.00f, 1.24f, 0.86f, 1.38f,
};

static inline float clampf(float v, float lo, float hi)
{
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float lerpf(float a, float b, float t)
{
    return a + (b - a) * t;
}

static inline float smoothf(float x)
{
    x = clampf(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

static inline float ease_out_backf(float x)
{
    x = clampf(x, 0.0f, 1.0f);
    const float c1 = 1.70158f;
    const float c3 = c1 + 1.0f;
    float u = x - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

static int active_pane_count(void)
{
    int count = (int)s_peb.osv_running;
    if (count < 1) count = 1;
    if (count > PEBBLE_MAX_CODE_PANES) count = PEBBLE_MAX_CODE_PANES;
    return count;
}

static void calc_pane_rect(int count, int idx, int32_t *x, int32_t *w, int32_t *rad)
{
    int32_t pw = 196;
    int32_t gap = 0;
    int32_t r = 12;
    if (count == 2) {
        pw = 162; gap = 14;
    } else if (count == 3) {
        pw = 124; gap = 10;
    } else if (count >= 4) {
        pw = 94; gap = 8; r = 10;
    }
    int32_t total_w = count * pw + (count - 1) * gap;
    int32_t x0 = (BSP_LCD_H_RES - total_w) / 2;
    *x = x0 + idx * (pw + gap);
    *w = pw;
    *rad = r;
}

static float calc_target_effort(void)
{
    float c = (float)s_peb.osv_cpu / 100.0f;
    float r = fmaxf(0.0f, ((float)s_peb.osv_ram - 45.0f) / 55.0f);
    float th = (s_peb.osv_running > 1) ? (float)(s_peb.osv_running - 1) * 0.10f : 0.0f;
    return clampf(c * 0.72f + r * 0.34f + th, 0.08f, 1.0f);
}

static void set_timer_period(uint32_t period_ms)
{
    if (!s_peb.timer || s_peb.timer_period_ms == period_ms) return;
    s_peb.timer_period_ms = period_ms;
    lv_timer_set_period(s_peb.timer, period_ms);
}

static void resume_pebble_timer(void)
{
    s_peb.sleep_frozen = false;
    s_peb.last_tick_us = esp_timer_get_time();
    if (s_peb.timer && s_peb.visible) {
        lv_timer_resume(s_peb.timer);
    }
}

static bool override_active(void)
{
    return s_peb.now_s < s_peb.ov_until_s;
}

static void set_override(face_expr_t e, float dur_s, const char *text)
{
    s_peb.ov_expr = e;
    s_peb.ov_until_s = s_peb.now_s + dur_s;
    snprintf(s_peb.ov_text, sizeof(s_peb.ov_text), "%s", text ? text : "");
}

static void clear_override(void)
{
    s_peb.ov_until_s = 0.0f;
    s_peb.ov_text[0] = '\0';
}

static void react(face_react_t r, int eye)
{
    face_react_start(&s_peb.life, r, s_peb.now_s, eye);
}

static void schedule_micro(float min_s, float span_s)
{
    s_peb.next_micro_s = s_peb.now_s + min_s + face_life_rand(&s_peb.life) * span_s;
}

static void note_activity(void)
{
    s_peb.last_activity_s = s_peb.now_s;
    s_peb.yawned = false;
    schedule_micro(6.0f, 6.0f);
}

static void feel(buddy_mood_event_t e)
{
    buddy_mood_event(&s_peb.feel, e);
}

// Tone voice: only for moments the user caused (touch, motion) and a few events, never
// for idle micro-behaviours. Quiet at night; rate-limited. The audio layer drops it when
// the voice is turned off (Dispositivo -> Voz) or a chime is playing.
static void speak(buddy_voice_kind_t k)
{
    float now = s_peb.now_s;
    if (!s_peb.visible || s_peb.night) return;
    s_peb.voice_tokens = fminf(PEBBLE_VOICE_BURST,
                               s_peb.voice_tokens + (now - s_peb.voice_stamp_s) / PEBBLE_VOICE_REFILL_S);
    s_peb.voice_stamp_s = now;
    if (s_peb.voice_tokens < 1.0f || (now - s_peb.voice_last_s) < PEBBLE_VOICE_MIN_GAP_S) return;

    buddy_clip_t clip;
    buddy_voice_clip(k, s_peb.feel.humor, s_peb.feel.energy, &s_peb.voice_rng, &clip);
    if (buddy_audio_play_clip(&clip, true) == ESP_OK) {
        s_peb.voice_tokens -= 1.0f;
        s_peb.voice_last_s = now;
    }
}

// Night or low energy: bored, yawning and asleep sooner.
bool buddy_ui_pebble_on_desk(void)
{
#if CONFIG_BUDDY_DESK_COMPANION
    return s_peb.vbus_prev && !s_peb.night;
#else
    return false;
#endif
}

static bool sleepy_schedule(void)
{
    if (buddy_ui_pebble_on_desk()) return false;
    return s_peb.night || s_peb.feel.energy < 0.35f;
}

static float idle_bored_s(void)
{
    return buddy_ui_pebble_on_desk() ? PEBBLE_DESK_BORED_S : PEBBLE_BORED_S;
}

static float idle_yawn_s(void)
{
    if (buddy_ui_pebble_on_desk()) return PEBBLE_DESK_YAWN_S;
    return sleepy_schedule() ? PEBBLE_SLEEPY_YAWN_S : PEBBLE_YAWN_S;
}

static float idle_sleep_s(void)
{
    if (buddy_ui_pebble_on_desk()) return PEBBLE_DESK_SLEEP_S;
    return sleepy_schedule() ? PEBBLE_SLEEPY_SLEEP_S : PEBBLE_IDLE_SLEEP_S;
}

// Integrates the slow mood with wall time; the interval since the last call is
// credited to the context that was true during it (asleep, charging, night).
static void tick_feel(void)
{
    int64_t now_us = esp_timer_get_time();
    if (s_peb.feel_last_us > 0) {
        float dt = (float)(now_us - s_peb.feel_last_us) / 1000000.0f;
        buddy_mood_tick(&s_peb.feel, dt, &s_peb.feel_ctx);
    }
    s_peb.feel_last_us = now_us;
    s_peb.feel_ctx.sleeping = s_peb.sleeping || s_peb.sleep_frozen || !s_peb.visible;
    s_peb.feel_ctx.charging = s_peb.vbus_prev;
    s_peb.feel_ctx.night = s_peb.night;
}

// Which face to show now: sleep, then a short override, then the mood with its
// slow local variants (impatient, proud, thinking, sad, tired, bored).
static face_expr_t resolve_expr(void)
{
    if (s_peb.sleeping) return FACE_EXPR_SLEEP;
    if (override_active()) return s_peb.ov_expr;

    float now = s_peb.now_s;
    switch (s_peb.mood) {
    case PEBBLE_MOOD_QUESTION:
        return (now - s_peb.question_since_s >= PEBBLE_IMPATIENT_S) ? FACE_EXPR_IMPACIENTE
                                                                    : FACE_EXPR_QUESTION;
    case PEBBLE_MOOD_DONE:
        return s_peb.done_proud ? FACE_EXPR_ORGULLOSO : FACE_EXPR_DONE;
    case PEBBLE_MOOD_ERROR:
        return FACE_EXPR_TRISTE;
    case PEBBLE_MOOD_NOTIFY:
        return (s_peb.notify_level == BUDDY_NOTIFY_OK) ? FACE_EXPR_DONE
             : (s_peb.notify_level == BUDDY_NOTIFY_ERROR) ? FACE_EXPR_TRISTE : FACE_EXPR_LISTEN;
    case PEBBLE_MOOD_MESSAGE:
        return FACE_EXPR_CONTENTO;
    case PEBBLE_MOOD_WORKING:
        return (now < s_peb.think_until_s) ? FACE_EXPR_PENSANDO : FACE_EXPR_WORKING;
    case PEBBLE_MOOD_OFFLINE:
        return (now - s_peb.offline_since_s >= PEBBLE_SAD_OFFLINE_S) ? FACE_EXPR_TRISTE
                                                                     : FACE_EXPR_OFFLINE;
    case PEBBLE_MOOD_NEEDS_QR:
        return FACE_EXPR_OFFLINE;
    case PEBBLE_MOOD_CONNECTING:
        return FACE_EXPR_LISTEN;
    case PEBBLE_MOOD_IDLE:
    default:
        if (s_peb.battery_low || s_peb.feel.energy < PEBBLE_LOW_ENERGY) return FACE_EXPR_CANSADO;
        if (sleepy_schedule()) {
            // At night boredom turns into sleepiness
            return (now - s_peb.last_activity_s >= PEBBLE_SLEEPY_BORED_S) ? FACE_EXPR_CANSADO
                                                                          : FACE_EXPR_IDLE;
        }
        if (now - s_peb.last_activity_s >= idle_bored_s()) return FACE_EXPR_ABURRIDO;
        return FACE_EXPR_IDLE;
    }
}

static void set_whisper_texts(const char *main_txt, lv_color_t main_col,
                              const char *sub_txt, lv_color_t sub_col,
                              bool show_bars)
{
    bool has_sub = (sub_txt && sub_txt[0] != '\0');
    bool layout_changed = (has_sub != s_peb.last_has_sub) || (show_bars != s_peb.bars_visible);
    uint32_t main_hex = lv_color_to_u32(main_col);
    uint32_t sub_hex = lv_color_to_u32(sub_col);

    if (s_peb.lbl_whisper) {
        if (strcmp(main_txt, s_peb.last_whisper) != 0) {
            strncpy(s_peb.last_whisper, main_txt, sizeof(s_peb.last_whisper) - 1);
            s_peb.last_whisper[sizeof(s_peb.last_whisper) - 1] = '\0';
            lv_label_set_text(s_peb.lbl_whisper, s_peb.last_whisper);
        }
        if (main_hex != s_peb.last_whisper_col) {
            s_peb.last_whisper_col = main_hex;
            lv_obj_set_style_text_color(s_peb.lbl_whisper, main_col, 0);
        }
        if (layout_changed) {
            // Shift main whisper slightly higher when sub-line or bars are shown
            lv_obj_align(s_peb.lbl_whisper, LV_ALIGN_BOTTOM_MID, 0,
                         has_sub ? (show_bars ? -74 : -64) : -42);
        }
    }

    if (s_peb.lbl_sub) {
        if (has_sub != s_peb.last_has_sub) {
            lv_obj_set_hidden(s_peb.lbl_sub, !has_sub);
        }
        if (has_sub) {
            if (strcmp(sub_txt, s_peb.last_sub) != 0) {
                strncpy(s_peb.last_sub, sub_txt, sizeof(s_peb.last_sub) - 1);
                s_peb.last_sub[sizeof(s_peb.last_sub) - 1] = '\0';
                lv_label_set_text(s_peb.lbl_sub, s_peb.last_sub);
            }
            if (sub_hex != s_peb.last_sub_col) {
                s_peb.last_sub_col = sub_hex;
                lv_obj_set_style_text_color(s_peb.lbl_sub, sub_col, 0);
            }
            if (layout_changed) {
                lv_obj_align(s_peb.lbl_sub, LV_ALIGN_BOTTOM_MID, 0, show_bars ? -48 : -38);
            }
        }
    }
    s_peb.last_has_sub = has_sub;

    if (s_peb.bar_cpu && s_peb.bar_ram) {
        if (show_bars != s_peb.bars_visible) {
            s_peb.bars_visible = show_bars;
            lv_obj_set_hidden(s_peb.bar_cpu, !show_bars);
            lv_obj_set_hidden(s_peb.bar_ram, !show_bars);
        }
        if (show_bars) {
            if (s_peb.osv_cpu != s_peb.last_bar_cpu) {
                s_peb.last_bar_cpu = s_peb.osv_cpu;
                lv_bar_set_value(s_peb.bar_cpu, s_peb.osv_cpu, LV_ANIM_OFF);
                lv_obj_set_style_bg_color(s_peb.bar_cpu,
                                          (s_peb.osv_cpu >= 75) ? COL_WARN : lv_color_hex(0xB8B0A0),
                                          LV_PART_INDICATOR);
            }
            if (s_peb.osv_ram != s_peb.last_bar_ram) {
                s_peb.last_bar_ram = s_peb.osv_ram;
                lv_bar_set_value(s_peb.bar_ram, s_peb.osv_ram, LV_ANIM_OFF);
                lv_obj_set_style_bg_color(s_peb.bar_ram,
                                          (s_peb.osv_ram >= 80) ? COL_WARN : COL_OK,
                                          LV_PART_INDICATOR);
            }
        }
    }
}

// Whisper texts are ASCII only: the built-in Montserrat fonts have no tildes or enye.
static void update_whisper_label(void)
{
    if (!s_peb.lbl_whisper) return;

    char main_buf[56];
    char sub_buf[48] = {0};
    lv_color_t main_col = COL_DIM;
    lv_color_t sub_col = COL_DIM;
    bool bars = false;
    face_expr_t ex = s_peb.expr;

    s_peb.whisper_expr = ex;
    s_peb.whisper_react = face_react_whisper(&s_peb.life, s_peb.now_s);

    if (s_peb.sleeping) {
        snprintf(main_buf, sizeof(main_buf), "%s",
                 s_peb.clock_text[0] ? s_peb.clock_text : "minivaldo");
        set_whisper_texts(main_buf, lv_color_hex(0x423F39), NULL, COL_DIM, false);
        return;
    }

    if (s_peb.mood == PEBBLE_MOOD_QUESTION) {
        if (s_peb.waiting_title[0] != '\0') {
            snprintf(main_buf, sizeof(main_buf), "?  %s", s_peb.waiting_title);
        } else {
            snprintf(main_buf, sizeof(main_buf), "?  Osvaldo tiene pregunta");
        }
        if (ex == FACE_EXPR_IMPACIENTE) {
            unsigned mins = (unsigned)((s_peb.now_s - s_peb.question_since_s) / 60.0f);
            snprintf(sub_buf, sizeof(sub_buf), "esperando hace %u min", mins);
        } else {
            snprintf(sub_buf, sizeof(sub_buf), "esperando respuesta");
        }
        main_col = lv_color_hex(0xF6BC8D);
        sub_col = lv_color_hex(0x8E735E);
    } else if (s_peb.mood == PEBBLE_MOOD_DONE) {
        if (s_peb.done_title[0] != '\0') {
            snprintf(main_buf, sizeof(main_buf), LV_SYMBOL_OK "  %s", s_peb.done_title);
        } else {
            snprintf(main_buf, sizeof(main_buf), LV_SYMBOL_OK "  Thread completado");
        }
        if (ex == FACE_EXPR_ORGULLOSO) {
            snprintf(sub_buf, sizeof(sub_buf), "%u min de pega, bien ahi", (unsigned)s_peb.done_run_min);
        } else {
            snprintf(sub_buf, sizeof(sub_buf), "osvaldo termino");
        }
        main_col = COL_OK;
        sub_col = lv_color_hex(0x607A6F);
    } else if (s_peb.mood == PEBBLE_MOOD_MESSAGE) {
        snprintf(main_buf, sizeof(main_buf), "\xE2\x99\xA5  De %.28s",
                 s_peb.msg_from[0] ? s_peb.msg_from : "Mensaje");
        snprintf(sub_buf, sizeof(sub_buf), "%.44s",
                 s_peb.msg_preview[0] ? s_peb.msg_preview : "tocar para abrir");
        main_col = lv_color_hex(0xF28B9C);
        sub_col = COL_ACCENT_SOFT;
    } else if (s_peb.mood == PEBBLE_MOOD_NOTIFY) {
        snprintf(main_buf, sizeof(main_buf), LV_SYMBOL_BELL "  %.48s", s_peb.notify_title[0] ? s_peb.notify_title : "aviso");
        snprintf(sub_buf, sizeof(sub_buf), "%s", s_peb.notify_source[0] ? s_peb.notify_source : "aviso de osvaldo");
        if (s_peb.notify_level == BUDDY_NOTIFY_OK) {
            main_col = COL_OK;
            sub_col = lv_color_hex(0x607A6F);
        } else if (s_peb.notify_level == BUDDY_NOTIFY_ERROR) {
            main_col = COL_ERR;
            sub_col = lv_color_hex(0x8A5A51);
        } else {
            main_col = COL_ACCENT_SOFT;
            sub_col = COL_MUTED;
        }
    } else if (s_peb.mood == PEBBLE_MOOD_ERROR) {
        snprintf(main_buf, sizeof(main_buf), "uf, se cayo un thread");
        snprintf(sub_buf, sizeof(sub_buf), "%s", s_peb.error_title[0] ? s_peb.error_title : "revisa osvaldo");
        main_col = COL_ERR;
        sub_col = lv_color_hex(0x8A5A51);
    } else if (s_peb.mood == PEBBLE_MOOD_WORKING) {
        if (s_peb.osv_running == 1 && s_peb.active_title[0] != '\0') {
            snprintf(main_buf, sizeof(main_buf), "%s", s_peb.active_title);
        } else {
            snprintf(main_buf, sizeof(main_buf), "%u threads activos", (unsigned)s_peb.osv_running);
        }
        snprintf(sub_buf, sizeof(sub_buf), "CPU %2u%%     RAM %2u%%",
                 (unsigned)s_peb.osv_cpu, (unsigned)s_peb.osv_ram);
        main_col = COL_MUTED;
        sub_col = lv_color_hex(0x6B675E);
        bars = true;
    } else if (s_peb.mood == PEBBLE_MOOD_OFFLINE) {
        snprintf(main_buf, sizeof(main_buf), "sin wi-fi  " LV_SYMBOL_BULLET "  tocar");
        main_col = COL_WARN;
    } else if (s_peb.mood == PEBBLE_MOOD_NEEDS_QR) {
        snprintf(main_buf, sizeof(main_buf), "tailscale  " LV_SYMBOL_BULLET "  escanear qr");
        main_col = COL_WARN;
    } else if (s_peb.mood == PEBBLE_MOOD_CONNECTING) {
        snprintf(main_buf, sizeof(main_buf), "conectando...");
        main_col = COL_MUTED;
    } else if (override_active() && s_peb.ov_text[0] != '\0') {
        snprintf(main_buf, sizeof(main_buf), "%s", s_peb.ov_text);
        main_col = (ex == FACE_EXPR_MOLESTO || ex == FACE_EXPR_ASUSTADO) ? COL_WARN
                 : (ex == FACE_EXPR_CONTENTO) ? COL_OK : COL_MUTED;
    } else if (ex == FACE_EXPR_CARGANDO) {
        snprintf(main_buf, sizeof(main_buf), "cargando  " LV_SYMBOL_BULLET "  %s",
                 s_peb.power_text[0] ? s_peb.power_text : "USB");
        main_col = COL_OK;
    } else if (ex == FACE_EXPR_CANSADO) {
        snprintf(main_buf, sizeof(main_buf), "%s  " LV_SYMBOL_BULLET "  %s  " LV_SYMBOL_BULLET "  tengo sueno",
                 s_peb.clock_text, s_peb.power_text);
        main_col = COL_MUTED;
    } else if (s_peb.ota_available && s_peb.ota_ver[0] != '\0') {
        snprintf(main_buf, sizeof(main_buf), "v%s lista  " LV_SYMBOL_BULLET "  ota", s_peb.ota_ver);
        main_col = COL_OK;
    } else if (s_peb.clock_text[0] != '\0' && s_peb.power_text[0] != '\0') {
        if (s_peb.osv_reachable) {
            snprintf(main_buf, sizeof(main_buf), "%s  " LV_SYMBOL_BULLET "  %s  " LV_SYMBOL_BULLET "  osvaldo",
                     s_peb.clock_text, s_peb.power_text);
        } else {
            snprintf(main_buf, sizeof(main_buf), "%s  " LV_SYMBOL_BULLET "  %s",
                     s_peb.clock_text, s_peb.power_text);
        }
    } else {
        snprintf(main_buf, sizeof(main_buf), "minivaldo");
    }

    // A short reaction speaks over the main line for a moment (layout stays put)
    if (s_peb.whisper_react) {
        snprintf(main_buf, sizeof(main_buf), "%s", s_peb.whisper_react);
        main_col = COL_ACCENT_SOFT;
    }

    set_whisper_texts(main_buf, main_col, sub_buf[0] ? sub_buf : NULL, sub_col, bars);
}

static void apply_eye_palette(int i, face_palette_t pal)
{
    if (s_peb.cache[i].palette == pal && !s_peb.avatar_style_dirty) return;
    s_peb.cache[i].palette = pal;

    const avatar_style_spec_t *sp = avatar_style_get_spec(s_peb.avatar_style);
    if ((unsigned)pal >= FACE_PAL_COUNT) pal = FACE_PAL_NORMAL;
    lv_color_t top_c = lv_color_hex(sp->eye_top[pal]);
    lv_color_t bot_c = lv_color_hex(sp->eye_bot[pal]);
    lv_obj_set_style_bg_color(s_peb.eyes[i], top_c, 0);
    lv_obj_set_style_bg_grad_color(s_peb.eyes[i], bot_c, 0);

    if (sp->has_visor_glow && pal != FACE_PAL_SLEEP) {
        lv_obj_set_style_border_width(s_peb.eyes[i], 2, 0);
        lv_obj_set_style_border_color(s_peb.eyes[i], lv_color_hex(sp->accent_hex), 0);
        lv_obj_set_style_border_opa(s_peb.eyes[i], LV_OPA_70, 0);
    } else {
        lv_obj_set_style_border_width(s_peb.eyes[i], 0, 0);
    }
}

static void configure_avatar_style_static(void)
{
    const avatar_style_spec_t *sp = avatar_style_get_spec(s_peb.avatar_style);
    s_peb.avatar_style_dirty = false;
    s_peb.acc_ox = INT32_MIN;
    s_peb.acc_oy = INT32_MIN;
    s_peb.acc_ant_x = INT32_MIN;
    s_peb.acc_face_vis = false;
    s_peb.acc_blush_hi = false;

    // 1. Reset eye caches & tilt
    for (int i = 0; i < 2; i++) {
        s_peb.cache[i].palette = (face_palette_t)-1;
        s_peb.cache[i].w = -1;
        s_peb.cache[i].h = -1;
        s_peb.cache[i].r = -1;
        int16_t rot = (i == 0) ? (int16_t)(sp->eye_tilt_deg * 10) : (int16_t)(-sp->eye_tilt_deg * 10);
        lv_obj_set_style_transform_rotation(s_peb.eyes[i], rot, 0);

        // Configure in-eye details (sparkles, pixel blocks, scanlines, or owl pupil)
        bool show_big = false, show_sm = false, show_scan = false;
        if (sp->eye_detail == AVATAR_EYE_DETAIL_SPARKLE) {
            show_big = show_sm = true;
            lv_obj_set_size(s_peb.eye_glint_big[i], 20, 20);
            lv_obj_set_style_radius(s_peb.eye_glint_big[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(s_peb.eye_glint_big[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(s_peb.eye_glint_big[i], LV_OPA_COVER, 0);

            lv_obj_set_size(s_peb.eye_glint_sm[i], 10, 10);
            lv_obj_set_style_radius(s_peb.eye_glint_sm[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(s_peb.eye_glint_sm[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(s_peb.eye_glint_sm[i], LV_OPA_80, 0);
        } else if (sp->eye_detail == AVATAR_EYE_DETAIL_PIXEL) {
            show_big = show_sm = true;
            lv_color_t gc = lv_color_hex(sp->accent_hex ? sp->accent_hex : 0xE6FFEA);
            lv_obj_set_size(s_peb.eye_glint_big[i], 16, 16);
            lv_obj_set_style_radius(s_peb.eye_glint_big[i], 0, 0);
            lv_obj_set_style_bg_color(s_peb.eye_glint_big[i], gc, 0);
            lv_obj_set_style_bg_opa(s_peb.eye_glint_big[i], LV_OPA_COVER, 0);

            lv_obj_set_size(s_peb.eye_glint_sm[i], 9, 9);
            lv_obj_set_style_radius(s_peb.eye_glint_sm[i], 0, 0);
            lv_obj_set_style_bg_color(s_peb.eye_glint_sm[i], gc, 0);
            lv_obj_set_style_bg_opa(s_peb.eye_glint_sm[i], LV_OPA_70, 0);
        } else if (sp->eye_detail == AVATAR_EYE_DETAIL_PUPIL) {
            show_big = show_sm = true;
            lv_obj_set_size(s_peb.eye_glint_big[i], 42, 42);
            lv_obj_set_style_radius(s_peb.eye_glint_big[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(s_peb.eye_glint_big[i], lv_color_hex(0x16120E), 0);
            lv_obj_set_style_bg_opa(s_peb.eye_glint_big[i], LV_OPA_COVER, 0);

            lv_obj_set_size(s_peb.eye_glint_sm[i], 12, 12);
            lv_obj_set_style_radius(s_peb.eye_glint_sm[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(s_peb.eye_glint_sm[i], lv_color_hex(0xFFFFFF), 0);
            lv_obj_set_style_bg_opa(s_peb.eye_glint_sm[i], LV_OPA_COVER, 0);
        } else if (sp->eye_detail == AVATAR_EYE_DETAIL_SCANLINES) {
            show_scan = true;
        }
        lv_obj_set_hidden(s_peb.eye_glint_big[i], !show_big);
        lv_obj_set_hidden(s_peb.eye_glint_sm[i], !show_sm);
        lv_obj_set_hidden(s_peb.eye_scan[i][0], !show_scan);
        lv_obj_set_hidden(s_peb.eye_scan[i][1], !show_scan);
    }

    // 2. Ears / tufts
    bool show_ears = (sp->ear_kind != AVATAR_EAR_NONE);
    for (int i = 0; i < 2; i++) {
        lv_obj_set_hidden(s_peb.ear_outer[i], !show_ears);
        lv_obj_set_hidden(s_peb.ear_inner[i], !show_ears);
        if (!show_ears) continue;

        lv_obj_set_style_bg_color(s_peb.ear_outer[i], lv_color_hex(sp->ear_outer_hex), 0);
        lv_obj_set_style_bg_color(s_peb.ear_inner[i], lv_color_hex(sp->ear_inner_hex), 0);
        int32_t side = (i == 0) ? -1 : 1;

        if (sp->ear_kind == AVATAR_EAR_CAT) {
            lv_obj_set_size(s_peb.ear_outer[i], 64, 68);
            lv_obj_set_style_radius(s_peb.ear_outer[i], 14, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.ear_outer[i], 32, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.ear_outer[i], 34, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_outer[i], side * 260, 0);

            lv_obj_set_size(s_peb.ear_inner[i], 34, 40);
            lv_obj_set_style_radius(s_peb.ear_inner[i], 9, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.ear_inner[i], 17, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.ear_inner[i], 20, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_inner[i], side * 260, 0);
        } else if (sp->ear_kind == AVATAR_EAR_BUNNY) {
            lv_obj_set_size(s_peb.ear_outer[i], 42, 108);
            lv_obj_set_style_radius(s_peb.ear_outer[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.ear_outer[i], 21, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.ear_outer[i], 54, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_outer[i], side * 90, 0);

            lv_obj_set_size(s_peb.ear_inner[i], 20, 74);
            lv_obj_set_style_radius(s_peb.ear_inner[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.ear_inner[i], 10, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.ear_inner[i], 37, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_inner[i], side * 90, 0);
        } else if (sp->ear_kind == AVATAR_EAR_BEAR) {
            lv_obj_set_size(s_peb.ear_outer[i], 76, 76);
            lv_obj_set_style_radius(s_peb.ear_outer[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_outer[i], 0, 0);

            lv_obj_set_size(s_peb.ear_inner[i], 40, 40);
            lv_obj_set_style_radius(s_peb.ear_inner[i], LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_inner[i], 0, 0);
        } else if (sp->ear_kind == AVATAR_EAR_OWL_TUFTS) {
            lv_obj_set_size(s_peb.ear_outer[i], 74, 24);
            lv_obj_set_style_radius(s_peb.ear_outer[i], 10, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.ear_outer[i], 37, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.ear_outer[i], 12, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_outer[i], side * -280, 0);

            lv_obj_set_size(s_peb.ear_inner[i], 46, 10);
            lv_obj_set_style_radius(s_peb.ear_inner[i], 5, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.ear_inner[i], 23, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.ear_inner[i], 5, 0);
            lv_obj_set_style_transform_rotation(s_peb.ear_inner[i], side * -280, 0);
        }
    }

    // 3. Alien antenna & Ghost sparks
    lv_obj_set_hidden(s_peb.ant_stem, !sp->has_antenna);
    lv_obj_set_hidden(s_peb.ant_bulb, !sp->has_antenna);
    if (sp->has_antenna) {
        lv_obj_set_style_bg_color(s_peb.ant_stem, lv_color_hex(sp->eye_bot[FACE_PAL_NORMAL]), 0);
        lv_obj_set_style_bg_color(s_peb.ant_bulb, lv_color_hex(sp->accent_hex), 0);
    }
    for (int i = 0; i < 2; i++) {
        lv_obj_set_hidden(s_peb.ghost_sparks[i], !sp->has_ghost_sparks);
        if (sp->has_ghost_sparks) {
            lv_obj_set_style_bg_color(s_peb.ghost_sparks[i], lv_color_hex(sp->accent_hex), 0);
        }
    }

    // 4. Cheeks, snout, nose & mouth
    for (int i = 0; i < 2; i++) {
        if (sp->blush_hex) {
            lv_obj_set_style_bg_color(s_peb.cheek_blush[i], lv_color_hex(sp->blush_hex), 0);
        }
        lv_obj_set_hidden(s_peb.cheek_blush[i], sp->blush_hex == 0);
    }

    lv_obj_set_hidden(s_peb.snout_bg, sp->mouth_kind != AVATAR_MOUTH_BEAR);
    if (sp->mouth_kind == AVATAR_MOUTH_BEAR) {
        lv_obj_set_style_bg_color(s_peb.snout_bg, lv_color_hex(sp->snout_hex), 0);
    }

    bool show_nose = (sp->mouth_kind != AVATAR_MOUTH_NONE);
    lv_obj_set_hidden(s_peb.nose_obj, !show_nose);
    if (show_nose) {
        lv_obj_set_style_bg_color(s_peb.nose_obj, lv_color_hex(sp->nose_hex), 0);
        if (sp->mouth_kind == AVATAR_MOUTH_BEAK) {
            lv_obj_set_size(s_peb.nose_obj, 22, 22);
            lv_obj_set_style_radius(s_peb.nose_obj, 4, 0);
            lv_obj_set_style_transform_pivot_x(s_peb.nose_obj, 11, 0);
            lv_obj_set_style_transform_pivot_y(s_peb.nose_obj, 11, 0);
            lv_obj_set_style_transform_rotation(s_peb.nose_obj, 450, 0);
        } else if (sp->mouth_kind == AVATAR_MOUTH_BEAR) {
            lv_obj_set_size(s_peb.nose_obj, 26, 17);
            lv_obj_set_style_radius(s_peb.nose_obj, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_transform_rotation(s_peb.nose_obj, 0, 0);
        } else {
            lv_obj_set_size(s_peb.nose_obj, 20, 13);
            lv_obj_set_style_radius(s_peb.nose_obj, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_transform_rotation(s_peb.nose_obj, 0, 0);
        }
    }

    bool show_cat_mouth = (sp->mouth_kind == AVATAR_MOUTH_CAT);
    lv_obj_set_hidden(s_peb.mouth_l, !show_cat_mouth);
    lv_obj_set_hidden(s_peb.mouth_r, !show_cat_mouth);
    if (show_cat_mouth && sp->accent_hex) {
        lv_obj_set_style_arc_color(s_peb.mouth_l, lv_color_hex(sp->accent_hex), LV_PART_MAIN);
        lv_obj_set_style_arc_color(s_peb.mouth_r, lv_color_hex(sp->accent_hex), LV_PART_MAIN);
    }
}

static void render_avatar_accessories(float t, float breath)
{
    const avatar_style_spec_t *sp = avatar_style_get_spec(s_peb.avatar_style);
    if (s_peb.avatar_style_dirty) {
        configure_avatar_style_static();
    }

    bool sleep = (s_peb.w_sleep > 0.5f);
    bool busy_panes = (s_peb.w_work > 0.25f);
    int32_t ox = (int32_t)lroundf(s_peb.gx * 16.0f);
    int32_t oy = (int32_t)lroundf(s_peb.gy * 10.0f + s_peb.draw_pose.base_y * 0.6f + breath * 2.0f);

    // 1. Ears / owl tufts
    if (sp->ear_kind != AVATAR_EAR_NONE && (ox != s_peb.acc_ox || oy != s_peb.acc_oy)) {
        lv_opa_t eopa = sleep ? LV_OPA_50 : LV_OPA_COVER;
        for (int i = 0; i < 2; i++) {
            int32_t side = (i == 0) ? -1 : 1;
            int32_t ex = 0, ey = 0, ix = 0, iy = 0;
            if (sp->ear_kind == AVATAR_EAR_CAT) {
                ex = PEBBLE_CENTER_X + side * 106 - 32 + ox;
                ey = 98 + oy + (sleep ? 10 : 0);
                ix = ex + 15;
                iy = ey + 15;
            } else if (sp->ear_kind == AVATAR_EAR_BUNNY) {
                ex = PEBBLE_CENTER_X + side * 74 - 21 + ox;
                ey = 56 + oy + (sleep ? 14 : 0);
                ix = ex + 11;
                iy = ey + 18;
            } else if (sp->ear_kind == AVATAR_EAR_BEAR) {
                ex = PEBBLE_CENTER_X + side * 114 - 38 + ox;
                ey = 96 + oy + (sleep ? 8 : 0);
                ix = ex + 18;
                iy = ey + 18;
            } else if (sp->ear_kind == AVATAR_EAR_OWL_TUFTS) {
                ex = PEBBLE_CENTER_X + side * 106 - 37 + ox;
                ey = 128 + oy + (sleep ? 8 : 0);
                ix = ex + 14;
                iy = ey + 7;
            }
            lv_obj_set_pos(s_peb.ear_outer[i], ex, ey);
            lv_obj_set_pos(s_peb.ear_inner[i], ix, iy);
            lv_obj_set_style_bg_opa(s_peb.ear_outer[i], eopa, 0);
            lv_obj_set_style_bg_opa(s_peb.ear_inner[i], sleep ? LV_OPA_40 : LV_OPA_90, 0);
        }
    }

    // 2. Alien swaying antenna
    if (sp->has_antenna) {
        int32_t sway = (int32_t)lroundf((sleep ? 0.0f : sinf(t * 2.4f) * 8.0f) + s_peb.gx * 16.0f);
        if (sway != s_peb.acc_ant_x || oy != s_peb.acc_oy) {
            s_peb.acc_ant_x = sway;
            int32_t ay = 68 + oy + (sleep ? 10 : 0);
            lv_obj_set_pos(s_peb.ant_stem, PEBBLE_CENTER_X - 4 + sway / 2, ay + 24);
            lv_obj_set_pos(s_peb.ant_bulb, PEBBLE_CENTER_X - 15 + sway, ay);
            lv_obj_set_style_bg_opa(s_peb.ant_bulb, sleep ? LV_OPA_40 : LV_OPA_COVER, 0);
        }
    }

    // 3. Ghost floating sparks
    if (sp->has_ghost_sparks) {
        int32_t bob = sleep ? 0 : (int32_t)lroundf(sinf(t * 2.2f) * 8.0f);
        int32_t sp_y0 = 166 + oy + bob;
        int32_t sp_y1 = 264 + oy - bob;
        lv_obj_set_pos(s_peb.ghost_sparks[0], 68 + ox / 2, sp_y0);
        lv_obj_set_pos(s_peb.ghost_sparks[1], 392 + ox / 2, sp_y1);
        lv_opa_t sopa = sleep ? LV_OPA_20 : LV_OPA_60;
        lv_obj_set_style_bg_opa(s_peb.ghost_sparks[0], sopa, 0);
        lv_obj_set_style_bg_opa(s_peb.ghost_sparks[1], sopa, 0);
    }

    // 4. Lower-face accents (blush, snout, nose, :3 mouth) — hidden while sleeping or working panes active
    bool show_face = !sleep && !busy_panes;
    bool happy_hi = (s_peb.draw_pose.smile > 0.30f || s_peb.mood == PEBBLE_MOOD_MESSAGE);

    if (sp->blush_hex != 0) {
        if (show_face != s_peb.acc_face_vis || ox != s_peb.acc_ox || oy != s_peb.acc_oy || happy_hi != s_peb.acc_blush_hi) {
            for (int i = 0; i < 2; i++) {
                lv_obj_set_hidden(s_peb.cheek_blush[i], !show_face);
                if (show_face) {
                    int32_t side = (i == 0) ? -1 : 1;
                    int32_t bx = PEBBLE_CENTER_X + side * (int32_t)(FACE_EYE_GAP + 24) - 20 + ox;
                    int32_t by = PEBBLE_CENTER_Y + (happy_hi ? 40 : 62) + oy;
                    lv_obj_set_pos(s_peb.cheek_blush[i], bx, by);
                    lv_obj_set_style_bg_opa(s_peb.cheek_blush[i], happy_hi ? LV_OPA_70 : LV_OPA_40, 0);
                }
            }
        }
    }

    if (sp->mouth_kind != AVATAR_MOUTH_NONE &&
        (show_face != s_peb.acc_face_vis || ox != s_peb.acc_ox || oy != s_peb.acc_oy)) {
        int32_t ny = PEBBLE_CENTER_Y + (sp->mouth_kind == AVATAR_MOUTH_BEAK ? 42 : 48) + oy;
        lv_obj_set_hidden(s_peb.nose_obj, !show_face);
        if (sp->mouth_kind == AVATAR_MOUTH_BEAR) {
            lv_obj_set_hidden(s_peb.snout_bg, !show_face);
            if (show_face) {
                lv_obj_set_pos(s_peb.snout_bg, PEBBLE_CENTER_X - 44 + ox, ny - 6);
                lv_obj_set_pos(s_peb.nose_obj, PEBBLE_CENTER_X - 13 + ox, ny + 2);
            }
        } else if (sp->mouth_kind == AVATAR_MOUTH_BEAK) {
            if (show_face) {
                lv_obj_set_pos(s_peb.nose_obj, PEBBLE_CENTER_X - 11 + ox, ny);
            }
        } else if (sp->mouth_kind == AVATAR_MOUTH_CAT) {
            lv_obj_set_hidden(s_peb.mouth_l, !show_face);
            lv_obj_set_hidden(s_peb.mouth_r, !show_face);
            if (show_face) {
                lv_obj_set_pos(s_peb.nose_obj, PEBBLE_CENTER_X - 10 + ox, ny);
                lv_obj_set_pos(s_peb.mouth_l, PEBBLE_CENTER_X - 22 + ox, ny + 6);
                lv_obj_set_pos(s_peb.mouth_r, PEBBLE_CENTER_X - 2 + ox, ny + 6);
            }
        } else { // AVATAR_MOUTH_BUNNY
            if (show_face) {
                lv_obj_set_pos(s_peb.nose_obj, PEBBLE_CENTER_X - 10 + ox, ny + 2);
            }
        }
    }

    s_peb.acc_ox = ox;
    s_peb.acc_oy = oy;
    s_peb.acc_face_vis = show_face;
    s_peb.acc_blush_hi = happy_hi;
}

static void set_power_mode(buddy_pebble_power_mode_t mode)
{
    if (s_peb.power_mode == mode) return;
    bool was_sleeping = s_peb.sleeping;
    bool sleep_now = (mode == PEBBLE_POWER_SLEEP);
    s_peb.power_mode = mode;
    s_peb.sleeping = sleep_now;

    // First wake of the morning: a proper good morning
    if (was_sleeping && !sleep_now && s_peb.time_synced && s_peb.hour >= 7 && s_peb.hour < 11 &&
        s_peb.yday != s_peb.greeted_yday) {
        s_peb.greeted_yday = s_peb.yday;
        set_override(FACE_EXPR_CONTENTO, 2.5f, "buenos dias");
        react(FACE_REACT_HOLA, 0);
        speak(VOICE_BUENOS_DIAS);
    }

    if (sleep_now != was_sleeping) {
        update_whisper_label();
        if (s_peb.handle_bar) {
            lv_obj_set_style_bg_opa(s_peb.handle_bar, sleep_now ? LV_OPA_30 : LV_OPA_COVER, 0);
        }
    }
    if (s_peb.on_power_change) {
        s_peb.on_power_change(mode);
    }
}

// Shows/hides a black mask object and moves/resizes it only when its box changed.
static void place_mask(lv_obj_t *obj, bool show, bool *vis,
                       int32_t x, int32_t y, int32_t w, int32_t h,
                       int32_t *cx, int32_t *cy, int32_t *cw, int32_t *ch)
{
    if (!show) {
        if (*vis) {
            *vis = false;
            lv_obj_set_hidden(obj, true);
        }
        return;
    }
    if (!*vis) {
        *vis = true;
        lv_obj_set_hidden(obj, false);
    }
    if (w != *cw || h != *ch) {
        *cw = w;
        *ch = h;
        lv_obj_set_size(obj, w, h);
    }
    if (x != *cx || y != *cy) {
        *cx = x;
        *cy = y;
        lv_obj_set_pos(obj, x, y);
    }
}

static void hide_code_panes(void)
{
    if (!s_peb.panes_active) return;
    s_peb.panes_active = false;
    for (int p = 0; p < PEBBLE_MAX_CODE_PANES; p++) {
        if (s_peb.panes[p].box_vis) {
            s_peb.panes[p].box_vis = false;
            lv_obj_set_hidden(s_peb.panes[p].box, true);
        }
    }
}

static void render_code_panes(float t)
{
    if (s_peb.glasses_t <= 0.02f || s_peb.w_sleep >= 0.4f) {
        hide_code_panes();
        return;
    }

    float alpha_f = smoothf(s_peb.glasses_t);
    lv_opa_t panes_opa = (lv_opa_t)clampf(alpha_f * 255.0f, 0.0f, 255.0f);
    panes_opa = (lv_opa_t)((panes_opa / 8) * 8);
    if (panes_opa < 16) {
        hide_code_panes();
        return;
    }

    s_peb.panes_active = true;
    int count = active_pane_count();
    int32_t pad_x = (count >= 4) ? 8 : 10;
    int32_t line_h = (count >= 4) ? 5 : 6;
    int32_t row_h = 14;
    int32_t base_y = 13;

    for (int p = 0; p < PEBBLE_MAX_CODE_PANES; p++) {
        code_pane_ui_t *pane = &s_peb.panes[p];
        if (p >= count) {
            if (pane->box_vis) {
                pane->box_vis = false;
                lv_obj_set_hidden(pane->box, true);
            }
            continue;
        }

        int32_t bx, bw, brad;
        calc_pane_rect(count, p, &bx, &bw, &brad);
        bool is_focused = (p == s_peb.focus_pane);

        if (!pane->box_vis) {
            pane->box_vis = true;
            lv_obj_set_hidden(pane->box, false);
        }
        if (bx != pane->bx || bw != pane->bw) {
            pane->bx = bx;
            pane->bw = bw;
            lv_obj_set_pos(pane->box, bx, PEBBLE_CODE_PANE_Y);
            lv_obj_set_size(pane->box, bw, PEBBLE_CODE_PANE_H);
            lv_obj_set_pos(pane->dot, bw - 14, 5);
        }
        if (brad != pane->brad) {
            pane->brad = brad;
            lv_obj_set_style_radius(pane->box, brad, 0);
        }
        if (is_focused != pane->focused) {
            pane->focused = is_focused;
            lv_obj_set_style_bg_color(pane->box, lv_color_hex(is_focused ? 0x131210 : 0x0D0C0A), 0);
            lv_obj_set_style_border_color(pane->box, lv_color_hex(is_focused ? 0x4A453B : 0x23211C), 0);
        }
        if (panes_opa != pane->box_opa) {
            pane->box_opa = panes_opa;
            lv_obj_set_style_bg_opa(pane->box, panes_opa, 0);
            lv_obj_set_style_border_opa(pane->box, panes_opa, 0);
        }

        bool show_dot = (count >= 2);
        if (show_dot != pane->dot_vis) {
            pane->dot_vis = show_dot;
            lv_obj_set_hidden(pane->dot, !show_dot);
        }
        if (show_dot) {
            float d_f = (is_focused ? 0.95f : 0.45f) * alpha_f;
            lv_opa_t dopa = (lv_opa_t)((clampf(d_f * 255.0f, 0.0f, 255.0f) / 8) * 8);
            if (dopa != pane->dot_opa) {
                pane->dot_opa = dopa;
                lv_obj_set_style_bg_opa(pane->dot, dopa, 0);
            }
        }

        float prog = s_peb.pane_prog[p];
        int line_idx = (int)floorf(prog);
        float frac = prog - (float)line_idx;
        float scroll_off = (frac > 0.88f) ? smoothf((frac - 0.88f) / 0.12f) * (float)row_h : 0.0f;
        int32_t inner_w = (bw - 4) - pad_x * 2 - 8;
        if (inner_w < 16) inner_w = 16;

        int32_t active_x = 0, active_y = 0, active_w = 0;

        for (int row = 0; row < PEBBLE_CODE_ROWS; row++) {
            code_line_cache_t *lc = &pane->lcache[row];
            bool is_active = (row == 2);
            bool is_future = (row == 3);
            if (is_future && scroll_off < 0.5f) {
                if (lc->vis) {
                    lc->vis = false;
                    lv_obj_set_hidden(pane->lines[row], true);
                }
                continue;
            }

            int pat_idx = (line_idx - 2 + row + PEBBLE_CODE_PAT_LEN * 100) % PEBBLE_CODE_PAT_LEN;
            const code_pattern_t *pat = &s_pane_pats[p][pat_idx];

            int32_t ind_px = (int32_t)lroundf(pat->ind * (float)inner_w * 0.65f);
            int32_t max_w = inner_w - ind_px;
            if (max_w < 12) max_w = 12;
            int32_t target_w = (int32_t)lroundf(pat->w * (float)max_w);
            if (target_w < 10) target_w = 10;
            int32_t draw_w = is_active
                ? (int32_t)lroundf(fmaxf(7.0f, (float)target_w * smoothf(fminf(1.0f, frac / 0.82f))))
                : target_w;
            int32_t lx = pad_x + ind_px;
            int32_t ly = base_y + row * row_h - (int32_t)lroundf(scroll_off);

            float row_a = (row == 0) ? (1.0f - scroll_off / (float)row_h) * 0.45f
                                     : (is_active ? 0.98f : 0.62f);
            float focus_mul = (count == 1 || is_focused) ? 1.0f : 0.72f;
            lv_opa_t lopa = (lv_opa_t)clampf(row_a * focus_mul * alpha_f * 255.0f, 0.0f, 255.0f);
            lopa = (lv_opa_t)((lopa / 8) * 8);

            if (is_active) {
                active_x = lx;
                active_y = ly;
                active_w = draw_w;
            }

            if (lopa < 16) {
                if (lc->vis) {
                    lc->vis = false;
                    lv_obj_set_hidden(pane->lines[row], true);
                }
                continue;
            }
            if (!lc->vis) {
                lc->vis = true;
                lv_obj_set_hidden(pane->lines[row], false);
            }
            if (lx != lc->x || ly != lc->y) {
                lc->x = lx;
                lc->y = ly;
                lv_obj_set_pos(pane->lines[row], lx, ly);
            }
            if (draw_w != lc->w || line_h != lc->h) {
                lc->w = draw_w;
                lc->h = line_h;
                lv_obj_set_size(pane->lines[row], draw_w, line_h);
            }
            if (pat->col != lc->col_hex) {
                lc->col_hex = pat->col;
                lv_obj_set_style_bg_color(pane->lines[row], lv_color_hex(pat->col), 0);
            }
            if (lopa != lc->opa) {
                lc->opa = lopa;
                lv_obj_set_style_bg_opa(pane->lines[row], lopa, 0);
            }
        }

        // Blinking cursor right after the active line
        bool cur_on = (sinf(t * (9.5f + (float)p * 1.4f)) > -0.25f) && active_w > 0;
        lv_opa_t cur_opa = (lv_opa_t)((clampf((is_focused ? 0.96f : 0.70f) * alpha_f * 255.0f, 0.0f, 255.0f) / 8) * 8);
        if (!cur_on || cur_opa < 16) {
            if (pane->cur_vis) {
                pane->cur_vis = false;
                lv_obj_set_hidden(pane->cursor, true);
            }
        } else {
            int32_t cx = active_x + active_w + 4;
            int32_t cy = active_y - 2;
            int32_t ch = line_h + 4;
            if (!pane->cur_vis) {
                pane->cur_vis = true;
                lv_obj_set_hidden(pane->cursor, false);
            }
            if (cx != pane->cur_x || cy != pane->cur_y) {
                pane->cur_x = cx;
                pane->cur_y = cy;
                lv_obj_set_pos(pane->cursor, cx, cy);
            }
            if (ch != pane->cur_h) {
                pane->cur_h = ch;
                lv_obj_set_size(pane->cursor, 4, ch);
            }
            if (cur_opa != pane->cur_opa) {
                pane->cur_opa = cur_opa;
                lv_obj_set_style_bg_opa(pane->cursor, cur_opa, 0);
            }
        }
    }
}

static void render_reading_glasses(void)
{
    if (s_peb.glasses_t <= 0.01f || s_peb.w_sleep >= 0.4f) {
        if (s_peb.glasses_vis) {
            s_peb.glasses_vis = false;
            lv_obj_set_hidden(s_peb.glasses_lens[0], true);
            lv_obj_set_hidden(s_peb.glasses_lens[1], true);
            lv_obj_set_hidden(s_peb.glasses_bridge, true);
        }
        return;
    }

    float opa_f = smoothf(s_peb.glasses_t / 0.45f);
    lv_opa_t g_opa = (lv_opa_t)clampf(opa_f * 255.0f, 0.0f, 255.0f);
    g_opa = (lv_opa_t)((g_opa / 8) * 8);
    if (g_opa < 16) {
        if (s_peb.glasses_vis) {
            s_peb.glasses_vis = false;
            lv_obj_set_hidden(s_peb.glasses_lens[0], true);
            lv_obj_set_hidden(s_peb.glasses_lens[1], true);
            lv_obj_set_hidden(s_peb.glasses_bridge, true);
        }
        return;
    }

    float drop_y = (1.0f - ease_out_backf(s_peb.glasses_t)) * -78.0f;
    int32_t off_x = (int32_t)lroundf(s_peb.gx * 9.0f);
    int32_t off_y = (int32_t)lroundf(s_peb.gy * 5.0f + drop_y);
    uint32_t frame_hex = (s_peb.effort > 0.72f) ? 0xC88D66 : 0x968E80;
    uint32_t bridge_hex = (s_peb.effort > 0.72f) ? 0xAE7652 : 0x7D766A;

    bool just_shown = !s_peb.glasses_vis;
    if (just_shown) {
        s_peb.glasses_vis = true;
        lv_obj_set_hidden(s_peb.glasses_lens[0], false);
        lv_obj_set_hidden(s_peb.glasses_lens[1], false);
        lv_obj_set_hidden(s_peb.glasses_bridge, false);
    }

    if (just_shown || off_x != s_peb.glasses_ox || off_y != s_peb.glasses_oy) {
        s_peb.glasses_ox = off_x;
        s_peb.glasses_oy = off_y;
        int32_t cy = PEBBLE_CENTER_Y - 4 + off_y;
        int32_t ly = cy - PEBBLE_GLASSES_H / 2;
        int32_t lx0 = PEBBLE_CENTER_X - (int32_t)FACE_EYE_GAP + off_x - PEBBLE_GLASSES_W / 2;
        int32_t lx1 = PEBBLE_CENTER_X + (int32_t)FACE_EYE_GAP + off_x - PEBBLE_GLASSES_W / 2;
        lv_obj_set_pos(s_peb.glasses_lens[0], lx0, ly);
        lv_obj_set_pos(s_peb.glasses_lens[1], lx1, ly);
        lv_obj_set_pos(s_peb.glasses_bridge, PEBBLE_CENTER_X + off_x - PEBBLE_GLASSES_BRIDGE / 2, cy - 21);
    }

    if (just_shown || frame_hex != s_peb.glasses_hex) {
        s_peb.glasses_hex = frame_hex;
        lv_color_t fc = lv_color_hex(frame_hex);
        lv_obj_set_style_border_color(s_peb.glasses_lens[0], fc, 0);
        lv_obj_set_style_border_color(s_peb.glasses_lens[1], fc, 0);
        lv_obj_set_style_arc_color(s_peb.glasses_bridge, lv_color_hex(bridge_hex), LV_PART_MAIN);
    }

    if (just_shown || g_opa != s_peb.glasses_opa) {
        s_peb.glasses_opa = g_opa;
        lv_opa_t tint_opa = (lv_opa_t)((g_opa * 30u) / 255u);
        for (int i = 0; i < 2; i++) {
            lv_obj_set_style_border_opa(s_peb.glasses_lens[i], g_opa, 0);
            lv_obj_set_style_bg_opa(s_peb.glasses_lens[i], tint_opa, 0);
        }
        lv_obj_set_style_arc_opa(s_peb.glasses_bridge, g_opa, LV_PART_MAIN);
    }
}

// Moves/shows each confetti piece only when its box, opacity or visibility changed.
static void render_confetti(void)
{
    if (!s_peb.cf) return;
    for (int i = 0; i < CONFETTI_MAX; i++) {
        lv_obj_t *obj = s_peb.cf->obj[i];
        if (!obj) continue;
        confetti_geom_t g;
        confetti_geom(&s_peb.cf->sim, i, &g);
        confetti_geom_t *c = &s_peb.cf->cache[i];
        if (!g.vis) {
            if (c->vis) {
                c->vis = false;
                lv_obj_set_hidden(obj, true);
            }
            continue;
        }
        if (g.col != c->col || !c->vis) {
            lv_obj_set_style_bg_color(obj, lv_color_hex(confetti_colors[g.col]), 0);
            c->col = g.col;
        }
        if (g.w != c->w || g.h != c->h || !c->vis) {
            lv_obj_set_size(obj, g.w, g.h);
            c->w = g.w;
            c->h = g.h;
        }
        if (g.x != c->x || g.y != c->y || !c->vis) {
            lv_obj_set_pos(obj, g.x, g.y);
            c->x = g.x;
            c->y = g.y;
        }
        if (g.opa != c->opa || !c->vis) {
            lv_obj_set_style_opa(obj, g.opa, 0);
            c->opa = g.opa;
        }
        if (!c->vis) {
            c->vis = true;
            lv_obj_set_hidden(obj, false);
        }
    }
}

static void render_pebble(void)
{
    float t = s_peb.now_s;
    bool calm_sleep = (s_peb.sleeping && s_peb.w_sleep > 0.95f) || s_peb.sleep_frozen;
    float breath = calm_sleep ? 0.0f : sinf(t * (1.65f + s_peb.w_work * 0.25f));

    // 1. Top status dot color & breathing pulse
    uint32_t dot_hex = 0xF4F0E6;
    bool dot_pulse = false;
    if (s_peb.mood == PEBBLE_MOOD_QUESTION || s_peb.mood == PEBBLE_MOOD_OFFLINE || s_peb.mood == PEBBLE_MOOD_NEEDS_QR) {
        dot_hex = 0xE09668;
        dot_pulse = true;
    } else if (s_peb.mood == PEBBLE_MOOD_ERROR) {
        dot_hex = 0xE88574;
        dot_pulse = true;
    } else if (s_peb.mood == PEBBLE_MOOD_MESSAGE) {
        dot_hex = 0xF28B9C;
        dot_pulse = true;
    } else if (s_peb.mood == PEBBLE_MOOD_NOTIFY) {
        dot_hex = (s_peb.notify_level == BUDDY_NOTIFY_OK) ? 0x98C7B3
                : (s_peb.notify_level == BUDDY_NOTIFY_ERROR) ? 0xE88574 : 0xF3D1B0;
        dot_pulse = true;
    } else if (s_peb.mood == PEBBLE_MOOD_WORKING) {
        dot_hex = (s_peb.effort > 0.72f) ? 0xE09668 : 0x98C7B3;
        dot_pulse = true;
    } else if (s_peb.mood == PEBBLE_MOOD_CONNECTING) {
        dot_hex = 0xF3D1B0;
        dot_pulse = true;
#if CONFIG_BUDDY_PLUGIN_TAILSCALE
    } else if (s_peb.ts_connected || s_peb.mood == PEBBLE_MOOD_DONE) {
#else
    } else if (s_peb.wifi_connected || s_peb.mood == PEBBLE_MOOD_DONE) {
#endif
        dot_hex = avatar_style_get_spec(s_peb.avatar_style)->dot_hex;
    }

    float pfreq = (s_peb.mood == PEBBLE_MOOD_QUESTION) ? 5.2f : (3.2f + s_peb.effort * 2.0f);
    float opa_f = s_peb.sleeping ? 0.35f : (dot_pulse ? (0.48f + 0.50f * sinf(t * pfreq)) : 0.85f);
    lv_opa_t dot_opa = (lv_opa_t)clampf(opa_f * 255.0f, 30.0f, 255.0f);
    dot_opa = (lv_opa_t)((dot_opa / 8) * 8);
    if (dot_hex != s_peb.last_dot_hex) {
        s_peb.last_dot_hex = dot_hex;
        lv_obj_set_style_bg_color(s_peb.status_dot, lv_color_hex(dot_hex), 0);
    }
    if (dot_opa != s_peb.last_dot_opa) {
        s_peb.last_dot_opa = dot_opa;
        lv_obj_set_style_bg_opa(s_peb.status_dot, dot_opa, 0);
    }

    // 2. Avatar accessories behind/around eyes + multi-thread code panes
    render_avatar_accessories(t, breath);
    render_code_panes(t);

    // 3. Eyes + black brow / lower-lid / cheek masks from the face model
    face_frame_t fr = {
        .t = t,
        .gx = s_peb.gx,
        .gy = s_peb.gy,
        .breath = breath,
        .pop = sinf(s_peb.tap_pop * 3.14159265f),
        .blink = calm_sleep ? 0.0f : s_peb.blink,
        .sleeping = (s_peb.w_sleep > 0.5f),
    };

    const avatar_style_spec_t *sp = avatar_style_get_spec(s_peb.avatar_style);
    for (int i = 0; i < 2; i++) {
        face_eye_geom_t g;
        face_eye_geometry_styled(&s_peb.draw_pose, &fr, i, s_peb.avatar_style, &g);
        eye_cache_t *c = &s_peb.cache[i];

        apply_eye_palette(i, s_peb.palette);

        if (g.w != c->w || g.h != c->h) {
            c->w = g.w;
            c->h = g.h;
            lv_obj_set_size(s_peb.eyes[i], g.w, g.h);
            if (sp->eye_tilt_deg != 0) {
                lv_obj_set_style_transform_pivot_x(s_peb.eyes[i], g.w / 2, 0);
                lv_obj_set_style_transform_pivot_y(s_peb.eyes[i], g.h / 2, 0);
            }
        }
        if (g.x != c->x || g.y != c->y) {
            c->x = g.x;
            c->y = g.y;
            lv_obj_set_pos(s_peb.eyes[i], g.x, g.y);
        }
        if (g.r != c->r) {
            c->r = g.r;
            lv_obj_set_style_radius(s_peb.eyes[i], g.r, 0);
        }

        // Update inner eye details (glints, owl pupil, or cyber scanlines)
        bool show_inner = (g.h >= 34 && !fr.sleeping);
        if (sp->eye_detail == AVATAR_EYE_DETAIL_SPARKLE) {
            lv_obj_set_hidden(s_peb.eye_glint_big[i], !show_inner);
            lv_obj_set_hidden(s_peb.eye_glint_sm[i], !show_inner);
            if (show_inner) {
                lv_obj_set_pos(s_peb.eye_glint_big[i], (g.w * 22) / 100, (g.h * 18) / 100);
                lv_obj_set_pos(s_peb.eye_glint_sm[i], (g.w * 58) / 100, (g.h * 58) / 100);
            }
        } else if (sp->eye_detail == AVATAR_EYE_DETAIL_PIXEL) {
            lv_obj_set_hidden(s_peb.eye_glint_big[i], !show_inner);
            lv_obj_set_hidden(s_peb.eye_glint_sm[i], !show_inner);
            if (show_inner) {
                lv_obj_set_pos(s_peb.eye_glint_big[i], 14, 14);
                lv_obj_set_pos(s_peb.eye_glint_sm[i], 34, 34);
            }
        } else if (sp->eye_detail == AVATAR_EYE_DETAIL_PUPIL) {
            lv_obj_set_hidden(s_peb.eye_glint_big[i], !show_inner);
            lv_obj_set_hidden(s_peb.eye_glint_sm[i], !show_inner);
            if (show_inner) {
                int32_t px = (g.w - 42) / 2 + (int32_t)lroundf(s_peb.gx * 15.0f);
                int32_t py = (g.h - 42) / 2 + (int32_t)lroundf(s_peb.gy * 11.0f);
                lv_obj_set_pos(s_peb.eye_glint_big[i], px, py);
                lv_obj_set_pos(s_peb.eye_glint_sm[i], px + 7, py + 7);
            }
        } else if (sp->eye_detail == AVATAR_EYE_DETAIL_SCANLINES) {
            lv_obj_set_hidden(s_peb.eye_scan[i][0], !show_inner);
            lv_obj_set_hidden(s_peb.eye_scan[i][1], !show_inner);
            if (show_inner) {
                lv_obj_set_pos(s_peb.eye_scan[i][0], 0, g.h / 3);
                lv_obj_set_pos(s_peb.eye_scan[i][1], 0, (g.h * 2) / 3);
            }
        }

        // Slanted brow mask (focus, anger, sadness, suspicion)
        if (g.brow) {
            if (g.bw != c->bw || g.bh != c->bh) {
                lv_obj_set_style_transform_pivot_x(s_peb.brows[i], g.bw / 2, 0);
                lv_obj_set_style_transform_pivot_y(s_peb.brows[i], g.bh / 2, 0);
            }
            if (g.brot != c->brot) {
                c->brot = g.brot;
                lv_obj_set_style_transform_rotation(s_peb.brows[i], g.brot, 0);
            }
        }
        place_mask(s_peb.brows[i], g.brow, &c->brow_vis, g.bx, g.by, g.bw, g.bh,
                   &c->bx, &c->by, &c->bw, &c->bh);

        // Flat lower lid (annoyed, suspicious squint)
        place_mask(s_peb.lids[i], g.lid, &c->lid_vis, g.lx, g.ly, g.lw, g.lh,
                   &c->lx, &c->ly, &c->lw, &c->lh);

        // Cheek ellipse for smile arches
        place_mask(s_peb.masks[i], g.mask, &c->mask_vis, g.mx, g.my, g.mw, g.mh,
                   &c->mx, &c->my, &c->mw, &c->mh);
    }

    // 4. Reading glasses sitting over the lower half of the eyes while working
    render_reading_glasses();

    // 5. Floating '?' badge when a T3 thread has a pending question
    if (s_peb.w_question > 0.08f) {
        int32_t qy = 90 + (int32_t)lroundf(sinf(t * 3.2f) * 6.0f);
        lv_opa_t qopa = (lv_opa_t)clampf(s_peb.w_question * 255.0f, 0.0f, 255.0f);
        lv_obj_set_hidden(s_peb.q_badge, false);
        lv_obj_set_pos(s_peb.q_badge, 336, qy);
        lv_obj_set_style_opa(s_peb.q_badge, qopa, 0);
    } else {
        lv_obj_set_hidden(s_peb.q_badge, true);
    }

    // 6. Celebration sage check + sparkles when a thread completes
    if (s_peb.w_done > 0.08f) {
        int32_t cy_chk = 104 - (int32_t)lroundf(sinf(t * 3.5f) * 4.0f);
        lv_opa_t dopa = (lv_opa_t)clampf(s_peb.w_done * 255.0f, 0.0f, 255.0f);
        lv_obj_set_hidden(s_peb.done_check, false);
        lv_obj_align(s_peb.done_check, LV_ALIGN_TOP_MID, 0, cy_chk);
        lv_obj_set_style_text_opa(s_peb.done_check, dopa, 0);

        for (int k = 0; k < 2; k++) {
            float sp = (0.45f + 0.45f * sinf(t * 5.0f + (float)k * 2.2f)) * s_peb.w_done;
            lv_obj_set_hidden(s_peb.done_dots[k], false);
            lv_obj_set_pos(s_peb.done_dots[k], (k == 0) ? 156 : 316,
                           128 - (int32_t)lroundf(cosf(t * 4.1f + (float)k) * 3.0f));
            lv_obj_set_style_bg_opa(s_peb.done_dots[k], (lv_opa_t)clampf(sp * 255.0f, 0.0f, 255.0f), 0);
        }
    } else {
        lv_obj_set_hidden(s_peb.done_check, true);
        lv_obj_set_hidden(s_peb.done_dots[0], true);
        lv_obj_set_hidden(s_peb.done_dots[1], true);
    }

    // 7. Confetti burst on top of the face (behind it, the black cheek masks would cut holes)
    render_confetti();
}

static void set_mood(pebble_mood_t m)
{
    pebble_mood_t prev = s_peb.mood;
    if (m == prev) return;
    s_peb.mood = m;
    float now = s_peb.now_s;

    if (m == PEBBLE_MOOD_QUESTION) {
        s_peb.question_since_s = now;
    } else if (m == PEBBLE_MOOD_WORKING && prev != PEBBLE_MOOD_DONE) {
        s_peb.think_until_s = now + PEBBLE_THINK_S;
    }

    // The outage clock starts on the first OFFLINE and survives reconnect attempts
    // (OFFLINE <-> CONNECTING), so the sad face can show up after a long outage.
    if (m == PEBBLE_MOOD_OFFLINE && !s_peb.was_offline) {
        s_peb.was_offline = true;
        s_peb.outage_counted = false;
        s_peb.offline_since_s = now;
    } else if (s_peb.was_offline && m != PEBBLE_MOOD_OFFLINE && m != PEBBLE_MOOD_CONNECTING) {
        // Wi-Fi came back after a real outage: a moment of relief
        s_peb.was_offline = false;
        if (m == PEBBLE_MOOD_IDLE && (now - s_peb.offline_since_s) >= 10.0f && !s_peb.sleeping) {
            set_override(FACE_EXPR_CONTENTO, 3.0f, "volvi a internet");
            react(FACE_REACT_HOLA, 0);
            feel(MOOD_EVT_WIFI_BACK);
        }
    }
}

// Idle life: a random small behaviour every 9-19 s while nobody touches it.
static void maybe_micro_behaviour(face_expr_t ex)
{
    if (ex != FACE_EXPR_IDLE || s_peb.pointer_down || s_peb.now_s < s_peb.next_micro_s) return;
    if (face_react_any(&s_peb.life, s_peb.now_s)) {
        schedule_micro(2.0f, 2.0f);
        return;
    }

    // Glum days sigh more, happy days blink playfully and sometimes bounce
    float r = face_life_rand(&s_peb.life);
    float sigh_p = (s_peb.feel.humor < 0.4f) ? 0.45f : 0.25f;
    if (s_peb.feel.humor > 0.7f && r < 0.15f) {
        react(FACE_REACT_HOLA, 0);
    } else if (r < sigh_p) {
        react(FACE_REACT_SUSPIRO, 0);
    } else if (r < sigh_p + 0.25f) {
        set_override(FACE_EXPR_PENSANDO, 2.2f, NULL);
    } else if (r < sigh_p + 0.45f) {
        set_override(FACE_EXPR_SOSPECHA, 2.6f, NULL);
    } else {
        react(FACE_REACT_DOBLE, 0);
    }
    schedule_micro(9.0f, 10.0f);
}

static void pebble_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_peb.visible) return;

    int64_t now_us = esp_timer_get_time();
    float dt = (s_peb.last_tick_us > 0)
        ? (float)(now_us - s_peb.last_tick_us) / 1000000.0f
        : 0.033f;
    s_peb.last_tick_us = now_us;

    float phys_dt = clampf(dt, 0.005f, 0.05f);
    s_peb.now_s += clampf(dt, 0.005f, 0.30f);
    float now = s_peb.now_s;

    // Expire temporary done celebration back into active/idle mood
    if (s_peb.mood == PEBBLE_MOOD_DONE && now >= s_peb.done_until_s) {
        if (s_peb.osv_waiting > 0) {
            set_mood(PEBBLE_MOOD_QUESTION);
        } else if (s_peb.osv_running > 0) {
            set_mood(PEBBLE_MOOD_WORKING);
        } else {
            set_mood(PEBBLE_MOOD_IDLE);
        }
        update_whisper_label();
    }
    if (s_peb.mood == PEBBLE_MOOD_MESSAGE && now >= s_peb.msg_until_s) {
        if (s_peb.osv_waiting > 0) {
            set_mood(PEBBLE_MOOD_QUESTION);
        } else if (now < s_peb.notify_until_s) {
            set_mood(PEBBLE_MOOD_NOTIFY);
        } else if (now < s_peb.error_until_s) {
            set_mood(PEBBLE_MOOD_ERROR);
        } else if (now < s_peb.done_until_s) {
            set_mood(PEBBLE_MOOD_DONE);
        } else if (s_peb.osv_running > 0) {
            set_mood(PEBBLE_MOOD_WORKING);
        } else {
            set_mood(PEBBLE_MOOD_IDLE);
        }
        update_whisper_label();
    }
    if (s_peb.mood == PEBBLE_MOOD_NOTIFY && now >= s_peb.notify_until_s) {
        if (s_peb.osv_waiting > 0) {
            set_mood(PEBBLE_MOOD_QUESTION);
        } else if (now < s_peb.error_until_s) {
            set_mood(PEBBLE_MOOD_ERROR);
        } else if (now < s_peb.done_until_s) {
            set_mood(PEBBLE_MOOD_DONE);
        } else if (s_peb.osv_running > 0) {
            set_mood(PEBBLE_MOOD_WORKING);
        } else {
            set_mood(PEBBLE_MOOD_IDLE);
        }
        update_whisper_label();
    }
    if (s_peb.mood == PEBBLE_MOOD_ERROR && now >= s_peb.error_until_s) {
        if (s_peb.osv_waiting > 0) {
            set_mood(PEBBLE_MOOD_QUESTION);
        } else if (s_peb.osv_running > 0) {
            set_mood(PEBBLE_MOOD_WORKING);
        } else {
            set_mood(PEBBLE_MOOD_IDLE);
        }
        update_whisper_label();
    }

    if (s_peb.mood == PEBBLE_MOOD_OFFLINE && s_peb.was_offline && !s_peb.outage_counted &&
        (now - s_peb.offline_since_s) >= PEBBLE_SAD_OFFLINE_S) {
        s_peb.outage_counted = true;
        feel(MOOD_EVT_LONG_OUTAGE);
    }

    // Long press without moving: a pat on the head
    if (s_peb.pointer_down && !s_peb.press_moved && !s_peb.press_long && !s_peb.press_startled &&
        s_peb.press_y < PEBBLE_BOTTOM_ZONE_Y && (now - s_peb.press_s) >= PEBBLE_LONG_PRESS_S) {
        s_peb.press_long = true;
        react(FACE_REACT_CARICIA, 0);
        set_override(FACE_EXPR_CONTENTO, face_react_duration(FACE_REACT_CARICIA) + 3.0f, "que rico");
        feel(MOOD_EVT_PAT);
        speak(VOICE_CARICIA);
        if (s_peb.coach) s_peb.coach(PEBBLE_COACH_PAT);
    }

    bool reacting = face_react_any(&s_peb.life, now);

    // Working stays in WORK_DIM until telemetry turns the panel off directly.
    bool keep_awake = (s_peb.pointer_down ||
                       s_peb.coach ||
                       reacting ||
                       s_peb.mood == PEBBLE_MOOD_QUESTION ||
                       s_peb.mood == PEBBLE_MOOD_WORKING ||
                       s_peb.mood == PEBBLE_MOOD_DONE ||
                       s_peb.mood == PEBBLE_MOOD_ERROR ||
                       s_peb.mood == PEBBLE_MOOD_NOTIFY);

    // Being tilted around in the hand keeps it awake
    if (!s_peb.sleeping && fabsf(s_peb.tilt_x) + fabsf(s_peb.tilt_y) >= PEBBLE_TILT_ACTIVE) {
        s_peb.last_activity_s = now;
    }

    // Face down on the table: nobody can see it, sleep right away (even mid-run)
    float idle_s = now - s_peb.last_activity_s;
    bool should_sleep = (s_peb.face_down && !s_peb.pointer_down) ||
                        (!keep_awake && idle_s >= idle_sleep_s());
    bool should_work_dim = (!should_sleep &&
                            s_peb.on_battery &&
                            !s_peb.pointer_down &&
                            !reacting &&
                            ((s_peb.mood == PEBBLE_MOOD_WORKING && idle_s >= PEBBLE_WORK_DIM_S) ||
                             (s_peb.mood == PEBBLE_MOOD_QUESTION && idle_s >= PEBBLE_QUESTION_DIM_S)));

    buddy_pebble_power_mode_t target_mode = should_sleep ? PEBBLE_POWER_SLEEP
                                                         : (should_work_dim ? PEBBLE_POWER_WORK_DIM
                                                                            : PEBBLE_POWER_AWAKE);
    set_power_mode(target_mode);

    // One yawn shortly before dozing off
    if (!s_peb.sleeping && !s_peb.yawned && s_peb.mood == PEBBLE_MOOD_IDLE &&
        !s_peb.pointer_down && idle_s >= idle_yawn_s()) {
        s_peb.yawned = true;
        react(FACE_REACT_BOSTEZO, 0);
    }

    // Resolve expression, then blend the pose towards it
    face_expr_t ex = resolve_expr();
    maybe_micro_behaviour(ex);
    ex = resolve_expr();
    s_peb.expr = ex;

    // Advance reading glasses slide-down and multi-thread code pane timers
    bool show_work_kit = (ex == FACE_EXPR_WORKING && !s_peb.sleeping);
    if (show_work_kit) {
        s_peb.glasses_t = fminf(1.0f, s_peb.glasses_t + phys_dt / 0.72f);
    } else {
        s_peb.glasses_t = fmaxf(0.0f, s_peb.glasses_t - phys_dt / 0.35f);
    }

    int pane_count = active_pane_count();
    if (s_peb.glasses_t > 0.02f) {
        float base_speed = 0.75f + s_peb.effort * 1.15f;
        for (int p = 0; p < pane_count; p++) {
            s_peb.pane_prog[p] += phys_dt * base_speed * s_pane_speed[p];
            if (s_peb.pane_prog[p] > 6000.0f) {
                s_peb.pane_prog[p] = fmodf(s_peb.pane_prog[p], 60.0f);
            }
        }
    }

    bool work_peeking = false;
    int focus_pane = 0;
    if (ex == FACE_EXPR_WORKING) {
        float peek_period = (pane_count == 1) ? 8.4f : 10.5f;
        float cycle = fmodf(now, peek_period);
        work_peeking = (s_peb.glasses_t >= 0.99f && cycle > peek_period - 1.7f);
        float dwell = (pane_count == 1) ? 4.0f : (pane_count == 2) ? 2.8f
                    : (pane_count == 3) ? 2.2f : 1.7f;
        focus_pane = ((int)floorf(now / dwell)) % pane_count;
    }
    s_peb.work_peeking = work_peeking;
    s_peb.focus_pane = (ex == FACE_EXPR_WORKING && !work_peeking) ? (int8_t)focus_pane : -1;

    face_pose_t target;
    face_target(ex, now, s_peb.effort, &target, &s_peb.palette);
    if (work_peeking) {
        // Peek curiously over the top rim of the reading glasses
        target.sx[0] = 0.88f;
        target.sx[1] = 0.98f;
        target.sy[0] = 0.86f;
        target.sy[1] = 1.00f;
        target.dy[0] = 3.0f;
        target.dy[1] = -4.0f;
        target.base_y = -30.0f;
    }
    face_apply_mood(ex, s_peb.feel.humor, s_peb.feel.energy, &target);
    s_peb.life.blink_scale = 1.0f + 0.8f * clampf(0.6f - s_peb.feel.energy, 0.0f, 0.6f) / 0.6f;
    float rate = clampf(phys_dt * 7.5f, 0.0f, 1.0f);
    s_peb.pose_delta = face_blend(&s_peb.pose, &target, rate);
    s_peb.draw_pose = s_peb.pose;
    face_react_apply_all(&s_peb.life, now, &s_peb.draw_pose);

    face_life_tick(&s_peb.life, now, ex);
    s_peb.blink = face_life_blink(&s_peb.life, now);

    // Weights for the non-eye extras (working kit, '?' badge, done check, sleep calm)
    float t_work = (ex == FACE_EXPR_WORKING) ? 1.0f : 0.0f;
    float t_q = (ex == FACE_EXPR_QUESTION || ex == FACE_EXPR_IMPACIENTE) ? 1.0f : 0.0f;
    float t_done = (ex == FACE_EXPR_DONE || ex == FACE_EXPR_ORGULLOSO) ? 1.0f : 0.0f;
    float t_sleep = s_peb.sleeping ? 1.0f : 0.0f;
    s_peb.w_work = lerpf(s_peb.w_work, t_work, rate);
    s_peb.w_question = lerpf(s_peb.w_question, t_q, rate);
    s_peb.w_done = lerpf(s_peb.w_done, t_done, rate);
    s_peb.w_sleep = lerpf(s_peb.w_sleep, t_sleep, rate);
    s_peb.effort = lerpf(s_peb.effort, calc_target_effort(), clampf(phys_dt * 4.5f, 0.0f, 1.0f));
    s_peb.tap_pop = fmaxf(0.0f, s_peb.tap_pop - phys_dt * 3.2f);

    if (s_peb.sleeping) {
        set_timer_period(s_peb.w_sleep > 0.96f ? PEBBLE_SLEEP_MS : PEBBLE_ACTIVE_MS);
    } else if (s_peb.power_mode == PEBBLE_POWER_WORK_DIM) {
        set_timer_period(PEBBLE_WORK_DIM_MS);
    } else if (s_peb.cf && confetti_active(&s_peb.cf->sim)) {
        set_timer_period(PEBBLE_BURST_MS);
    } else {
        set_timer_period(PEBBLE_ACTIVE_MS);
    }

    // Gaze: follow the finger, look up while greeting, track active code panes
    // (or peek over the reading glasses), else the expression's own gaze / idle saccades.
    float target_x = 0.0f;
    float target_y = 0.0f;
    if (s_peb.pointer_down || now < s_peb.touch_until_s) {
        target_x = s_peb.tx;
        target_y = s_peb.ty;
    } else if (!s_peb.sleeping && face_react_active(&s_peb.life, FACE_REACT_HOLA, now)) {
        target_y = -0.14f;
    } else {
        if (ex == FACE_EXPR_WORKING) {
            if (work_peeking) {
                target_x = 0.34f;
                target_y = -0.46f;
            } else {
                int32_t px, pw, prad;
                calc_pane_rect(pane_count, focus_pane, &px, &pw, &prad);
                float center_norm = ((float)(px + pw / 2) - 240.0f) / 185.0f;
                float span_norm = ((float)pw * 0.5f) / 240.0f;
                float prog = s_peb.pane_prog[focus_pane];
                int line_i = (int)floorf(prog);
                float frac = prog - (float)line_i;
                float steps = (pane_count >= 3) ? 3.0f : 4.0f;
                float sp = frac * steps;
                float step_idx = floorf(sp);
                float ease = smoothf(sp - step_idx);
                float u = clampf((step_idx + ease * 0.35f) / steps, 0.0f, 1.0f);
                float scan = lerpf(-span_norm, span_norm, u);
                target_x = clampf(center_norm + ((frac > 0.90f) ? -span_norm : scan), -0.68f, 0.68f);
                target_y = 0.34f + (float)((line_i % 3) - 1) * 0.03f;
            }
        } else if (!face_gaze_target(ex, now, s_peb.effort, &target_x, &target_y)) {
            face_life_idle_gaze(&s_peb.life, now, &target_x, &target_y);
        }
        // Tilted: the eyes slide downhill, blending over the expression's own gaze
        float tilt = fabsf(s_peb.tilt_x) + fabsf(s_peb.tilt_y);
        if (!s_peb.sleeping && tilt > 0.02f) {
            float w = smoothf(clampf(tilt / 0.35f, 0.0f, 1.0f));
            target_x = lerpf(target_x, s_peb.tilt_x, w);
            target_y = lerpf(target_y, s_peb.tilt_y * 0.8f, w);
        }
    }

    float stiff = PEBBLE_STIFFNESS + s_peb.w_work * 30.0f;
    float ax = (target_x - s_peb.gx) * stiff - s_peb.vx * PEBBLE_DAMPING;
    float ay = (target_y - s_peb.gy) * stiff - s_peb.vy * PEBBLE_DAMPING;
    s_peb.vx += ax * phys_dt;
    s_peb.vy += ay * phys_dt;
    s_peb.gx += s_peb.vx * phys_dt;
    s_peb.gy += s_peb.vy * phys_dt;

    // Freeze animation timer once fully settled into sleep to avoid periodic QSPI flushes
    bool sleep_settled = (s_peb.sleeping &&
                          s_peb.w_sleep > 0.985f &&
                          s_peb.w_work < 0.01f &&
                          s_peb.glasses_t < 0.01f &&
                          s_peb.w_question < 0.01f &&
                          s_peb.w_done < 0.01f &&
                          !(s_peb.cf && confetti_active(&s_peb.cf->sim)) &&
                          s_peb.tap_pop < 0.01f &&
                          !reacting &&
                          s_peb.pose_delta < 0.01f &&
                          fabsf(s_peb.gx) < 0.015f &&
                          fabsf(s_peb.gy - 0.22f) < 0.015f);
    if (sleep_settled) {
        s_peb.w_sleep = 1.0f;
        s_peb.pose = target;
        s_peb.draw_pose = target;
        s_peb.gx = 0.0f;
        s_peb.gy = 0.22f;
        s_peb.vx = 0.0f;
        s_peb.vy = 0.0f;
        s_peb.sleep_frozen = true;
    }

    // Confetti: start once awake (the done event wakes the panel), stop if it goes dark
    if (s_peb.confetti_pending_at >= 0.0f && s_peb.cf) {
        if (s_peb.mood != PEBBLE_MOOD_DONE) {
            s_peb.confetti_pending_at = -1.0f;  // celebration ended before it could show
        } else if (now >= s_peb.confetti_pending_at && !s_peb.sleeping && !s_peb.face_down) {
            s_peb.confetti_pending_at = -1.0f;
            s_peb.confetti_last_s = now;
            confetti_start(&s_peb.cf->sim, PEBBLE_CONFETTI_OX, PEBBLE_CONFETTI_OY,
                           s_peb.confetti_n, s_peb.confetti_n2);
            buddy_ui_anim_boost(s_peb.confetti_n2 > 0 ? 4600 : 3400);
        }
    }
    if (s_peb.cf) {
        if (s_peb.sleeping || s_peb.face_down) {
            confetti_stop(&s_peb.cf->sim);
        } else if (confetti_active(&s_peb.cf->sim)) {
            confetti_step(&s_peb.cf->sim, phys_dt);
        }
    }

    // Refresh the whisper when the expression or the speaking reaction changes
    if (ex != s_peb.whisper_expr ||
        face_react_whisper(&s_peb.life, now) != s_peb.whisper_react) {
        update_whisper_label();
    }

    render_pebble();

    if (s_peb.sleep_frozen && s_peb.timer) {
        lv_timer_pause(s_peb.timer);
    }
}

static int hit_eye(int32_t x, int32_t y)
{
    for (int i = 0; i < 2; i++) {
        const eye_cache_t *c = &s_peb.cache[i];
        if (x >= c->x - PEBBLE_EYE_HIT_PAD && x <= c->x + c->w + PEBBLE_EYE_HIT_PAD &&
            y >= c->y - PEBBLE_EYE_HIT_PAD && y <= c->y + c->h + PEBBLE_EYE_HIT_PAD) {
            return i;
        }
    }
    return -1;
}

static void track_rub(int32_t x)
{
    int32_t d = x - s_peb.rub_last_x;
    if (d > -PEBBLE_RUB_STEP_PX && d < PEBBLE_RUB_STEP_PX) return;

    int8_t dir = (d > 0) ? 1 : -1;
    if (s_peb.rub_dir != 0 && dir != s_peb.rub_dir) {
        s_peb.rub_flips[s_peb.rub_flip_idx] = s_peb.now_s;
        s_peb.rub_flip_idx = (uint8_t)((s_peb.rub_flip_idx + 1) % PEBBLE_RUB_FLIPS);
        if (s_peb.press_flips < 255) s_peb.press_flips++;
    }
    s_peb.rub_dir = dir;
    s_peb.rub_last_x = x;

    int recent = 0;
    for (int i = 0; i < PEBBLE_RUB_FLIPS; i++) {
        if (s_peb.rub_flips[i] > 0.0f && (s_peb.now_s - s_peb.rub_flips[i]) < 1.0f) recent++;
    }
    if (recent >= PEBBLE_RUB_FLIPS && !face_react_active(&s_peb.life, FACE_REACT_RISA, s_peb.now_s)) {
        s_peb.press_rubbed = true;
        react(FACE_REACT_RISA, 0);
        feel(MOOD_EVT_GIGGLE);
        speak(VOICE_RISA);
        if (s_peb.coach) s_peb.coach(PEBBLE_COACH_RUB);
        memset(s_peb.rub_flips, 0, sizeof(s_peb.rub_flips));
    }
}

// Tap on the face (above the bottom action zone): greet, wink, poke an eye or get annoyed.
static void handle_face_tap(int32_t x, int32_t y)
{
    float now = s_peb.now_s;

    // Keep the taps of the last PEBBLE_ANNOY_WINDOW_S seconds
    uint8_t n = 0;
    for (uint8_t i = 0; i < s_peb.tap_count; i++) {
        if (now - s_peb.taps[i] < PEBBLE_ANNOY_WINDOW_S) s_peb.taps[n++] = s_peb.taps[i];
    }
    if (n == PEBBLE_ANNOY_TAPS) {
        memmove(&s_peb.taps[0], &s_peb.taps[1], sizeof(float) * (PEBBLE_ANNOY_TAPS - 1));
        n--;
    }
    s_peb.taps[n++] = now;
    s_peb.tap_count = n;

    // Low affection: it gets annoyed one tap sooner
    uint8_t annoy_taps = (s_peb.feel.affection < 0.3f) ? (PEBBLE_ANNOY_TAPS - 1) : PEBBLE_ANNOY_TAPS;
    if (n >= annoy_taps) {
        s_peb.tap_count = 0;
        feel(MOOD_EVT_ANNOYED);
        face_react_cancel(&s_peb.life, FACE_REACT_HOLA);
        set_override(FACE_EXPR_MOLESTO, 6.0f, "ya po, para");
        speak(VOICE_MOLESTO);
        react(FACE_REACT_NO, 0);
        return;
    }

    int eye = hit_eye(x, y);
    if (eye >= 0) {
        react(FACE_REACT_AY, eye);
        feel(MOOD_EVT_POKE);
        speak(VOICE_AY);
        return;
    }

    if (n >= 2 && (now - s_peb.taps[n - 2]) < PEBBLE_DOUBLE_TAP_S) {
        face_react_cancel(&s_peb.life, FACE_REACT_HOLA);
        react(FACE_REACT_GUINO, 0);
        feel(MOOD_EVT_WINK);
        speak(VOICE_GUINO);
        return;
    }

    react(FACE_REACT_HOLA, 0);
    s_peb.tap_pop = 1.0f;
    feel(MOOD_EVT_HELLO_TAP);
    speak(VOICE_HOLA);
}

static void on_pebble_touch(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    lv_indev_t *indev = lv_indev_active();
    lv_point_t pt = { PEBBLE_CENTER_X, PEBBLE_CENTER_Y };
    if (indev) {
        lv_indev_get_point(indev, &pt);
    }

    if (code == LV_EVENT_PRESSED) {
        bool was_deep_asleep = s_peb.sleep_frozen;
        note_activity();
        if (s_peb.power_mode != PEBBLE_POWER_AWAKE) {
            set_power_mode(PEBBLE_POWER_AWAKE);
        }
        set_timer_period(PEBBLE_ACTIVE_MS);
        if (s_peb.sleep_frozen) {
            resume_pebble_timer();
        }

        s_peb.pointer_down = true;
        s_peb.press_x = pt.x;
        s_peb.press_y = pt.y;
        s_peb.last_x = pt.x;
        s_peb.last_y = pt.y;
        s_peb.press_s = s_peb.now_s;
        s_peb.press_moved = false;
        s_peb.press_long = false;
        s_peb.press_rubbed = false;
        s_peb.press_startled = false;
        s_peb.rub_last_x = pt.x;
        s_peb.rub_dir = 0;
        s_peb.press_flips = 0;
        memset(s_peb.rub_flips, 0, sizeof(s_peb.rub_flips));

        // Sometimes waking it from deep sleep gives it a fright
        // (less likely the more it likes you; never over a morning greeting)
        float startle_p = 0.45f * (1.0f - s_peb.feel.affection);
        if (was_deep_asleep && pt.y < PEBBLE_BOTTOM_ZONE_Y && !override_active() &&
            face_life_rand(&s_peb.life) < startle_p) {
            s_peb.press_startled = true;
            set_override(FACE_EXPR_ASUSTADO, 1.1f, "ah!");
            speak(VOICE_SUSTO);
        }

        s_peb.tx = clampf(((float)pt.x / (float)BSP_LCD_H_RES) * 2.0f - 1.0f, -1.0f, 1.0f);
        s_peb.ty = clampf(((float)pt.y / (float)BSP_LCD_V_RES) * 2.0f - 1.0f, -1.0f, 1.0f);
        s_peb.touch_until_s = s_peb.now_s + 2.2f;
        s_peb.tap_pop = 0.85f;
        s_peb.vy -= 1.4f;
    } else if (code == LV_EVENT_PRESSING) {
        if (!s_peb.pointer_down) return;
        s_peb.last_activity_s = s_peb.now_s;
        s_peb.last_x = pt.x;
        s_peb.last_y = pt.y;
        if (abs(pt.x - s_peb.press_x) > PEBBLE_TAP_MAX_MOVE || abs(pt.y - s_peb.press_y) > PEBBLE_TAP_MAX_MOVE) {
            s_peb.press_moved = true;
        }
        track_rub(pt.x);
        s_peb.tx = clampf(((float)pt.x / (float)BSP_LCD_H_RES) * 2.0f - 1.0f, -1.0f, 1.0f);
        s_peb.ty = clampf(((float)pt.y / (float)BSP_LCD_V_RES) * 2.0f - 1.0f, -1.0f, 1.0f);
        s_peb.touch_until_s = s_peb.now_s + 2.0f;
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        if (!s_peb.pointer_down) return;
        s_peb.pointer_down = false;
        note_activity();

        // Pats, giggles and startles already got their reaction
        if (s_peb.press_long || s_peb.press_rubbed || s_peb.press_startled) return;

        int32_t dx = s_peb.last_x - s_peb.press_x;
        int32_t dy = s_peb.last_y - s_peb.press_y;
        int32_t adx = (dx < 0) ? -dx : dx;
        int32_t ady = (dy < 0) ? -dy : dy;

        if (s_peb.coach) {
            const bool vertical = ady > (adx * 13) / 10;
            const bool horizontal = adx > (ady * 13) / 10 && s_peb.press_flips < 2;
            if (vertical && ady >= PEBBLE_SWIPE_MIN_DY) {
                s_peb.coach(dy < 0 ? PEBBLE_COACH_SWIPE_UP : PEBBLE_COACH_SWIPE_DOWN);
            } else if (horizontal && adx >= PEBBLE_SWIPE_MIN_DX) {
                s_peb.coach(dx < 0 ? PEBBLE_COACH_SWIPE_LEFT : PEBBLE_COACH_SWIPE_RIGHT);
            } else if (!s_peb.press_moved && s_peb.press_y < PEBBLE_BOTTOM_ZONE_Y) {
                handle_face_tap(s_peb.press_x, s_peb.press_y);
                s_peb.coach(PEBBLE_COACH_TAP);
            }
            return;
        }

        if (dy <= -PEBBLE_SWIPE_MIN_DY && ady > (adx * 13) / 10) {
            if (s_peb.on_action) {
                s_peb.on_action(PEBBLE_ACTION_OPEN_HUB);
            }
        } else if (dy >= PEBBLE_SWIPE_MIN_DY && ady > (adx * 13) / 10) {
            if (s_peb.on_action) {
                s_peb.on_action(PEBBLE_ACTION_OPEN_NOTIFY);
            }
        } else if (s_peb.press_flips < 2 && dx >= PEBBLE_SWIPE_MIN_DX && adx > (ady * 13) / 10) {
            if (s_peb.on_action) {
                s_peb.on_action(PEBBLE_ACTION_OPEN_T3);
            }
        } else if (s_peb.press_flips < 2 && dx <= -PEBBLE_SWIPE_MIN_DX && adx > (ady * 13) / 10) {
            if (s_peb.on_action) {
                s_peb.on_action(PEBBLE_ACTION_OPEN_SYSTEM);
            }
        } else if (adx <= PEBBLE_TAP_MAX_MOVE && ady <= PEBBLE_TAP_MAX_MOVE && !s_peb.press_moved) {
            if (s_peb.press_y <= PEBBLE_TOP_ZONE_Y && s_peb.msg_unread > 0 && s_peb.on_action) {
                s_peb.on_action(PEBBLE_ACTION_OPEN_MESSAGES);
            } else if (s_peb.press_y <= PEBBLE_TOP_ZONE_Y && s_peb.osv_notes > 0 && s_peb.on_action) {
                s_peb.on_action(PEBBLE_ACTION_OPEN_NOTIFY);
            } else if (s_peb.press_y >= PEBBLE_BOTTOM_ZONE_Y) {
                if (s_peb.on_action) {
                    if (s_peb.mood == PEBBLE_MOOD_OFFLINE) {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_WIFI);
                    } else if (s_peb.mood == PEBBLE_MOOD_NEEDS_QR) {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_TAILSCALE);
                    } else if (s_peb.mood == PEBBLE_MOOD_MESSAGE) {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_MESSAGES);
                    } else if (s_peb.mood == PEBBLE_MOOD_NOTIFY) {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_NOTIFY);
                    } else if (s_peb.mood == PEBBLE_MOOD_WORKING ||
                               s_peb.mood == PEBBLE_MOOD_QUESTION ||
                               s_peb.mood == PEBBLE_MOOD_DONE ||
                               s_peb.mood == PEBBLE_MOOD_ERROR) {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_T3);
                    } else if (s_peb.ota_available) {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_OTA);
                    } else {
                        s_peb.on_action(PEBBLE_ACTION_OPEN_HUB);
                    }
                }
            } else {
                handle_face_tap(s_peb.press_x, s_peb.press_y);
            }
        }
    }
}

static lv_obj_t *create_black_mask(lv_obj_t *parent, int32_t radius)
{
    lv_obj_t *m = lv_obj_create(parent);
    lv_obj_set_style_bg_color(m, COL_BG, 0);
    lv_obj_set_style_bg_opa(m, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(m, 0, 0);
    lv_obj_set_style_radius(m, radius, 0);
    lv_obj_set_style_pad_all(m, 0, 0);
    lv_obj_set_scrollable(m, false);
    lv_obj_set_clickable(m, false);
    lv_obj_set_hidden(m, true);
    return m;
}

void buddy_ui_pebble_build(lv_obj_t *parent,
                            buddy_pebble_action_cb_t on_action,
                            buddy_pebble_power_cb_t on_power_change)
{
    memset(&s_peb, 0, sizeof(s_peb));
    s_peb.on_action = on_action;
    s_peb.on_power_change = on_power_change;
    s_peb.visible = true;
    s_peb.timer_period_ms = PEBBLE_ACTIVE_MS;
    s_peb.last_tick_us = esp_timer_get_time();

    // Slow mood from NVS (catch-up for the time powered off happens once the clock syncs)
    buddy_mood_default(&s_peb.feel);
    if (!buddy_mood_nvs_load(&s_peb.feel, &s_peb.feel_saved_epoch)) {
        s_peb.feel_saved_epoch = 0;
    }
    s_peb.greeted_yday = -1;
    s_peb.last_pickup_hello_s = -PEBBLE_PICKUP_HELLO_S;
    s_peb.voice_tokens = PEBBLE_VOICE_BURST;
    s_peb.voice_last_s = -PEBBLE_VOICE_MIN_GAP_S;
    s_peb.voice_rng = esp_random() | 1u;
    s_peb.hour = -1;
    s_peb.cf = heap_caps_calloc(1, sizeof(pebble_confetti_t), MALLOC_CAP_SPIRAM);
    if (s_peb.cf) confetti_init(&s_peb.cf->sim, esp_random());
    s_peb.confetti_pending_at = -1.0f;
    s_peb.confetti_last_s = -PEBBLE_CONFETTI_COOLDOWN_S;

    // Face model: neutral pose, random life, a greeting on boot
    face_life_init(&s_peb.life, esp_random(), 0.0f);
    face_target(FACE_EXPR_IDLE, 0.0f, 0.0f, &s_peb.pose, &s_peb.palette);
    s_peb.draw_pose = s_peb.pose;
    s_peb.expr = FACE_EXPR_IDLE;
    s_peb.whisper_expr = FACE_EXPR_COUNT;
    s_peb.ov_expr = FACE_EXPR_IDLE;
    schedule_micro(8.0f, 6.0f);

    // Full-screen pure-black AMOLED canvas
    s_peb.root = lv_obj_create(parent);
    lv_obj_set_size(s_peb.root, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_pos(s_peb.root, 0, 0);
    lv_obj_set_style_bg_color(s_peb.root, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_peb.root, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_peb.root, 0, 0);
    lv_obj_set_style_pad_all(s_peb.root, 0, 0);
    lv_obj_set_style_radius(s_peb.root, 0, 0);
    lv_obj_set_scrollable(s_peb.root, false);
    lv_obj_set_clickable(s_peb.root, true);
    lv_obj_add_event_cb(s_peb.root, on_pebble_touch, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_peb.root, on_pebble_touch, LV_EVENT_PRESSING, NULL);
    lv_obj_add_event_cb(s_peb.root, on_pebble_touch, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(s_peb.root, on_pebble_touch, LV_EVENT_PRESS_LOST, NULL);

    // Top-center subtle status dot
    s_peb.status_dot = lv_obj_create(s_peb.root);
    lv_obj_set_size(s_peb.status_dot, 10, 10);
    lv_obj_align(s_peb.status_dot, LV_ALIGN_TOP_MID, 0, 32);
    lv_obj_set_style_radius(s_peb.status_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_peb.status_dot, COL_ACCENT, 0);
    lv_obj_set_style_bg_opa(s_peb.status_dot, LV_OPA_80, 0);
    lv_obj_set_style_border_width(s_peb.status_dot, 0, 0);
    lv_obj_set_style_pad_all(s_peb.status_dot, 0, 0);
    lv_obj_set_clickable(s_peb.status_dot, false);

    // Top-center ambient notification pill (shown only when buddy-notify items exist; swipe down or tap opens Avisos)
    s_peb.notify_pill = lv_obj_create(s_peb.root);
    lv_obj_set_size(s_peb.notify_pill, LV_SIZE_CONTENT, 32);
    lv_obj_align(s_peb.notify_pill, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_set_style_bg_color(s_peb.notify_pill, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_peb.notify_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_peb.notify_pill, COL_WARN, 0);
    lv_obj_set_style_border_width(s_peb.notify_pill, 1, 0);
    lv_obj_set_style_radius(s_peb.notify_pill, 16, 0);
    lv_obj_set_style_pad_hor(s_peb.notify_pill, 14, 0);
    lv_obj_set_style_pad_ver(s_peb.notify_pill, 0, 0);
    lv_obj_set_scrollable(s_peb.notify_pill, false);
    lv_obj_set_clickable(s_peb.notify_pill, false);
    lv_obj_set_hidden(s_peb.notify_pill, true);

    s_peb.notify_pill_lbl = lv_label_create(s_peb.notify_pill);
    lv_label_set_text(s_peb.notify_pill_lbl, "");
    lv_obj_set_style_text_color(s_peb.notify_pill_lbl, COL_ACCENT, 0);
    lv_obj_set_style_text_font(s_peb.notify_pill_lbl, UI_FONT_ES_SMALL, 0);
    lv_obj_center(s_peb.notify_pill_lbl);

    // Left-edge subtle T3 activity bar (shown only when T3 has waiting/active/inbox items; swipe right opens T3)
    s_peb.t3_edge_bar = lv_obj_create(s_peb.root);
    lv_obj_set_size(s_peb.t3_edge_bar, 5, 48);
    lv_obj_align(s_peb.t3_edge_bar, LV_ALIGN_LEFT_MID, 10, 0);
    lv_obj_set_style_radius(s_peb.t3_edge_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_peb.t3_edge_bar, COL_OK, 0);
    lv_obj_set_style_bg_opa(s_peb.t3_edge_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_peb.t3_edge_bar, 0, 0);
    lv_obj_set_style_pad_all(s_peb.t3_edge_bar, 0, 0);
    lv_obj_set_scrollable(s_peb.t3_edge_bar, false);
    lv_obj_set_clickable(s_peb.t3_edge_bar, false);
    lv_obj_set_hidden(s_peb.t3_edge_bar, true);

    // Multi-thread code panes (1..4 active editors below the eyes)
    s_peb.pane_prog[0] = 0.3f;
    s_peb.pane_prog[1] = 1.8f;
    s_peb.pane_prog[2] = 3.4f;
    s_peb.pane_prog[3] = 0.9f;
    s_peb.focus_pane = -1;

    for (int p = 0; p < PEBBLE_MAX_CODE_PANES; p++) {
        code_pane_ui_t *pane = &s_peb.panes[p];
        pane->bx = -1;
        pane->brad = -1;

        lv_obj_t *box = lv_obj_create(s_peb.root);
        lv_obj_set_size(box, 196, PEBBLE_CODE_PANE_H);
        lv_obj_set_style_bg_color(box, lv_color_hex(0x0D0C0A), 0);
        lv_obj_set_style_bg_opa(box, LV_OPA_COVER, 0);
        lv_obj_set_style_border_color(box, lv_color_hex(0x23211C), 0);
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_radius(box, 12, 0);
        lv_obj_set_style_pad_all(box, 0, 0);
        lv_obj_set_scrollbar_mode(box, LV_SCROLLBAR_MODE_OFF);
        lv_obj_set_scrollable(box, false);
        lv_obj_set_clickable(box, false);
        lv_obj_set_hidden(box, true);
        pane->box = box;

        lv_obj_t *dot = lv_obj_create(box);
        lv_obj_set_size(dot, 5, 5);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_hex(s_pane_accents[p]), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_style_pad_all(dot, 0, 0);
        lv_obj_set_clickable(dot, false);
        lv_obj_set_hidden(dot, true);
        pane->dot = dot;

        for (int row = 0; row < PEBBLE_CODE_ROWS; row++) {
            lv_obj_t *ln = lv_obj_create(box);
            lv_obj_set_size(ln, 10, 6);
            lv_obj_set_style_radius(ln, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(ln, lv_color_hex(0xA8A093), 0);
            lv_obj_set_style_bg_opa(ln, LV_OPA_COVER, 0);
            lv_obj_set_style_border_width(ln, 0, 0);
            lv_obj_set_style_pad_all(ln, 0, 0);
            lv_obj_set_clickable(ln, false);
            lv_obj_set_hidden(ln, true);
            pane->lines[row] = ln;
        }

        lv_obj_t *cur = lv_obj_create(box);
        lv_obj_set_size(cur, 4, 10);
        lv_obj_set_style_radius(cur, 1, 0);
        lv_obj_set_style_bg_color(cur, COL_ACCENT, 0);
        lv_obj_set_style_bg_opa(cur, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(cur, 0, 0);
        lv_obj_set_style_pad_all(cur, 0, 0);
        lv_obj_set_clickable(cur, false);
        lv_obj_set_hidden(cur, true);
        pane->cursor = cur;
    }

    // Avatar style accessories behind the eyes (ears / antenna / ghost sparks; hidden until style needs them)
    for (int i = 0; i < 2; i++) {
        lv_obj_t *eo = lv_obj_create(s_peb.root);
        lv_obj_remove_style_all(eo);
        lv_obj_set_style_bg_opa(eo, LV_OPA_COVER, 0);
        lv_obj_set_scrollable(eo, false);
        lv_obj_set_clickable(eo, false);
        lv_obj_set_hidden(eo, true);
        s_peb.ear_outer[i] = eo;

        lv_obj_t *ei = lv_obj_create(s_peb.root);
        lv_obj_remove_style_all(ei);
        lv_obj_set_style_bg_opa(ei, LV_OPA_90, 0);
        lv_obj_set_scrollable(ei, false);
        lv_obj_set_clickable(ei, false);
        lv_obj_set_hidden(ei, true);
        s_peb.ear_inner[i] = ei;

        lv_obj_t *gs = lv_obj_create(s_peb.root);
        lv_obj_remove_style_all(gs);
        lv_obj_set_size(gs, 18, 18);
        lv_obj_set_style_radius(gs, 4, 0);
        lv_obj_set_style_bg_opa(gs, LV_OPA_60, 0);
        lv_obj_set_style_transform_pivot_x(gs, 9, 0);
        lv_obj_set_style_transform_pivot_y(gs, 9, 0);
        lv_obj_set_style_transform_rotation(gs, 450, 0);
        lv_obj_set_scrollable(gs, false);
        lv_obj_set_clickable(gs, false);
        lv_obj_set_hidden(gs, true);
        s_peb.ghost_sparks[i] = gs;
    }

    s_peb.ant_stem = lv_obj_create(s_peb.root);
    lv_obj_remove_style_all(s_peb.ant_stem);
    lv_obj_set_size(s_peb.ant_stem, 8, 56);
    lv_obj_set_style_radius(s_peb.ant_stem, 4, 0);
    lv_obj_set_style_bg_opa(s_peb.ant_stem, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_peb.ant_stem, false);
    lv_obj_set_clickable(s_peb.ant_stem, false);
    lv_obj_set_hidden(s_peb.ant_stem, true);

    s_peb.ant_bulb = lv_obj_create(s_peb.root);
    lv_obj_remove_style_all(s_peb.ant_bulb);
    lv_obj_set_size(s_peb.ant_bulb, 30, 30);
    lv_obj_set_style_radius(s_peb.ant_bulb, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_peb.ant_bulb, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_peb.ant_bulb, false);
    lv_obj_set_clickable(s_peb.ant_bulb, false);
    lv_obj_set_hidden(s_peb.ant_bulb, true);

    // Two expressive eyes + in-eye detail children + pure-black brow, lower-lid & smile masks
    for (int i = 0; i < 2; i++) {
        lv_obj_t *eye = lv_obj_create(s_peb.root);
        lv_obj_set_style_bg_color(eye, lv_color_hex(0xF4F0E6), 0);
        lv_obj_set_style_bg_grad_color(eye, lv_color_hex(0xD8D0BF), 0);
        lv_obj_set_style_bg_grad_dir(eye, LV_GRAD_DIR_VER, 0);
        lv_obj_set_style_bg_opa(eye, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(eye, 0, 0);
        lv_obj_set_style_shadow_width(eye, 0, 0);
        lv_obj_set_style_pad_all(eye, 0, 0);
        lv_obj_set_style_clip_corner(eye, true, 0);
        lv_obj_set_scrollable(eye, false);
        lv_obj_set_clickable(eye, false);
        s_peb.eyes[i] = eye;

        lv_obj_t *gb = lv_obj_create(eye);
        lv_obj_remove_style_all(gb);
        lv_obj_set_scrollable(gb, false);
        lv_obj_set_clickable(gb, false);
        lv_obj_set_hidden(gb, true);
        s_peb.eye_glint_big[i] = gb;

        lv_obj_t *gs = lv_obj_create(eye);
        lv_obj_remove_style_all(gs);
        lv_obj_set_scrollable(gs, false);
        lv_obj_set_clickable(gs, false);
        lv_obj_set_hidden(gs, true);
        s_peb.eye_glint_sm[i] = gs;

        for (int k = 0; k < 2; k++) {
            lv_obj_t *sc = lv_obj_create(eye);
            lv_obj_remove_style_all(sc);
            lv_obj_set_size(sc, LV_PCT(100), 4);
            lv_obj_set_style_bg_color(sc, COL_BG, 0);
            lv_obj_set_style_bg_opa(sc, 60, 0);
            lv_obj_set_scrollable(sc, false);
            lv_obj_set_clickable(sc, false);
            lv_obj_set_hidden(sc, true);
            s_peb.eye_scan[i][k] = sc;
        }

        s_peb.brows[i] = create_black_mask(s_peb.root, 0);
        s_peb.lids[i] = create_black_mask(s_peb.root, 0);
        s_peb.masks[i] = create_black_mask(s_peb.root, LV_RADIUS_CIRCLE);

        s_peb.cache[i].palette = (face_palette_t)-1;
    }

    // Lower-face style accents (blush cheeks, bear snout, nose/beak, cat :3 smile)
    for (int i = 0; i < 2; i++) {
        lv_obj_t *bl = lv_obj_create(s_peb.root);
        lv_obj_remove_style_all(bl);
        lv_obj_set_size(bl, 40, 22);
        lv_obj_set_style_radius(bl, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_opa(bl, LV_OPA_40, 0);
        lv_obj_set_scrollable(bl, false);
        lv_obj_set_clickable(bl, false);
        lv_obj_set_hidden(bl, true);
        s_peb.cheek_blush[i] = bl;
    }

    s_peb.snout_bg = lv_obj_create(s_peb.root);
    lv_obj_remove_style_all(s_peb.snout_bg);
    lv_obj_set_size(s_peb.snout_bg, 88, 54);
    lv_obj_set_style_radius(s_peb.snout_bg, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_peb.snout_bg, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_peb.snout_bg, false);
    lv_obj_set_clickable(s_peb.snout_bg, false);
    lv_obj_set_hidden(s_peb.snout_bg, true);

    s_peb.nose_obj = lv_obj_create(s_peb.root);
    lv_obj_remove_style_all(s_peb.nose_obj);
    lv_obj_set_size(s_peb.nose_obj, 20, 13);
    lv_obj_set_style_radius(s_peb.nose_obj, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_peb.nose_obj, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(s_peb.nose_obj, false);
    lv_obj_set_clickable(s_peb.nose_obj, false);
    lv_obj_set_hidden(s_peb.nose_obj, true);

    lv_obj_t **mouths[2] = { &s_peb.mouth_l, &s_peb.mouth_r };
    for (int i = 0; i < 2; i++) {
        lv_obj_t *ma = lv_arc_create(s_peb.root);
        lv_obj_set_size(ma, 24, 24);
        lv_arc_set_bg_angles(ma, 20, 160);
        lv_arc_set_value(ma, 0);
        lv_obj_remove_style(ma, NULL, LV_PART_KNOB);
        lv_obj_set_style_arc_width(ma, 4, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(ma, true, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(ma, LV_OPA_COVER, LV_PART_MAIN);
        lv_obj_set_style_arc_opa(ma, LV_OPA_TRANSP, LV_PART_INDICATOR);
        lv_obj_set_style_bg_opa(ma, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(ma, 0, 0);
        lv_obj_set_style_pad_all(ma, 0, 0);
        lv_obj_set_clickable(ma, false);
        lv_obj_set_hidden(ma, true);
        *mouths[i] = ma;
    }

    s_peb.avatar_style = AVATAR_CLASSIC;
    s_peb.avatar_style_dirty = true;

    // Reading glasses (above eyes in Z-order; slides down when a T3 thread runs)
    for (int i = 0; i < 2; i++) {
        lv_obj_t *lens = lv_obj_create(s_peb.root);
        lv_obj_set_size(lens, PEBBLE_GLASSES_W, PEBBLE_GLASSES_H);
        lv_obj_set_style_radius(lens, 22, 0);
        lv_obj_set_style_bg_color(lens, COL_OK, 0);
        lv_obj_set_style_bg_opa(lens, 30, 0);
        lv_obj_set_style_border_color(lens, lv_color_hex(0x968E80), 0);
        lv_obj_set_style_border_width(lens, 5, 0);
        lv_obj_set_style_border_opa(lens, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_all(lens, 0, 0);
        lv_obj_set_scrollable(lens, false);
        lv_obj_set_clickable(lens, false);
        lv_obj_set_hidden(lens, true);
        s_peb.glasses_lens[i] = lens;
    }

    lv_obj_t *bridge = lv_arc_create(s_peb.root);
    lv_obj_set_size(bridge, PEBBLE_GLASSES_BRIDGE, PEBBLE_GLASSES_BRIDGE);
    lv_arc_set_bg_angles(bridge, 218, 322);
    lv_arc_set_value(bridge, 0);
    lv_obj_remove_style(bridge, NULL, LV_PART_KNOB);
    lv_obj_set_style_arc_width(bridge, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(bridge, true, LV_PART_MAIN);
    lv_obj_set_style_arc_color(bridge, lv_color_hex(0x7D766A), LV_PART_MAIN);
    lv_obj_set_style_arc_opa(bridge, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(bridge, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(bridge, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bridge, 0, 0);
    lv_obj_set_style_pad_all(bridge, 0, 0);
    lv_obj_set_clickable(bridge, false);
    lv_obj_set_hidden(bridge, true);
    s_peb.glasses_bridge = bridge;

    // Floating '?' badge for pending T3 questions
    s_peb.q_badge = lv_obj_create(s_peb.root);
    lv_obj_set_size(s_peb.q_badge, 56, 56);
    lv_obj_set_style_radius(s_peb.q_badge, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_peb.q_badge, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_peb.q_badge, COL_WARN, 0);
    lv_obj_set_style_border_opa(s_peb.q_badge, LV_OPA_50, 0);
    lv_obj_set_style_border_width(s_peb.q_badge, 2, 0);
    lv_obj_set_style_pad_all(s_peb.q_badge, 0, 0);
    lv_obj_set_scrollable(s_peb.q_badge, false);
    lv_obj_set_clickable(s_peb.q_badge, false);
    lv_obj_set_hidden(s_peb.q_badge, true);

    lv_obj_t *q_lbl = lv_label_create(s_peb.q_badge);
    lv_label_set_text(q_lbl, "?");
    lv_obj_set_style_text_color(q_lbl, lv_color_hex(0xF6BC8D), 0);
    lv_obj_set_style_text_font(q_lbl, &lv_font_montserrat_32, 0);
    lv_obj_center(q_lbl);

    // Sage celebration check + sparkles when a thread finishes
    s_peb.done_check = lv_label_create(s_peb.root);
    lv_label_set_text(s_peb.done_check, LV_SYMBOL_OK);
    lv_obj_set_style_text_color(s_peb.done_check, COL_OK, 0);
    lv_obj_set_style_text_font(s_peb.done_check, &lv_font_montserrat_28, 0);
    lv_obj_set_clickable(s_peb.done_check, false);
    lv_obj_set_hidden(s_peb.done_check, true);

    for (int k = 0; k < 2; k++) {
        lv_obj_t *dot = lv_obj_create(s_peb.root);
        lv_obj_set_size(dot, 8, 8);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, COL_OK, 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_clickable(dot, false);
        lv_obj_set_hidden(dot, true);
        s_peb.done_dots[k] = dot;
    }

    // Confetti pool, above the eyes and the done check; no theme styles, hidden until a burst
    for (int i = 0; s_peb.cf && i < CONFETTI_MAX; i++) {
        lv_obj_t *pc = lv_obj_create(s_peb.root);
        lv_obj_remove_style_all(pc);
        lv_obj_set_style_bg_opa(pc, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(pc, 2, 0);
        lv_obj_set_scrollable(pc, false);
        lv_obj_set_clickable(pc, false);
        lv_obj_set_hidden(pc, true);
        s_peb.cf->obj[i] = pc;
    }

    // Bottom whispered OS status & sub-line (watch-grade 22px / 18px)
    s_peb.lbl_whisper = lv_label_create(s_peb.root);
    lv_label_set_text(s_peb.lbl_whisper, CONFIG_BUDDY_DEVICE_NAME);
    lv_label_set_long_mode(s_peb.lbl_whisper, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_peb.lbl_whisper, 360);
    lv_obj_set_style_text_align(s_peb.lbl_whisper, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_peb.lbl_whisper, COL_DIM, 0);
    lv_obj_set_style_text_font(s_peb.lbl_whisper, UI_FONT_ES_BODY, 0);
    lv_obj_align(s_peb.lbl_whisper, LV_ALIGN_BOTTOM_MID, 0, -42);
    lv_obj_set_clickable(s_peb.lbl_whisper, false);

    s_peb.lbl_sub = lv_label_create(s_peb.root);
    lv_label_set_text(s_peb.lbl_sub, "");
    lv_label_set_long_mode(s_peb.lbl_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_peb.lbl_sub, 340);
    lv_obj_set_style_text_align(s_peb.lbl_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_peb.lbl_sub, COL_DIM, 0);
    lv_obj_set_style_text_font(s_peb.lbl_sub, UI_FONT_ES_SMALL, 0);
    lv_obj_align(s_peb.lbl_sub, LV_ALIGN_BOTTOM_MID, 0, -48);
    lv_obj_set_clickable(s_peb.lbl_sub, false);
    lv_obj_set_hidden(s_peb.lbl_sub, true);

    // Clean CPU & RAM micro-bars (96x6 px each)
    s_peb.bar_cpu = lv_bar_create(s_peb.root);
    lv_obj_set_size(s_peb.bar_cpu, 96, 6);
    lv_bar_set_range(s_peb.bar_cpu, 0, 100);
    lv_obj_set_style_bg_color(s_peb.bar_cpu, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_peb.bar_cpu, lv_color_hex(0xB8B0A0), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_peb.bar_cpu, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(s_peb.bar_cpu, 3, LV_PART_INDICATOR);
    lv_obj_align(s_peb.bar_cpu, LV_ALIGN_BOTTOM_MID, -56, -34);
    lv_obj_set_clickable(s_peb.bar_cpu, false);
    lv_obj_set_hidden(s_peb.bar_cpu, true);

    s_peb.bar_ram = lv_bar_create(s_peb.root);
    lv_obj_set_size(s_peb.bar_ram, 96, 6);
    lv_bar_set_range(s_peb.bar_ram, 0, 100);
    lv_obj_set_style_bg_color(s_peb.bar_ram, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_peb.bar_ram, COL_OK, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_peb.bar_ram, 3, LV_PART_MAIN);
    lv_obj_set_style_radius(s_peb.bar_ram, 3, LV_PART_INDICATOR);
    lv_obj_align(s_peb.bar_ram, LV_ALIGN_BOTTOM_MID, 56, -34);
    lv_obj_set_clickable(s_peb.bar_ram, false);
    lv_obj_set_hidden(s_peb.bar_ram, true);

    // Subtle stone swipe-up handle pill
    s_peb.handle_bar = lv_obj_create(s_peb.root);
    lv_obj_set_size(s_peb.handle_bar, 54, 5);
    lv_obj_align(s_peb.handle_bar, LV_ALIGN_BOTTOM_MID, 0, -18);
    lv_obj_set_style_radius(s_peb.handle_bar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_peb.handle_bar, COL_BORDER, 0);
    lv_obj_set_style_bg_opa(s_peb.handle_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_peb.handle_bar, 0, 0);
    lv_obj_set_style_pad_all(s_peb.handle_bar, 0, 0);
    lv_obj_set_clickable(s_peb.handle_bar, false);

    // Greet warmly on boot
    react(FACE_REACT_HOLA, 0);
    s_peb.last_activity_s = 0.0f;
    s_peb.last_bar_cpu = 255;
    s_peb.last_bar_ram = 255;
    s_peb.last_whisper_col = UINT32_MAX;
    s_peb.last_sub_col = UINT32_MAX;

    render_pebble();
    s_peb.timer = lv_timer_create(pebble_timer_cb, PEBBLE_ACTIVE_MS, NULL);
}

void buddy_ui_pebble_set_visible(bool visible)
{
    if (!s_peb.root) return;
    s_peb.visible = visible;
    lv_obj_set_hidden(s_peb.root, !visible);

    if (visible) {
        note_activity();
        if (s_peb.power_mode != PEBBLE_POWER_AWAKE) {
            set_power_mode(PEBBLE_POWER_AWAKE);
        }
        set_timer_period(PEBBLE_ACTIVE_MS);
        resume_pebble_timer();
    } else {
        s_peb.pointer_down = false;
        s_peb.sleep_frozen = false;
        s_peb.confetti_pending_at = -1.0f;
        if (s_peb.cf) confetti_stop(&s_peb.cf->sim);
        render_confetti();
        if (s_peb.power_mode != PEBBLE_POWER_AWAKE) {
            set_power_mode(PEBBLE_POWER_AWAKE);
        }
        if (s_peb.timer) {
            lv_timer_pause(s_peb.timer);
        }
    }
}

void buddy_ui_pebble_get_mood(buddy_mood_t *out)
{
    if (out) *out = s_peb.feel;
}

void buddy_ui_pebble_observe(bool eco, bool ota)
{
    unsigned flags = (eco ? OBS_ECO : 0) | (ota ? OBS_OTA : 0);
    if (s_peb.visible) {
        if (s_peb.pointer_down) flags |= OBS_PRESS;
        if (s_peb.sleep_frozen) flags |= OBS_FROZEN;
        if (s_peb.face_down) flags |= OBS_FACE_DOWN;
        if (face_react_any(&s_peb.life, s_peb.now_s)) flags |= OBS_REACTION;
        if (fabsf(s_peb.tilt_x) + fabsf(s_peb.tilt_y) >= PEBBLE_TILT_ACTIVE) flags |= OBS_TILT;
    }
    buddy_observe_ui(flags, s_peb.visible ? s_peb.power_mode : 3,
                     s_peb.visible ? s_peb.mood : 9,
                     s_peb.visible ? (unsigned)fmaxf(0, s_peb.now_s - s_peb.last_activity_s) : 0);
}

bool buddy_ui_pebble_work_off_due(void)
{
    return buddy_work_off_due(s_peb.visible && s_peb.mood == PEBBLE_MOOD_WORKING,
                              s_peb.on_battery, s_peb.power_mode == PEBBLE_POWER_WORK_DIM,
                              s_peb.pointer_down, s_peb.now_s - s_peb.last_activity_s);
}

bool buddy_ui_pebble_confetti_active(void)
{
    return s_peb.visible && s_peb.cf && confetti_active(&s_peb.cf->sim);
}

bool buddy_ui_pebble_is_sleeping(void)
{
    return s_peb.visible && s_peb.sleeping;
}

buddy_pebble_power_mode_t buddy_ui_pebble_get_power_mode(void)
{
    return s_peb.visible ? s_peb.power_mode : PEBBLE_POWER_AWAKE;
}

void buddy_ui_pebble_doze(void)
{
    s_peb.last_activity_s = s_peb.now_s - 3600.0f;
    s_peb.yawned = true;
}

void buddy_ui_pebble_set_coach(buddy_pebble_coach_cb_t cb)
{
    s_peb.coach = cb;
    if (cb) buddy_ui_pebble_wake(false);
}

void buddy_ui_pebble_wake(bool greet)
{
    note_activity();
    if (s_peb.power_mode != PEBBLE_POWER_AWAKE) {
        set_power_mode(PEBBLE_POWER_AWAKE);
    }
    set_timer_period(PEBBLE_ACTIVE_MS);
    resume_pebble_timer();
    if (greet) {
        react(FACE_REACT_HOLA, 0);
        s_peb.tap_pop = 0.9f;
    }
}

// Shaken: dizzy eyes; shaking it again and again annoys it.
static void on_shaken(void)
{
    float now = s_peb.now_s;
    s_peb.shakes[s_peb.shake_idx] = now;
    s_peb.shake_idx = (uint8_t)((s_peb.shake_idx + 1) % PEBBLE_DIZZY_ANNOY);
    int recent = 0;
    for (int i = 0; i < PEBBLE_DIZZY_ANNOY; i++) {
        if (s_peb.shakes[i] > 0.0f && (now - s_peb.shakes[i]) < PEBBLE_DIZZY_WINDOW_S) recent++;
    }

    face_react_cancel(&s_peb.life, FACE_REACT_HOLA);
    face_react_cancel(&s_peb.life, FACE_REACT_POP);
    react(FACE_REACT_MAREO, 0);
    if (recent >= PEBBLE_DIZZY_ANNOY) {
        memset(s_peb.shakes, 0, sizeof(s_peb.shakes));
        set_override(FACE_EXPR_MOLESTO, face_react_duration(FACE_REACT_MAREO) + 3.0f, "ya po, me mareo");
        feel(MOOD_EVT_ANNOYED);
        speak(VOICE_MOLESTO);
    } else {
        clear_override();
        feel(MOOD_EVT_SHAKEN);
        speak(VOICE_MAREO);
    }
}

void buddy_ui_pebble_motion(uint32_t evts, float tilt_x, float tilt_y, bool face_down)
{
    s_peb.tilt_x = clampf(tilt_x, -1.0f, 1.0f);
    s_peb.tilt_y = clampf(tilt_y, -1.0f, 1.0f);
    s_peb.face_down = face_down;
    if (!s_peb.visible) return;

    if (evts & MOTION_EVT_FACE_DOWN) {
        // The timer forces sleep while face down; make sure it is running to get there
        clear_override();
        resume_pebble_timer();
    }

    if (evts & (MOTION_EVT_PICKUP | MOTION_EVT_FACE_UP | MOTION_EVT_SHAKE)) {
        buddy_observe_motion();
        bool was_asleep = s_peb.sleeping || s_peb.sleep_frozen;
        buddy_ui_pebble_wake(false);
        float now = s_peb.now_s;

        if (evts & MOTION_EVT_SHAKE) {
            on_shaken();
            if (s_peb.coach) s_peb.coach(PEBBLE_COACH_SHAKE);
        } else if (was_asleep) {
            // Woken by being picked up / turned over: a little "oh! hi"
            react(FACE_REACT_POP, 0);
            if (!override_active()) set_override(FACE_EXPR_SORPRESA, 0.9f, "uy, hola");
            s_peb.last_pickup_hello_s = now;
            feel(MOOD_EVT_PICKED_UP);
            speak(VOICE_SORPRESA);
        } else if ((evts & MOTION_EVT_PICKUP) && !override_active() &&
                   !face_react_any(&s_peb.life, now) &&
                   (now - s_peb.last_pickup_hello_s) >= PEBBLE_PICKUP_HELLO_S) {
            react(FACE_REACT_HOLA, 0);
            s_peb.last_pickup_hello_s = now;
            feel(MOOD_EVT_PICKED_UP);
            speak(VOICE_HOLA);
        }
    }
}

void buddy_ui_pebble_sync(const buddy_power_status_t *pwr, bool pwr_ok,
                           const buddy_wifi_status_t *wst,
                           const buddy_ts_status_t *tst,
                           const buddy_ota_status_t *ost,
                           const buddy_osvaldo_status_t *osv)
{
    if (!s_peb.root) return;

    tick_feel();
    bool was_ota_available = s_peb.ota_available;
    s_peb.wifi_connected = (wst && wst->state == BUDDY_WIFI_CONNECTED);
    s_peb.ts_connected = (tst && tst->state == BUDDY_TS_CONNECTED);
    s_peb.ota_available = (ost && ost->state == BUDDY_OTA_UPDATE_AVAILABLE);
    s_peb.time_synced = (wst && wst->time_synced);
    if (s_peb.time_synced) {
        time_t now_t = time(NULL);
        struct tm lt = {0};
        localtime_r(&now_t, &lt);
        s_peb.hour = (int8_t)lt.tm_hour;
        s_peb.yday = (int16_t)lt.tm_yday;
        s_peb.night = (lt.tm_hour >= 23 || lt.tm_hour < 7);
        // Credit the time spent powered off since the last mood save (once)
        if (s_peb.feel_saved_epoch > 1700000000LL && (int64_t)now_t > s_peb.feel_saved_epoch) {
            buddy_mood_elapsed_off(&s_peb.feel, (float)((int64_t)now_t - s_peb.feel_saved_epoch));
        }
        s_peb.feel_saved_epoch = 0;
    } else {
        s_peb.night = false;
    }
    s_peb.on_battery = (pwr_ok && pwr && pwr->battery_connected && !pwr->vbus_in);
    s_peb.battery_low = (s_peb.on_battery && pwr->battery_percent >= 0 &&
                         pwr->battery_percent <= PEBBLE_LOW_BATT_PCT);

    if (s_peb.ota_available && ost->remote_version[0] != '\0') {
        strncpy(s_peb.ota_ver, ost->remote_version, sizeof(s_peb.ota_ver) - 1);
        s_peb.ota_ver[sizeof(s_peb.ota_ver) - 1] = '\0';
    } else {
        s_peb.ota_ver[0] = '\0';
    }

    // Sync Osvaldo T3 telemetry
    bool wake_now = false;
    bool was_working = (s_peb.osv_running > 0);
    bool was_waiting = (s_peb.osv_waiting > 0);
    uint16_t prev_running = s_peb.osv_running;
    if (osv && osv->reachable) {
        s_peb.osv_reachable = true;
        s_peb.osv_cpu = osv->cpu_pct;
        s_peb.osv_ram = osv->ram_pct;
        s_peb.osv_running = osv->running;
        s_peb.osv_waiting = osv->waiting;
        s_peb.osv_inbox = osv->inbox;
        s_peb.osv_notes = osv->notes;
        strncpy(s_peb.active_title, osv->active_title, sizeof(s_peb.active_title) - 1);
        s_peb.active_title[sizeof(s_peb.active_title) - 1] = '\0';
        strncpy(s_peb.waiting_title, osv->waiting_title, sizeof(s_peb.waiting_title) - 1);
        s_peb.waiting_title[sizeof(s_peb.waiting_title) - 1] = '\0';
        strncpy(s_peb.done_title, osv->done_title, sizeof(s_peb.done_title) - 1);
        s_peb.done_title[sizeof(s_peb.done_title) - 1] = '\0';

        if (s_peb.osv_running > 0 && !was_working) {
            s_peb.work_since_s = s_peb.now_s;
        }

        if (!s_peb.has_seen_event || osv->event_seq < s_peb.last_event_seq) {
            s_peb.has_seen_event = true;
            s_peb.last_event_seq = osv->event_seq;
        } else if (osv->event_seq > s_peb.last_event_seq) {
            buddy_observe_t3();
            s_peb.last_event_seq = osv->event_seq;
            wake_now = true;
            clear_override();
            if (osv->last_event == BUDDY_OSVALDO_EVT_DONE) {
                // Prefer the exact run time from the server; fall back to local timing
                float run_s = (osv->done_run_s > 0) ? (float)osv->done_run_s
                            : (was_working ? (s_peb.now_s - s_peb.work_since_s) : 0.0f);
                s_peb.done_proud = (run_s >= PEBBLE_PROUD_RUN_S);
                feel(s_peb.done_proud ? MOOD_EVT_PROUD : MOOD_EVT_DONE);
                s_peb.done_run_min = (uint16_t)(run_s / 60.0f);
                s_peb.done_until_s = s_peb.now_s + PEBBLE_DONE_HOLD_S;
                if (s_peb.now_s - s_peb.confetti_last_s >= PEBBLE_CONFETTI_COOLDOWN_S) {
                    s_peb.confetti_pending_at = s_peb.now_s + PEBBLE_CONFETTI_DELAY_S;
                    s_peb.confetti_n = s_peb.done_proud ? PEBBLE_CONFETTI_PROUD_N : PEBBLE_CONFETTI_N;
                    s_peb.confetti_n2 = s_peb.done_proud ? PEBBLE_CONFETTI_PROUD_N : 0;
                    if (s_peb.battery_low) {  // low battery: half the pieces
                        s_peb.confetti_n /= 2;
                        s_peb.confetti_n2 /= 2;
                    }
                }
                react(FACE_REACT_HOLA, 0);
                s_peb.tap_pop = 1.0f;
            } else if (osv->last_event == BUDDY_OSVALDO_EVT_QUESTION) {
                react(FACE_REACT_POP, 0);
                s_peb.tap_pop = 0.9f;
            } else if (osv->last_event == BUDDY_OSVALDO_EVT_ERROR) {
                snprintf(s_peb.error_title, sizeof(s_peb.error_title), "%s", osv->error_title);
                s_peb.error_until_s = s_peb.now_s + PEBBLE_ERROR_HOLD_S;
                react(FACE_REACT_SUSPIRO, 0);
                feel(MOOD_EVT_ERROR);
                if (buddy_audio_get_alerts_enabled()) speak(VOICE_TRISTE);
            } else if (osv->last_event == BUDDY_OSVALDO_EVT_NOTIFY) {
                snprintf(s_peb.notify_title, sizeof(s_peb.notify_title), "%s", osv->notify_title);
                snprintf(s_peb.notify_source, sizeof(s_peb.notify_source), "%s", osv->notify_source);
                s_peb.notify_level = osv->notify_level;
                s_peb.notify_until_s = s_peb.now_s + PEBBLE_NOTIFY_HOLD_S;
                if (osv->notify_level == BUDDY_NOTIFY_OK) {
                    react(FACE_REACT_HOLA, 0);
                    s_peb.tap_pop = 1.0f;
                } else if (osv->notify_level == BUDDY_NOTIFY_ERROR) {
                    react(FACE_REACT_SUSPIRO, 0);
                } else {
                    react(FACE_REACT_POP, 0);
                    s_peb.tap_pop = 0.9f;
                }
            }
        }
        if (osv->waiting > 0) {
            // Wake on transition into QUESTION (or from sleep), while letting
            // unattended questions on battery eco-dim after PEBBLE_QUESTION_DIM_S.
            if (!was_waiting || s_peb.sleeping || s_peb.sleep_frozen) {
                wake_now = true;
            }
        } else {
            // Question was just answered: give a fresh awake window instead of
            // snapping straight to SLEEP or WORK_DIM on the very next frame.
            if (was_waiting && !s_peb.sleeping && !s_peb.face_down) {
                note_activity();
            }
            if (osv->running > 0) {
                // Wake on transition into WORKING (or from sleep), but let long runs
                // dim down to PEBBLE_POWER_WORK_DIM after PEBBLE_WORK_DIM_S on battery.
                if (osv->running > prev_running || s_peb.sleeping || s_peb.sleep_frozen) {
                    wake_now = true;
                }
            }
        }
    } else {
        s_peb.osv_reachable = false;
        s_peb.osv_running = 0;
        s_peb.osv_waiting = 0;
        s_peb.osv_inbox = 0;
        s_peb.osv_notes = 0;
    }

    // Ambient edge cues (hidden when idle so Pebble stays pure true-black)
    bool show_msg_pill = (s_peb.msg_unread > 0);
    bool show_notes = !show_msg_pill && s_peb.osv_reachable && s_peb.osv_notes > 0;
    bool show_top_pill = show_msg_pill || show_notes;
    if (s_peb.notify_pill) {
        if (lv_obj_is_hidden(s_peb.notify_pill) == show_top_pill) {
            lv_obj_set_hidden(s_peb.notify_pill, !show_top_pill);
        }
        if (show_msg_pill && s_peb.notify_pill_lbl) {
            char nb[32];
            snprintf(nb, sizeof(nb), "\xE2\x99\xA5  %u", (unsigned)s_peb.msg_unread);
            lv_obj_set_style_border_color(s_peb.notify_pill, lv_color_hex(0xF28B9C), 0);
            lv_obj_set_style_text_color(s_peb.notify_pill_lbl, lv_color_hex(0xF28B9C), 0);
            buddy_ui_set_text_if_changed(s_peb.notify_pill_lbl, nb);
        } else if (show_notes && s_peb.notify_pill_lbl) {
            char nb[24];
            snprintf(nb, sizeof(nb), LV_SYMBOL_BELL "  %u", (unsigned)s_peb.osv_notes);
            lv_obj_set_style_border_color(s_peb.notify_pill, COL_WARN, 0);
            lv_obj_set_style_text_color(s_peb.notify_pill_lbl, COL_ACCENT, 0);
            buddy_ui_set_text_if_changed(s_peb.notify_pill_lbl, nb);
        }
    }
    if (s_peb.status_dot && lv_obj_is_hidden(s_peb.status_dot) != show_top_pill) {
        lv_obj_set_hidden(s_peb.status_dot, show_top_pill);
    }
    if (s_peb.t3_edge_bar) {
        bool show_t3 = s_peb.osv_reachable &&
                       (s_peb.osv_waiting > 0 || s_peb.osv_running > 0 || s_peb.osv_inbox > 0);
        if (lv_obj_is_hidden(s_peb.t3_edge_bar) == show_t3) {
            lv_obj_set_hidden(s_peb.t3_edge_bar, !show_t3);
        }
        if (show_t3) {
            lv_color_t col = (s_peb.osv_waiting > 0) ? COL_WARN :
                             (s_peb.osv_running > 0) ? COL_OK : COL_ACCENT_SOFT;
            lv_obj_set_style_bg_color(s_peb.t3_edge_bar, col, 0);
        }
    }

    // Plugged into USB: wake up and show it is charging
    bool vbus = (pwr_ok && pwr && pwr->vbus_in);
    bool plugged = (pwr_ok && s_peb.synced_once && vbus && !s_peb.vbus_prev);
    if (pwr_ok) {
        s_peb.vbus_prev = vbus;
    }
    if (plugged) {
        wake_now = true;
    }

    if (wake_now) {
        buddy_ui_pebble_wake(false);
    }

    // Mood priority: Network errors -> Question (?) -> Done celebration -> Working -> Idle
    pebble_mood_t mood;
    if (wst && wst->state == BUDDY_WIFI_CONNECTING) {
        mood = PEBBLE_MOOD_CONNECTING;
    } else if (!s_peb.wifi_connected) {
        mood = PEBBLE_MOOD_OFFLINE;
    } else if (tst && tst->state == BUDDY_TS_NEEDS_LOGIN) {
        mood = PEBBLE_MOOD_NEEDS_QR;
    } else if (s_peb.now_s < s_peb.msg_until_s) {
        mood = PEBBLE_MOOD_MESSAGE;
    } else if (s_peb.osv_reachable && s_peb.osv_waiting > 0) {
        mood = PEBBLE_MOOD_QUESTION;
    } else if (s_peb.now_s < s_peb.notify_until_s) {
        mood = PEBBLE_MOOD_NOTIFY;
    } else if (s_peb.now_s < s_peb.error_until_s) {
        mood = PEBBLE_MOOD_ERROR;
    } else if (s_peb.now_s < s_peb.done_until_s) {
        mood = PEBBLE_MOOD_DONE;
    } else if (s_peb.osv_reachable && s_peb.osv_running > 0) {
        mood = PEBBLE_MOOD_WORKING;
    } else {
        mood = PEBBLE_MOOD_IDLE;
    }
    set_mood(mood);

    // The server knows how long the question has really been waiting (survives reboots)
    if (s_peb.mood == PEBBLE_MOOD_QUESTION && osv && osv->reachable && osv->question_age_s > 0) {
        s_peb.question_since_s = s_peb.now_s - (float)osv->question_age_s;
    }
    // Another thread joined while working: think about it for a moment
    if (s_peb.mood == PEBBLE_MOOD_WORKING && prev_running > 0 && s_peb.osv_running > prev_running) {
        s_peb.think_until_s = s_peb.now_s + PEBBLE_THINK_S;
    }

    // Local moments that only make sense on the calm idle face
    if (s_peb.mood == PEBBLE_MOOD_IDLE && !s_peb.sleeping) {
        if (plugged) {
            set_override(FACE_EXPR_CARGANDO, 4.0f, NULL);
            react(FACE_REACT_POP, 0);
        } else if (s_peb.synced_once && s_peb.ota_available && !was_ota_available) {
            set_override(FACE_EXPR_SORPRESA, 1.5f, NULL);
            react(FACE_REACT_POP, 0);
        }
    }
    s_peb.synced_once = true;

    // Format whispered clock
    if (s_peb.time_synced) {
        time_t now = 0;
        struct tm ti = {0};
        time(&now);
        localtime_r(&now, &ti);
        strftime(s_peb.clock_text, sizeof(s_peb.clock_text), "%H:%M", &ti);
    } else {
        int64_t up_s = esp_timer_get_time() / 1000000LL;
        int mins = (int)((up_s / 60) % 60);
        int hrs = (int)(up_s / 3600);
        snprintf(s_peb.clock_text, sizeof(s_peb.clock_text), "%02d:%02d", hrs, mins);
    }

    // Format whispered power
    if (pwr_ok && pwr) {
        if (pwr->battery_connected) {
            snprintf(s_peb.power_text, sizeof(s_peb.power_text), "%d%%%s",
                     pwr->battery_percent, pwr->charging ? "+" : "");
        } else if (pwr->vbus_in) {
            snprintf(s_peb.power_text, sizeof(s_peb.power_text), "USB");
        } else {
            s_peb.power_text[0] = '\0';
        }
    } else if (!buddy_power_is_ready()) {
        snprintf(s_peb.power_text, sizeof(s_peb.power_text), "USB");
    }

    update_whisper_label();
}

void buddy_ui_pebble_sync_messages(const buddy_msg_status_t *msg)
{
    if (!s_peb.root || !msg) return;

    s_peb.msg_unread = msg->unread;

    if (!s_peb.has_seen_msg_event || msg->event_seq < s_peb.last_msg_event_seq) {
        s_peb.has_seen_msg_event = true;
        s_peb.last_msg_event_seq = msg->event_seq;
        return;
    }

    if (msg->event_seq > s_peb.last_msg_event_seq) {
        s_peb.last_msg_event_seq = msg->event_seq;
        snprintf(s_peb.msg_from, sizeof(s_peb.msg_from), "%s",
                 msg->latest.from[0] ? msg->latest.from : msg->partner_name);
        if (msg->latest.text[0] != '\0') {
            snprintf(s_peb.msg_preview, sizeof(s_peb.msg_preview), "%.60s", msg->latest.text);
        } else if (strcmp(msg->latest.kind, "photo") == 0) {
            snprintf(s_peb.msg_preview, sizeof(s_peb.msg_preview), "Te envió una foto");
        } else if (strcmp(msg->latest.kind, "gif") == 0) {
            snprintf(s_peb.msg_preview, sizeof(s_peb.msg_preview), "Te envió un GIF");
        } else if (strcmp(msg->latest.kind, "video") == 0) {
            snprintf(s_peb.msg_preview, sizeof(s_peb.msg_preview), "Te envió un video");
        } else {
            snprintf(s_peb.msg_preview, sizeof(s_peb.msg_preview), "Nuevo mensaje");
        }
        s_peb.msg_until_s = s_peb.now_s + 12.0f;
        clear_override();
        feel(MOOD_EVT_PAT);
        react(FACE_REACT_HOLA, 0);
        s_peb.tap_pop = 1.0f;
        buddy_ui_pebble_wake(false);
        set_mood(PEBBLE_MOOD_MESSAGE);
        update_whisper_label();
    }
}

void buddy_ui_avatar_set_style(avatar_style_t style)
{
    if ((unsigned)style >= AVATAR_STYLE_COUNT) {
        style = AVATAR_CLASSIC;
    }
    if (s_peb.avatar_style == style && !s_peb.avatar_style_dirty) {
        return;
    }
    s_peb.avatar_style = style;
    s_peb.avatar_style_dirty = true;
    if (s_peb.root) {
        render_pebble();
    }
}

avatar_style_t buddy_ui_avatar_get_style(void)
{
    return s_peb.avatar_style;
}
