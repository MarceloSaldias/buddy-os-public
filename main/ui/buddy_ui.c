#include "buddy_ui.h"
#include "buddy_ui_common.h"
#include "buddy_ui_diag.h"
#include "buddy_ui_pebble.h"
#include "buddy_motion.h"
#include "buddy_standby.h"

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "lvgl.h"
#include "buddy_board.h"
#include "buddy_wifi.h"
#include "buddy_tailscale.h"
#include "buddy_ota.h"
#include "buddy_osvaldo.h"
#include "buddy_ui_inbox.h"
#include "buddy_batlog.h"
#include "buddy_plugin_tutorial.h"
#include "buddy_msg_service.h"
#include "buddy_plugin_messages.h"
#include "fonts/buddy_fonts.h"
#include "sdkconfig.h"

static const char *TAG = "buddy_ui";

#define UI_PEBBLE_DIM_BRI_PCT      10
#define UI_PEBBLE_DESK_DIM_BRI_PCT 30    // asleep but plugged in on a desk, by day
#define UI_PEBBLE_WORK_DIM_BRI_PCT 35
#define UI_SHELL_DIM_BRI_PCT       15
#define UI_SHELL_RETURN_PEBBLE_MS  60000 // auto-return to Pebble after 60 s idle before sleep
#define UI_SHELL_IDLE_DIM_MS       90000
#define UI_NOBODY_HERE_MS          120000 // untouched for this long: an update may install itself
#define UI_PANEL_OFF_DELAY_S       60
#define UI_PANEL_OFF_LOW_BATT_S    30
#define UI_FACE_DOWN_OFF_DELAY_S   5     // panel off soon after falling asleep face down
#define UI_LOW_BATT_PCT            20    // enter low-battery eco cap at <= 20%
#define UI_LOW_BATT_EXIT_PCT       23    // exit hysteresis to avoid flicker
#define UI_LOW_BATT_MAX_BRI_PCT    35    // max brightness while in low-battery eco mode

// Night Mode (00:00–08:00 local time on battery): stops Wi-Fi + Tailscale and enters
// explicit Light Sleep in 4-min chunks (logs batlog, checks USB/clock; touch/IMU wake immediately).
#define UI_NIGHT_START_HOUR        0
#define UI_NIGHT_END_HOUR          8
#define UI_NIGHT_ENTER_DELAY_S     30    // wait in Panel OFF before suspending radio
#define UI_NIGHT_SLEEP_CHUNK_S     240   // < 300 s so /battery keeps one continuous session
#define UI_NVS_NS                  "buddy_ui"

// IMU motion (phase 3). Sensor -> screen frame (x right, y down, z towards the viewer).
// Verified on minivaldo (rc3/rc4): sensor X = screen right, Y = screen up, Z = out of the
// screen (lying screen-up reads az = +1 g), so only Y flips.
#define UI_IMU_SX                  (1.0f)
#define UI_IMU_SY                  (-1.0f)
#define UI_IMU_SZ                  (1.0f)
#define UI_MOTION_PERIOD_MS        48    // ~21 Hz, the low-power accel ODR
#define UI_WOM_VERIFY_MS           1200  // classify this long after a wake-on-motion IRQ
#define UI_WOM_VERIFY_MAX_MS       3000  // cap when extending to let a face-down flip latch

typedef enum {
    UI_SCR_PEBBLE = 0,
    UI_SCR_HUB,
    UI_SCR_T3,
    UI_SCR_NOTIFY,
    UI_SCR_MESSAGES,
    UI_SCR_AVATAR,
    UI_SCR_SYSTEM,
    UI_SCR_WIFI,
    UI_SCR_TAILSCALE,
    UI_SCR_OTA,
    UI_SCR_DIAG,
    UI_SCR_COUNT,
} ui_screen_t;

// ---------------- Optimized Big-Key QWERTY Maps (10 / 9 / 9 / 3) ----------------
// Replaces LVGL's cramped 12-column default layout with smartphone-width keys + popovers.
#define KB_KEY(w)  (LV_BUTTONMATRIX_CTRL_POPOVER | (w))
#define KB_CTRL(w) (LV_BUTTONMATRIX_CTRL_CHECKED | (w))
#define KB_GAP(w)  (LV_BUTTONMATRIX_CTRL_HIDDEN | (w))

static const char *const s_kb_map_lc[] = {
    "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "\n",
    "a", "s", "d", "f", "g", "h", "j", "k", "l", "\n",
    "ABC", "z", "x", "c", "v", "b", "n", "m", LV_SYMBOL_BACKSPACE, "\n",
    " ", "1#", " ", LV_SYMBOL_OK, " ", ""
};
static const lv_buttonmatrix_ctrl_t s_kb_ctrl_lc[] = {
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1),
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1),
    KB_CTRL(2), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_CTRL(2),
    KB_GAP(1), KB_CTRL(2), 4, KB_CTRL(2), KB_GAP(1)
};

static const char *const s_kb_map_uc[] = {
    "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "\n",
    "A", "S", "D", "F", "G", "H", "J", "K", "L", "\n",
    "abc", "Z", "X", "C", "V", "B", "N", "M", LV_SYMBOL_BACKSPACE, "\n",
    " ", "1#", " ", LV_SYMBOL_OK, " ", ""
};
static const lv_buttonmatrix_ctrl_t s_kb_ctrl_uc[] = {
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1),
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1),
    KB_CTRL(2), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_CTRL(2),
    KB_GAP(1), KB_CTRL(2), 4, KB_CTRL(2), KB_GAP(1)
};

static const char *const s_kb_map_sp[] = {
    "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "\n",
    "-", "_", "/", ":", "@", "#", "$", "&", "*", "\n",
    "!", "?", ".", ",", "+", "=", "(", ")", LV_SYMBOL_BACKSPACE, "\n",
    " ", "abc", " ", LV_SYMBOL_OK, " ", ""
};
static const lv_buttonmatrix_ctrl_t s_kb_ctrl_sp[] = {
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1),
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1),
    KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_KEY(1), KB_CTRL(2),
    KB_GAP(1), KB_CTRL(2), 4, KB_CTRL(2), KB_GAP(1)
};

typedef struct {
    int user_brightness;
    bool shell_dimmed;
    bool low_battery;
    volatile bool peb_sleeping;
    volatile buddy_pebble_power_mode_t peb_power_mode;
    SemaphoreHandle_t boost_lock;
    bool anim_boost_active;
    bool telem_cpu_boost;
    volatile bool motion_wake_pending;  // motion classifier confirmed a pick-up while panel off
    volatile bool face_down;            // screen facing the table (classifier latch)
    int64_t sleep_entered_us;
    volatile bool night_mode_enabled;   // NVS "buddy_ui/night_en" (default true)
    volatile bool night_mode_dirty;     // flushed to NVS by telemetry_task
    volatile avatar_style_t avatar_style; // NVS "buddy_ui/avatar_style"
    volatile bool avatar_style_dirty;   // flushed to NVS by telemetry_task
    lv_obj_t *lbl_sys_avatar;
    lv_obj_t *dot_sys_avatar;
    lv_obj_t *avatar_cards[AVATAR_STYLE_COUNT];
    lv_obj_t *avatar_checks[AVATAR_STYLE_COUNT];

    ui_screen_t active_scr;
    ui_screen_t return_scr;
    bool open_t3_new_pending;
    bool auto_return_pebble;
    lv_obj_t *pages[UI_SCR_COUNT];
    lv_timer_t *anim_boost_timer;
    bool ui_ready;

    // Bento Hub (1-tap dashboard)
    lv_obj_t *hub_status_lbl;
    lv_obj_t *hub_t3_card;
    lv_obj_t *hub_t3_dot;
    lv_obj_t *hub_t3_sub;
    lv_obj_t *hub_notify_card;
    lv_obj_t *hub_notify_badge;
    lv_obj_t *hub_notify_badge_lbl;
    lv_obj_t *hub_notify_sub;
    lv_obj_t *hub_osv_dot;
    lv_obj_t *hub_osv_sub;
    lv_obj_t *hub_ctrl_sub;
    lv_obj_t *hub_wifi_dot;
    lv_obj_t *hub_wifi_sub;
    lv_obj_t *hub_ts_dot;
    lv_obj_t *hub_ts_sub;
    lv_obj_t *hub_ota_dot;
    lv_obj_t *hub_ota_sub;
    lv_obj_t *hub_diag_sub;
    bool tutorial_pending;   // starts as soon as the avatar is on screen

    // Messages plugin (Bento Hub card + launch mode)
    lv_obj_t *hub_msg_card;
    lv_obj_t *hub_msg_badge;
    lv_obj_t *hub_msg_badge_lbl;
    lv_obj_t *hub_msg_sub;
    bool msg_start_qr;

    // Wi-Fi page
    lv_obj_t *lbl_wifi_state;
    lv_obj_t *lbl_wifi_detail;
    lv_obj_t *btn_wifi_scan;
    lv_obj_t *lbl_wifi_scan;
    lv_obj_t *wifi_saved_title;
    lv_obj_t *wifi_saved_list;
    lv_obj_t *wifi_near_title;
    lv_obj_t *wifi_list;
    uint32_t last_scan_gen;
    uint32_t last_saved_gen;
    buddy_wifi_state_t last_wifi_state;
    char last_wifi_ssid[33];
    int wifi_forget_armed;   // saved row whose trash was tapped once (-1 = none)
    char wifi_saved_ssids[BUDDY_WIFI_MAX_SAVED][33];
    buddy_wifi_ap_t wifi_scan_aps[BUDDY_WIFI_MAX_SCAN_APS];

    // Wi-Fi Password QWERTY Modal
    lv_obj_t *pw_modal;
    lv_obj_t *lbl_pw_ssid;
    lv_obj_t *ta_pw;
    lv_obj_t *kb_pw;
    lv_obj_t *btn_pw_eye;
    bool pw_hidden;
    char pending_ssid[33];

    // Wi-Fi QR Setup Portal Modal
    lv_obj_t *qr_modal;
    lv_obj_t *wifi_qr;
    lv_obj_t *lbl_qr_step;
    lv_obj_t *lbl_qr_sub;
    char last_wifi_qr[96];
    uint32_t last_portal_submitted_gen;

    // Tailscale page
    lv_obj_t *lbl_ts_state;
    lv_obj_t *lbl_ts_ip;
    lv_obj_t *ts_qr_wrap;
    lv_obj_t *ts_qr;
    lv_obj_t *ts_info_wrap;
    lv_obj_t *lbl_ts_info;
    char last_ts_qr_url[256];

    // T3 Projects scope sub-page & Osvaldo host metrics (shown in Sistema)
    lv_obj_t *t3_scope_page;
    lv_obj_t *lbl_osv_state;
    lv_obj_t *lbl_osv_cpu;
    lv_obj_t *lbl_osv_ram;
    lv_obj_t *lbl_osv_run;
    lv_obj_t *sw_osv_all;
    lv_obj_t *osv_proj_list;
    char osv_proj_ids[BUDDY_OSVALDO_MAX_PROJECTS][64];
    uint32_t last_osv_proj_gen;

    // OTA page
    lv_obj_t *lbl_ota_ver;
    lv_obj_t *lbl_ota_urls;
    lv_obj_t *lbl_ota_msg;
    lv_obj_t *lbl_ota_notes;
    lv_obj_t *bar_ota;
    lv_obj_t *btn_ota_install;

    // Sistema / Control page
    lv_obj_t *sys_status_lbl;
    lv_obj_t *lbl_dev_bri;
    lv_obj_t *bar_dev_bri;
    lv_obj_t *lbl_dev_vol;
    lv_obj_t *bar_dev_vol;
    lv_obj_t *sw_dev_alerts;
    lv_obj_t *sw_dev_voice;
    lv_obj_t *sw_dev_night;
    lv_obj_t *lbl_dev_sys;

    // Global OTA flashing overlay
    lv_obj_t *ota_overlay;
    lv_obj_t *lbl_ov_msg;
    lv_obj_t *lbl_ov_pct;
    lv_obj_t *bar_ov;
} buddy_ui_t;

static EXT_RAM_BSS_ATTR buddy_ui_t s_ui;

// ISR-accessed wake handles/flags kept in internal DRAM
static TaskHandle_t s_telem_task;
static volatile bool s_touch_wake_pending;
static TaskHandle_t s_motion_task;
static volatile bool s_imu_wake_irq;

// Forward declarations
static void navigate_to(ui_screen_t scr);
static void close_pw_modal(void);
static void open_pw_modal(const char *ssid);
static void open_qr_modal(const char *preselected_ssid);
static void close_qr_modal(void);

// ---------------- Motion Engine (60 Hz Boost + Snappy Hardware 0x51 Fade Transitions) ----------------

#define HW_FADE_OUT_MS      45
#define HW_FADE_IN_MS       75
#define HW_FADE_FALLBACK_MS 45

typedef enum {
    HW_FADE_IDLE = 0,
    HW_FADE_OUT,
    HW_FADE_WAIT_FLUSH,
    HW_FADE_IN,
} hw_fade_state_t;

typedef void (*hw_fade_apply_cb_t)(void *ctx);

static struct {
    hw_fade_state_t state;
    uint8_t cur_raw;
    int target_bri_pct;
    hw_fade_apply_cb_t pending_cb;
    void *pending_ctx;
    lv_timer_t *fallback_timer;

    // Zero-alloc payload slots for built-in swap callbacks
    ui_screen_t pending_scr;
    lv_obj_t *pending_from;
    lv_obj_t *pending_to;
    lv_obj_t *pending_modal;
    bool pending_modal_show;
} s_fade;

static uint8_t bri_pct_to_raw(int pct)
{
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    return (uint8_t)(pct * 255 / 100);
}

static void ui_apply_brightness(int pct)
{
    if (pct < 5) pct = 5;
    if (pct > 100) pct = 100;
    s_fade.target_bri_pct = pct;
    if (s_fade.state == HW_FADE_IDLE) {
        s_fade.cur_raw = bri_pct_to_raw(pct);
        buddy_board_set_brightness(pct);
    }
}

static void hw_fade_exec_cb(void *var, int32_t val)
{
    (void)var;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    s_fade.cur_raw = (uint8_t)val;
    buddy_board_set_panel_brightness_raw(s_fade.cur_raw);
}

static void hw_fade_in_done_cb(lv_anim_t *a)
{
    (void)a;
    s_fade.state = HW_FADE_IDLE;
    s_fade.cur_raw = bri_pct_to_raw(s_fade.target_bri_pct);
    buddy_board_set_brightness(s_fade.target_bri_pct);
}

static void hw_fade_start_in(void)
{
    if (s_fade.fallback_timer) {
        lv_timer_pause(s_fade.fallback_timer);
    }
    s_fade.state = HW_FADE_IN;
    uint8_t dst = bri_pct_to_raw(s_fade.target_bri_pct);
    buddy_ui_anim_boost(HW_FADE_IN_MS + 30);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_fade);
    lv_anim_set_values(&a, 0, dst);
    lv_anim_set_duration(&a, HW_FADE_IN_MS);
    // Ease-in on linear 0x51 approximates perceptual gamma rise from AMOLED black
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in);
    lv_anim_set_exec_cb(&a, hw_fade_exec_cb);
    lv_anim_set_completed_cb(&a, hw_fade_in_done_cb);
    lv_anim_start(&a);
}

static void hw_fade_fallback_cb(lv_timer_t *t)
{
    (void)t;
    if (s_fade.fallback_timer) {
        lv_timer_pause(s_fade.fallback_timer);
    }
    if (s_fade.state == HW_FADE_WAIT_FLUSH) {
        hw_fade_start_in();
    }
}

static void hw_fade_refr_ready_cb(lv_event_t *e)
{
    (void)e;
    if (s_fade.state == HW_FADE_WAIT_FLUSH) {
        hw_fade_start_in();
    }
}

static void hw_fade_arm_fallback(void)
{
    if (!s_fade.fallback_timer) {
        s_fade.fallback_timer = lv_timer_create(hw_fade_fallback_cb, HW_FADE_FALLBACK_MS, NULL);
    } else {
        lv_timer_set_period(s_fade.fallback_timer, HW_FADE_FALLBACK_MS);
        lv_timer_reset(s_fade.fallback_timer);
        lv_timer_resume(s_fade.fallback_timer);
    }
}

static void hw_fade_out_done_cb(lv_anim_t *a)
{
    (void)a;
    s_fade.cur_raw = 0;
    buddy_board_set_panel_brightness_raw(0);
    s_fade.state = HW_FADE_WAIT_FLUSH;

    hw_fade_apply_cb_t cb = s_fade.pending_cb;
    void *ctx = s_fade.pending_ctx;
    s_fade.pending_cb = NULL;
    s_fade.pending_ctx = NULL;

    if (cb) {
        cb(ctx);
    }

    buddy_ui_anim_boost(HW_FADE_FALLBACK_MS + HW_FADE_IN_MS + 40);
    hw_fade_arm_fallback();
}

static void hw_fade_cancel_and_restore(void)
{
    lv_anim_delete(&s_fade, NULL);
    if (s_fade.fallback_timer) {
        lv_timer_pause(s_fade.fallback_timer);
    }
    hw_fade_apply_cb_t cb = s_fade.pending_cb;
    void *ctx = s_fade.pending_ctx;
    s_fade.pending_cb = NULL;
    s_fade.pending_ctx = NULL;
    s_fade.state = HW_FADE_IDLE;

    if (cb) {
        cb(ctx);
    }
    s_fade.cur_raw = bri_pct_to_raw(s_fade.target_bri_pct);
    buddy_board_set_brightness(s_fade.target_bri_pct);
}

static void hw_fade_schedule(hw_fade_apply_cb_t cb, void *ctx)
{
    if (!cb) return;
    bool ota_vis = (s_ui.ota_overlay && !lv_obj_is_hidden(s_ui.ota_overlay));
    if (!s_ui.ui_ready || buddy_board_is_display_sleeping() || ota_vis) {
        cb(ctx);
        return;
    }

    if (s_fade.state == HW_FADE_WAIT_FLUSH) {
        // Panel is already dark at 0x51=0; apply directly and wait for this flush.
        cb(ctx);
        hw_fade_arm_fallback();
        return;
    }

    if (s_fade.state == HW_FADE_OUT) {
        // Already dimming out; swap the pending destination seamlessly.
        s_fade.pending_cb = cb;
        s_fade.pending_ctx = ctx;
        return;
    }

    // Idle or reversing mid-fade-in
    lv_anim_delete(&s_fade, NULL);
    if (s_fade.state == HW_FADE_IDLE) {
        s_fade.cur_raw = bri_pct_to_raw(s_fade.target_bri_pct);
    }

    s_fade.pending_cb = cb;
    s_fade.pending_ctx = ctx;

    if (s_fade.cur_raw == 0) {
        hw_fade_out_done_cb(NULL);
        return;
    }

    uint8_t full_raw = bri_pct_to_raw(s_fade.target_bri_pct);
    uint32_t dur = HW_FADE_OUT_MS;
    if (full_raw > 0 && s_fade.cur_raw < full_raw) {
        dur = (uint32_t)s_fade.cur_raw * HW_FADE_OUT_MS / full_raw;
        if (dur < 25) dur = 25;
    }

    s_fade.state = HW_FADE_OUT;
    buddy_ui_anim_boost(dur + HW_FADE_FALLBACK_MS + HW_FADE_IN_MS + 40);

    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, &s_fade);
    lv_anim_set_values(&a, s_fade.cur_raw, 0);
    lv_anim_set_duration(&a, dur);
    // Ease-out from current -> 0 matches perceptual gamma dim-out
    lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
    lv_anim_set_exec_cb(&a, hw_fade_exec_cb);
    lv_anim_set_completed_cb(&a, hw_fade_out_done_cb);
    lv_anim_start(&a);
}

static void ui_set_anim_cpu_boost(bool on)
{
    if (s_ui.boost_lock) {
        xSemaphoreTake(s_ui.boost_lock, portMAX_DELAY);
        s_ui.anim_boost_active = on;
        buddy_board_set_cpu_boost(s_ui.anim_boost_active || s_ui.telem_cpu_boost);
        xSemaphoreGive(s_ui.boost_lock);
    } else {
        s_ui.anim_boost_active = on;
        buddy_board_set_cpu_boost(on || s_ui.telem_cpu_boost);
    }
}

static void ui_set_telem_cpu_boost(bool on)
{
    if (s_ui.boost_lock) {
        xSemaphoreTake(s_ui.boost_lock, portMAX_DELAY);
        s_ui.telem_cpu_boost = on;
        buddy_board_set_cpu_boost(s_ui.anim_boost_active || s_ui.telem_cpu_boost);
        xSemaphoreGive(s_ui.boost_lock);
    } else {
        s_ui.telem_cpu_boost = on;
        buddy_board_set_cpu_boost(s_ui.anim_boost_active || on);
    }
}

static void anim_boost_restore_cb(lv_timer_t *t)
{
    (void)t;
    if (s_ui.anim_boost_timer) {
        lv_timer_pause(s_ui.anim_boost_timer);
    }
    ui_set_anim_cpu_boost(false);
    if (!buddy_ui_diag_is_fps_active()) {
        buddy_ui_set_refresh_period(33);
    }
}

void buddy_ui_anim_boost(uint32_t duration_ms)
{
    ui_set_anim_cpu_boost(true);
    if (!buddy_ui_diag_is_fps_active()) {
        buddy_ui_set_refresh_period(16);
    }
    if (!s_ui.anim_boost_timer) {
        s_ui.anim_boost_timer = lv_timer_create(anim_boost_restore_cb, duration_ms + 60, NULL);
    } else {
        lv_timer_set_period(s_ui.anim_boost_timer, duration_ms + 60);
        lv_timer_reset(s_ui.anim_boost_timer);
        lv_timer_resume(s_ui.anim_boost_timer);
    }
}

static void apply_slide_pages_cb(void *ctx)
{
    (void)ctx;
    lv_obj_t *from_page = s_fade.pending_from;
    lv_obj_t *to_page = s_fade.pending_to;
    if (!to_page) return;

    if (from_page && from_page != to_page) {
        lv_obj_set_hidden(from_page, true);
    }
    lv_obj_set_pos(to_page, 0, 0);
    lv_obj_set_hidden(to_page, false);
    lv_obj_move_foreground(to_page);

    lv_obj_t *body = (lv_obj_get_child_count(to_page) >= 2) ? lv_obj_get_child(to_page, 1) : NULL;
    if (body) {
        lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
    }
}

void buddy_ui_slide_pages(lv_obj_t *from_page, lv_obj_t *to_page, bool forward)
{
    (void)forward;
    if (!to_page || from_page == to_page) return;

    s_fade.pending_from = from_page;
    s_fade.pending_to = to_page;
    hw_fade_schedule(apply_slide_pages_cb, NULL);
}

static void apply_modal_cb(void *ctx)
{
    (void)ctx;
    lv_obj_t *modal = s_fade.pending_modal;
    if (!modal) return;
    if (s_fade.pending_modal_show) {
        if (modal == s_ui.qr_modal && s_ui.pw_modal) {
            lv_obj_set_hidden(s_ui.pw_modal, true);
        } else if (modal == s_ui.pw_modal && s_ui.qr_modal) {
            lv_obj_set_hidden(s_ui.qr_modal, true);
        }
        lv_obj_set_pos(modal, 0, 0);
        lv_obj_set_hidden(modal, false);
        lv_obj_move_foreground(modal);
    } else {
        lv_obj_set_hidden(modal, true);
    }
}

void buddy_ui_modal_show(lv_obj_t *modal)
{
    if (!modal) return;
    s_fade.pending_modal = modal;
    s_fade.pending_modal_show = true;
    hw_fade_schedule(apply_modal_cb, NULL);
}

void buddy_ui_modal_hide(lv_obj_t *modal)
{
    if (!modal || lv_obj_is_hidden(modal)) return;
    s_fade.pending_modal = modal;
    s_fade.pending_modal_show = false;
    hw_fade_schedule(apply_modal_cb, NULL);
}

static void on_indev_pressed_cb(lv_event_t *e)
{
    (void)e;
    buddy_observe_touch();
    // Instant 240 MHz + 60 Hz on finger contact
    buddy_ui_anim_boost(450);
}

// ---------------- Navigation & Power Helpers ----------------

void buddy_ui_notify_telemetry(void)
{
    if (s_telem_task) {
        xTaskNotifyGive(s_telem_task);
    }
}

static int effective_awake_bri(void)
{
    int bri = s_ui.user_brightness;
    if (s_ui.low_battery && bri > UI_LOW_BATT_MAX_BRI_PCT) {
        bri = UI_LOW_BATT_MAX_BRI_PCT;
    }
    return bri;
}

static int capped_bri(int target_pct)
{
    int max_bri = effective_awake_bri();
    return (max_bri < target_pct) ? max_bri : target_pct;
}

static int pebble_dim_pct(void)
{
    return buddy_ui_pebble_on_desk() ? UI_PEBBLE_DESK_DIM_BRI_PCT : UI_PEBBLE_DIM_BRI_PCT;
}

static void ui_reapply_brightness(void)
{
    if (s_ui.active_scr == UI_SCR_PEBBLE) {
        if (s_ui.peb_power_mode == PEBBLE_POWER_SLEEP) {
            ui_apply_brightness(capped_bri(pebble_dim_pct()));
        } else if (s_ui.peb_power_mode == PEBBLE_POWER_WORK_DIM) {
            ui_apply_brightness(capped_bri(UI_PEBBLE_WORK_DIM_BRI_PCT));
        } else {
            ui_apply_brightness(effective_awake_bri());
        }
    } else if (s_ui.shell_dimmed) {
        ui_apply_brightness(capped_bri(UI_SHELL_DIM_BRI_PCT));
    } else {
        ui_apply_brightness(effective_awake_bri());
    }
}

void buddy_ui_set_user_brightness(int percent)
{
    if (percent < 10) percent = 10;
    if (percent > 100) percent = 100;
    s_ui.user_brightness = percent;
    s_ui.shell_dimmed = false;
    s_fade.target_bri_pct = effective_awake_bri();
    hw_fade_cancel_and_restore();
    if (s_ui.lbl_dev_bri) {
        lv_label_set_text_fmt(s_ui.lbl_dev_bri, "%d%%", percent);
    }
    if (s_ui.bar_dev_bri) {
        buddy_ui_anim_boost(160);
        lv_bar_set_value(s_ui.bar_dev_bri, percent, LV_ANIM_ON);
    }
}

static void apply_screen_switch(ui_screen_t scr)
{
    if (scr >= UI_SCR_COUNT) scr = UI_SCR_PEBBLE;
    ui_screen_t prev = s_ui.active_scr;
    s_ui.active_scr = scr;
    bool is_pebble = (scr == UI_SCR_PEBBLE);

    if (s_ui.shell_dimmed) {
        s_ui.shell_dimmed = false;
        buddy_batlog_set_screen_dim(false);
        ui_apply_brightness(effective_awake_bri());
    }

    // Stop Wi-Fi QR portal if navigating away from Wi-Fi
    if (scr != UI_SCR_WIFI && s_ui.qr_modal && !lv_obj_is_hidden(s_ui.qr_modal)) {
        close_qr_modal();
    }
    if (scr != UI_SCR_WIFI && s_ui.pw_modal && !lv_obj_is_hidden(s_ui.pw_modal)) {
        close_pw_modal();
    }

    if (prev == UI_SCR_MESSAGES && scr != UI_SCR_MESSAGES) {
        buddy_plugin_messages_leave();
    }

    for (int i = 1; i < UI_SCR_COUNT; i++) {
        if (!s_ui.pages[i]) continue;
        lv_obj_set_hidden(s_ui.pages[i], (ui_screen_t)i != scr);
        lv_obj_set_pos(s_ui.pages[i], 0, 0);
    }

    if (scr != UI_SCR_PEBBLE) {
        s_ui.tutorial_pending = false;
        buddy_plugin_tutorial_stop();
    }

    if (scr == UI_SCR_PEBBLE) {
        s_ui.return_scr = UI_SCR_PEBBLE;
        buddy_ui_pebble_set_visible(true);
        if (s_ui.ui_ready && prev != UI_SCR_PEBBLE) {
            bool silent = s_ui.auto_return_pebble;
            s_ui.auto_return_pebble = false;
            buddy_ui_pebble_wake(!silent);
            if (!silent) {
                buddy_ui_anim_boost(300);
            }
        }
        if (s_ui.tutorial_pending) {
            s_ui.tutorial_pending = false;
            buddy_plugin_tutorial_start(lv_screen_active());
        }
    } else {
        s_ui.auto_return_pebble = false;
        buddy_ui_pebble_set_visible(false);
        ui_apply_brightness(effective_awake_bri());
        if (scr == UI_SCR_MESSAGES) {
            buddy_plugin_messages_enter(s_ui.msg_start_qr);
            s_ui.msg_start_qr = false;
        } else if (scr != UI_SCR_T3 && scr != UI_SCR_NOTIFY && scr != UI_SCR_DIAG) {
            lv_obj_t *body = (lv_obj_get_child_count(s_ui.pages[scr]) >= 2)
                             ? lv_obj_get_child(s_ui.pages[scr], 1) : NULL;
            if (body) {
                lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
            }
        }
    }

    if (s_ui.t3_scope_page) {
        lv_obj_set_hidden(s_ui.t3_scope_page, true);
    }

    buddy_batlog_set_view(is_pebble ? BUDDY_BATLOG_VIEW_PEBBLE
                                    : (scr == UI_SCR_DIAG ? BUDDY_BATLOG_VIEW_DIAG
                                                          : BUDDY_BATLOG_VIEW_SETTINGS));
    buddy_ui_diag_set_visible(scr == UI_SCR_DIAG);
    buddy_ui_t3_set_visible(scr == UI_SCR_T3);
    buddy_ui_notify_set_visible(scr == UI_SCR_NOTIFY);

    if (scr == UI_SCR_T3 && s_ui.open_t3_new_pending) {
        s_ui.open_t3_new_pending = false;
        buddy_ui_t3_open_new_thread();
    }
    buddy_ui_notify_telemetry();
}

static void apply_screen_switch_cb(void *ctx)
{
    (void)ctx;
    apply_screen_switch(s_fade.pending_scr);
}

static void navigate_to(ui_screen_t scr)
{
    if (scr >= UI_SCR_COUNT) scr = UI_SCR_PEBBLE;
    if (!s_ui.ui_ready) {
        apply_screen_switch(scr);
        return;
    }

    if (s_fade.state == HW_FADE_IDLE && scr == s_ui.active_scr) {
        if (s_ui.shell_dimmed) {
            s_ui.shell_dimmed = false;
            buddy_batlog_set_screen_dim(false);
            ui_apply_brightness(effective_awake_bri());
        }
        return;
    }
    if (s_fade.state == HW_FADE_OUT && s_fade.pending_cb == apply_screen_switch_cb && s_fade.pending_scr == scr) {
        return;
    }

    s_fade.pending_scr = scr;
    hw_fade_schedule(apply_screen_switch_cb, NULL);
}

static void navigate_from(ui_screen_t scr, ui_screen_t ret)
{
    s_ui.return_scr = ret;
    navigate_to(scr);
}

static void on_back_smart(lv_event_t *e)
{
    (void)e;
    ui_screen_t dst = s_ui.return_scr;
    if (dst == s_ui.active_scr || dst >= UI_SCR_COUNT) {
        dst = UI_SCR_HUB;
    }
    if (dst == UI_SCR_HUB || dst == UI_SCR_SYSTEM) {
        s_ui.return_scr = UI_SCR_PEBBLE;
    }
    navigate_to(dst);
}

static void on_back_to_pebble(lv_event_t *e)
{
    (void)e;
    navigate_to(UI_SCR_PEBBLE);
}

static void on_pebble_action(buddy_pebble_action_t action)
{
    s_ui.open_t3_new_pending = false;
    if (action == PEBBLE_ACTION_OPEN_WIFI) {
        navigate_from(UI_SCR_WIFI, UI_SCR_PEBBLE);
        buddy_wifi_status_t wst = {0};
        buddy_wifi_get_status(&wst);
        if (wst.state != BUDDY_WIFI_CONNECTED && !wst.scanning) {
            buddy_wifi_scan_start();
        }
    } else if (action == PEBBLE_ACTION_OPEN_TAILSCALE) {
#if CONFIG_BUDDY_PLUGIN_TAILSCALE
        navigate_from(UI_SCR_TAILSCALE, UI_SCR_PEBBLE);
#else
        navigate_from(UI_SCR_HUB, UI_SCR_PEBBLE);
#endif
    } else if (action == PEBBLE_ACTION_OPEN_T3) {
#if CONFIG_BUDDY_PLUGIN_T3
        navigate_from(UI_SCR_T3, UI_SCR_PEBBLE);
#else
        navigate_from(UI_SCR_HUB, UI_SCR_PEBBLE);
#endif
    } else if (action == PEBBLE_ACTION_OPEN_NOTIFY) {
#if CONFIG_BUDDY_PLUGIN_T3
        navigate_from(UI_SCR_NOTIFY, UI_SCR_PEBBLE);
#elif CONFIG_BUDDY_PLUGIN_MESSAGES
        s_ui.msg_start_qr = false;
        navigate_from(UI_SCR_MESSAGES, UI_SCR_PEBBLE);
#else
        navigate_from(UI_SCR_HUB, UI_SCR_PEBBLE);
#endif
    } else if (action == PEBBLE_ACTION_OPEN_MESSAGES) {
#if CONFIG_BUDDY_PLUGIN_MESSAGES
        s_ui.msg_start_qr = false;
        navigate_from(UI_SCR_MESSAGES, UI_SCR_PEBBLE);
#else
        navigate_from(UI_SCR_HUB, UI_SCR_PEBBLE);
#endif
    } else if (action == PEBBLE_ACTION_OPEN_SYSTEM) {
        navigate_from(UI_SCR_SYSTEM, UI_SCR_PEBBLE);
    } else if (action == PEBBLE_ACTION_OPEN_OTA) {
        navigate_from(UI_SCR_OTA, UI_SCR_PEBBLE);
    } else {
        navigate_from(UI_SCR_HUB, UI_SCR_PEBBLE);
    }
}

static void on_pebble_power_changed(buddy_pebble_power_mode_t mode)
{
    bool was_sleeping = s_ui.peb_sleeping;
    s_ui.peb_power_mode = mode;
    s_ui.peb_sleeping = (mode == PEBBLE_POWER_SLEEP);

    if (mode == PEBBLE_POWER_SLEEP) {
        buddy_batlog_set_screen_dim(true);
        ui_apply_brightness(capped_bri(pebble_dim_pct()));
    } else if (mode == PEBBLE_POWER_WORK_DIM) {
        buddy_batlog_set_screen_dim(false);
        ui_apply_brightness(capped_bri(UI_PEBBLE_WORK_DIM_BRI_PCT));
    } else {
        buddy_batlog_set_screen_dim(false);
        ui_apply_brightness(effective_awake_bri());
    }
    if (s_ui.peb_sleeping != was_sleeping && s_motion_task) {
        xTaskNotifyGive(s_motion_task);
    }
    buddy_ui_notify_telemetry();
}

// ---------------- Bento Hub & Sub-Page Events ----------------

static void on_hub_open_screen(lv_event_t *e)
{
    ui_screen_t dst = (ui_screen_t)(uintptr_t)lv_event_get_user_data(e);
    s_ui.open_t3_new_pending = false;
    navigate_from(dst, s_ui.active_scr);
}

#if CONFIG_BUDDY_PLUGIN_T3
static void on_hub_new_t3_clicked(lv_event_t *e)
{
    (void)e;
    s_ui.open_t3_new_pending = true;
    navigate_from(UI_SCR_T3, UI_SCR_HUB);
}
#endif


#if CONFIG_BUDDY_PLUGIN_TUTORIAL
static void on_hub_open_tutorial(lv_event_t *e)
{
    (void)e;
    s_ui.tutorial_pending = true;
    navigate_to(UI_SCR_PEBBLE);
}
#endif

#if CONFIG_BUDDY_PLUGIN_MESSAGES
static void on_msg_exit(void)
{
    on_back_smart(NULL);
}

static void on_hub_open_messages(lv_event_t *e)
{
    s_ui.msg_start_qr = ((uintptr_t)lv_event_get_user_data(e) != 0);
    navigate_from(UI_SCR_MESSAGES, s_ui.active_scr);
}
#endif

static void on_hub_gesture(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    if (dir == LV_DIR_BOTTOM) {
        navigate_to(UI_SCR_PEBBLE);
    }
}

#if CONFIG_BUDDY_PLUGIN_T3
static void on_t3_scope_open(lv_event_t *e)
{
    (void)e;
    if (s_ui.t3_scope_page) {
        buddy_ui_slide_pages(buddy_ui_t3_get_main_page(), s_ui.t3_scope_page, true);
    }
}

static void on_t3_scope_back(lv_event_t *e)
{
    (void)e;
    if (s_ui.t3_scope_page) {
        buddy_ui_slide_pages(s_ui.t3_scope_page, buddy_ui_t3_get_main_page(), false);
    }
}
#endif

// ---------------- Wi-Fi QWERTY & QR Modals ----------------

static void close_pw_modal(void)
{
    if (!s_ui.pw_modal) return;
    buddy_ui_modal_hide(s_ui.pw_modal);
    lv_textarea_set_text(s_ui.ta_pw, "");
}

static void on_pw_cancel(lv_event_t *e)
{
    (void)e;
    close_pw_modal();
}

static void on_pw_connect(lv_event_t *e)
{
    (void)e;
    const char *pass = lv_textarea_get_text(s_ui.ta_pw);
    buddy_wifi_connect(s_ui.pending_ssid, pass ? pass : "", true);
    close_pw_modal();
}

static void on_pw_kb_event(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_READY) {
        on_pw_connect(e);
    } else if (code == LV_EVENT_CANCEL) {
        close_pw_modal();
    }
}

static void on_pw_eye_clicked(lv_event_t *e)
{
    (void)e;
    s_ui.pw_hidden = !s_ui.pw_hidden;
    lv_textarea_set_password_mode(s_ui.ta_pw, s_ui.pw_hidden);
    lv_obj_t *lbl = lv_obj_get_child(s_ui.btn_pw_eye, 0);
    if (lbl) {
        lv_label_set_text(lbl, s_ui.pw_hidden ? LV_SYMBOL_EYE_CLOSE : LV_SYMBOL_EYE_OPEN);
    }
}

static void on_pw_to_qr_clicked(lv_event_t *e)
{
    (void)e;
    char ssid_copy[33];
    strlcpy(ssid_copy, s_ui.pending_ssid, sizeof(ssid_copy));
    close_pw_modal();
    open_qr_modal(ssid_copy);
}

static void open_pw_modal(const char *ssid)
{
    strlcpy(s_ui.pending_ssid, ssid ? ssid : "", sizeof(s_ui.pending_ssid));
    lv_label_set_text_fmt(s_ui.lbl_pw_ssid, "%s", s_ui.pending_ssid[0] ? s_ui.pending_ssid : "Wi-Fi");
    lv_textarea_set_text(s_ui.ta_pw, "");
    s_ui.pw_hidden = false;
    lv_textarea_set_password_mode(s_ui.ta_pw, false);
    if (s_ui.btn_pw_eye) {
        lv_obj_t *lbl = lv_obj_get_child(s_ui.btn_pw_eye, 0);
        if (lbl) lv_label_set_text(lbl, LV_SYMBOL_EYE_OPEN);
    }
    lv_keyboard_set_mode(s_ui.kb_pw, LV_KEYBOARD_MODE_TEXT_LOWER);
    buddy_ui_modal_show(s_ui.pw_modal);
}

static void open_qr_modal(const char *preselected_ssid)
{
    s_ui.last_wifi_qr[0] = '\0';
    buddy_wifi_portal_status_t pst = {0};
    buddy_wifi_portal_get_status(&pst);
    s_ui.last_portal_submitted_gen = pst.submitted_gen;

    lv_label_set_text(s_ui.lbl_qr_step, "Iniciando portal Wi-Fi...");
    lv_label_set_text(s_ui.lbl_qr_sub, "Red: " CONFIG_BUDDY_AP_SSID);
    lv_obj_set_style_text_color(s_ui.lbl_qr_step, COL_TEXT, 0);

    buddy_ui_modal_show(s_ui.qr_modal);

    buddy_wifi_portal_start(preselected_ssid);
    buddy_ui_notify_telemetry();
}

static void close_qr_modal(void)
{
    if (!s_ui.qr_modal) return;
    buddy_ui_modal_hide(s_ui.qr_modal);
    buddy_wifi_portal_stop();
}

static void on_qr_close_clicked(lv_event_t *e)
{
    (void)e;
    close_qr_modal();
}

static void on_qr_to_kb_clicked(lv_event_t *e)
{
    (void)e;
    char ssid_copy[33];
    strlcpy(ssid_copy, s_ui.pending_ssid, sizeof(ssid_copy));
    close_qr_modal();
    if (ssid_copy[0] != '\0') {
        open_pw_modal(ssid_copy);
    }
}

// ---------------- Wi-Fi / Tailscale / Osvaldo / OTA / Device Callbacks ----------------

static void on_ap_row_clicked(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= BUDDY_WIFI_MAX_SCAN_APS) return;
    const buddy_wifi_ap_t *ap = &s_ui.wifi_scan_aps[idx];
    if (ap->ssid[0] == '\0') return;

    if (ap->saved) {
        buddy_wifi_connect_saved(ap->ssid);
    } else if (ap->secured) {
        open_pw_modal(ap->ssid);
    } else {
        buddy_wifi_connect(ap->ssid, "", true);
    }
}

static void on_wifi_scan_clicked(lv_event_t *e)
{
    (void)e;
    buddy_wifi_scan_start();
}

static void on_wifi_qr_clicked(lv_event_t *e)
{
    (void)e;
    s_ui.pending_ssid[0] = '\0';
    open_qr_modal(NULL);
}

static void on_saved_row_clicked(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= BUDDY_WIFI_MAX_SAVED || s_ui.wifi_saved_ssids[idx][0] == '\0') return;
    buddy_wifi_connect_saved(s_ui.wifi_saved_ssids[idx]);
}

// Two-tap forget: first tap arms the trash button ("Olvidar?"), second tap forgets.
static void on_saved_forget_clicked(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx >= BUDDY_WIFI_MAX_SAVED || s_ui.wifi_saved_ssids[idx][0] == '\0') return;
    lv_obj_t *btn = lv_event_get_target(e);

    if (s_ui.wifi_forget_armed != (int)idx) {
        s_ui.wifi_forget_armed = (int)idx;
        lv_obj_set_width(btn, 128);
        lv_obj_set_style_bg_color(btn, COL_ERR, 0);
        lv_obj_t *lbl = lv_obj_get_child(btn, 0);
        if (lbl) {
            lv_label_set_text(lbl, "Olvidar?");
            lv_obj_set_style_text_color(lbl, COL_BG, 0);
            lv_obj_set_style_text_font(lbl, UI_FONT_SMALL, 0);
        }
        return;
    }
    s_ui.wifi_forget_armed = -1;
    buddy_wifi_forget_network(s_ui.wifi_saved_ssids[idx]);
}

static void rebuild_wifi_saved(const buddy_wifi_status_t *wst)
{
    if (!s_ui.wifi_saved_list) return;
    lv_obj_clean(s_ui.wifi_saved_list);
    s_ui.wifi_forget_armed = -1;
    memset(s_ui.wifi_saved_ssids, 0, sizeof(s_ui.wifi_saved_ssids));

    buddy_wifi_saved_t saved[BUDDY_WIFI_MAX_SAVED];
    size_t cnt = buddy_wifi_get_saved(saved, BUDDY_WIFI_MAX_SAVED);
    lv_obj_set_hidden(s_ui.wifi_saved_title, cnt == 0);
    lv_obj_set_hidden(s_ui.wifi_saved_list, cnt == 0);
    lv_label_set_text_fmt(s_ui.wifi_saved_title, "GUARDADAS  %u/%u", (unsigned)cnt, (unsigned)BUDDY_WIFI_MAX_SAVED);

    for (size_t i = 0; i < cnt; i++) {
        strlcpy(s_ui.wifi_saved_ssids[i], saved[i].ssid, sizeof(s_ui.wifi_saved_ssids[i]));
        bool is_cur = wst && wst->state != BUDDY_WIFI_DISCONNECTED && strcmp(wst->ssid, saved[i].ssid) == 0;
        bool is_conn = is_cur && wst->state == BUDDY_WIFI_CONNECTED;

        lv_obj_t *row = lv_button_create(s_ui.wifi_saved_list);
        lv_obj_set_size(row, LV_PCT(100), 76);
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, COL_SURFACE_HI, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, is_conn ? COL_OK : COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_pad_left(row, 18, 0);
        lv_obj_set_style_pad_right(row, 8, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_add_event_cb(row, on_saved_row_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *lbl = lv_label_create(row);
        lv_label_set_text_fmt(lbl, "%s  %s",
                              is_conn ? LV_SYMBOL_OK : (is_cur ? LV_SYMBOL_REFRESH : LV_SYMBOL_WIFI),
                              saved[i].ssid);
        lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl, 300);
        lv_obj_set_style_text_color(lbl, is_conn ? COL_OK : (is_cur ? COL_WARN : COL_TEXT), 0);
        lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);
        lv_obj_align(lbl, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *trash = buddy_ui_create_action_btn(row, LV_SYMBOL_TRASH, COL_SURFACE_HI, COL_ERR,
                                                     on_saved_forget_clicked, (void *)(uintptr_t)i);
        lv_obj_set_size(trash, 64, 60);
        lv_obj_set_style_pad_hor(trash, 0, 0);
        lv_obj_set_style_radius(trash, 18, 0);
        lv_obj_align(trash, LV_ALIGN_RIGHT_MID, 0, 0);
    }
}

static void rebuild_wifi_list(void)
{
    lv_obj_clean(s_ui.wifi_list);

    size_t cnt = buddy_wifi_get_scan_results(s_ui.wifi_scan_aps, BUDDY_WIFI_MAX_SCAN_APS);
    lv_obj_set_hidden(s_ui.wifi_near_title, cnt == 0);
    if (cnt == 0) {
        lv_obj_t *empty = lv_label_create(s_ui.wifi_list);
        lv_label_set_text(empty, "Toca Buscar o usa QR Setup\npara conectar tu Wi-Fi 2.4 GHz");
        lv_obj_set_style_text_color(empty, COL_MUTED, 0);
        lv_obj_set_style_text_font(empty, UI_FONT_SMALL, 0);
        return;
    }

    for (size_t i = 0; i < cnt; i++) {
        const buddy_wifi_ap_t *ap = &s_ui.wifi_scan_aps[i];
        lv_obj_t *row = lv_button_create(s_ui.wifi_list);
        lv_obj_set_size(row, LV_PCT(100), 76);
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, COL_SURFACE_HI, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_pad_hor(row, 18, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_add_event_cb(row, on_ap_row_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *lbl_ssid = lv_label_create(row);
        lv_label_set_text_fmt(lbl_ssid, "%s  %s",
                              ap->secured ? LV_SYMBOL_SETTINGS : LV_SYMBOL_WIFI,
                              ap->ssid);
        lv_label_set_long_mode(lbl_ssid, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl_ssid, ap->saved ? 252 : 286);
        lv_obj_set_style_text_color(lbl_ssid, COL_TEXT, 0);
        lv_obj_set_style_text_font(lbl_ssid, UI_FONT_BODY, 0);
        lv_obj_align(lbl_ssid, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *lbl_rssi = lv_label_create(row);
        if (ap->saved) {
            lv_label_set_text_fmt(lbl_rssi, LV_SYMBOL_OK " %d dBm", (int)ap->rssi);
        } else {
            lv_label_set_text_fmt(lbl_rssi, "%d dBm", (int)ap->rssi);
        }
        lv_color_t rcol = (ap->rssi >= -60) ? COL_OK : ((ap->rssi >= -75) ? COL_WARN : COL_MUTED);
        lv_obj_set_style_text_color(lbl_rssi, rcol, 0);
        lv_obj_set_style_text_font(lbl_rssi, UI_FONT_SMALL, 0);
        lv_obj_align(lbl_rssi, LV_ALIGN_RIGHT_MID, 0, 0);
    }
}

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
static void on_ts_reconnect_clicked(lv_event_t *e)
{
    (void)e;
    buddy_tailscale_reconnect();
}

static void on_ts_reset_clicked(lv_event_t *e)
{
    (void)e;
    s_ui.last_ts_qr_url[0] = '\0';
    buddy_tailscale_reset_login();
}
#endif

static void on_ota_check_clicked(lv_event_t *e)
{
    (void)e;
    buddy_ota_check_update();
}

static void on_ota_install_clicked(lv_event_t *e)
{
    (void)e;
    buddy_ota_start_pull_update();
}

static void on_dev_bri_step(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    buddy_ui_set_user_brightness(s_ui.user_brightness + delta);
}

static void on_dev_vol_step(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int v = buddy_audio_get_volume() + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    buddy_audio_set_volume(v);
    if (s_ui.lbl_dev_vol) lv_label_set_text_fmt(s_ui.lbl_dev_vol, "%d%%", v);
    if (s_ui.bar_dev_vol) {
        buddy_ui_anim_boost(160);
        lv_bar_set_value(s_ui.bar_dev_vol, v, LV_ANIM_ON);
    }
}

static void on_dev_chime_clicked(lv_event_t *e)
{
    (void)e;
    buddy_audio_play_chime();
}

static void on_dev_alerts_changed(lv_event_t *e)
{
    bool enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    buddy_audio_set_alerts_enabled(enabled);
}

static void on_dev_voice_changed(lv_event_t *e)
{
    bool enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    buddy_audio_set_voice_enabled(enabled);
}

static void on_dev_night_changed(lv_event_t *e)
{
    s_ui.night_mode_enabled = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    s_ui.night_mode_dirty = true;
    buddy_ui_notify_telemetry();
}

static void refresh_avatar_picker_ui(void)
{
    avatar_style_t active = s_ui.avatar_style;
    const avatar_style_spec_t *asp = avatar_style_get_spec(active);
    if (s_ui.lbl_sys_avatar) {
        buddy_ui_set_text_if_changed(s_ui.lbl_sys_avatar, asp->name);
    }
    if (s_ui.dot_sys_avatar) {
        lv_obj_set_style_bg_color(s_ui.dot_sys_avatar, lv_color_hex(asp->eye_top[FACE_PAL_NORMAL]), 0);
    }
    for (int i = 0; i < AVATAR_STYLE_COUNT; i++) {
        bool on = ((avatar_style_t)i == active);
        if (s_ui.avatar_cards[i]) {
            const avatar_style_spec_t *sp = avatar_style_get_spec((avatar_style_t)i);
            lv_obj_set_style_border_color(s_ui.avatar_cards[i],
                                          on ? lv_color_hex(sp->eye_top[FACE_PAL_NORMAL]) : COL_BORDER, 0);
            lv_obj_set_style_border_width(s_ui.avatar_cards[i], on ? 2 : 1, 0);
        }
        if (s_ui.avatar_checks[i]) {
            lv_obj_set_hidden(s_ui.avatar_checks[i], !on);
        }
    }
}

static void on_avatar_style_clicked(lv_event_t *e)
{
    avatar_style_t st = (avatar_style_t)(uintptr_t)lv_event_get_user_data(e);
    if ((unsigned)st >= AVATAR_STYLE_COUNT) return;
    s_ui.avatar_style = st;
    s_ui.avatar_style_dirty = true;
    buddy_ui_avatar_set_style(st);
    refresh_avatar_picker_ui();
    buddy_ui_notify_telemetry();
}

#if CONFIG_BUDDY_PLUGIN_T3
static void on_osv_all_changed(lv_event_t *e)
{
    bool all_p = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
    buddy_osvaldo_set_all_projects(all_p);
}

static void on_osv_proj_clicked(lv_event_t *e)
{
    size_t idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (idx < BUDDY_OSVALDO_MAX_PROJECTS && s_ui.osv_proj_ids[idx][0] != '\0') {
        buddy_osvaldo_toggle_project(s_ui.osv_proj_ids[idx]);
    }
}

static void rebuild_osvaldo_projects(const buddy_osvaldo_status_t *osv)
{
    if (!s_ui.osv_proj_list) return;
    lv_obj_clean(s_ui.osv_proj_list);

    if (!osv || osv->project_count == 0) {
        lv_obj_t *empty = lv_label_create(s_ui.osv_proj_list);
        lv_label_set_text(empty, osv && osv->reachable
                          ? "Sin proyectos T3 en osvaldo"
                          : "Conecta Tailscale para cargar");
        lv_obj_set_style_text_color(empty, COL_MUTED, 0);
        lv_obj_set_style_text_font(empty, UI_FONT_SMALL, 0);
        return;
    }

    for (size_t i = 0; i < osv->project_count && i < BUDDY_OSVALDO_MAX_PROJECTS; i++) {
        strlcpy(s_ui.osv_proj_ids[i], osv->projects[i].id, sizeof(s_ui.osv_proj_ids[i]));

        bool on = osv->all_projects || osv->projects[i].enabled;
        lv_obj_t *row = lv_button_create(s_ui.osv_proj_list);
        lv_obj_set_size(row, LV_PCT(100), 74);
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, COL_SURFACE_HI, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, on ? COL_OK : COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_pad_hor(row, 18, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_add_event_cb(row, on_osv_proj_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)i);

        lv_obj_t *lbl_t = lv_label_create(row);
        lv_label_set_text(lbl_t, osv->projects[i].title);
        lv_label_set_long_mode(lbl_t, LV_LABEL_LONG_DOT);
        lv_obj_set_width(lbl_t, 300);
        lv_obj_set_style_text_color(lbl_t, on ? COL_TEXT : COL_MUTED, 0);
        lv_obj_set_style_text_font(lbl_t, UI_FONT_BODY, 0);
        lv_obj_align(lbl_t, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *lbl_s = lv_label_create(row);
        lv_label_set_text(lbl_s, on ? "ON" : "OFF");
        lv_obj_set_style_text_color(lbl_s, on ? COL_OK : COL_DIM, 0);
        lv_obj_set_style_text_font(lbl_s, UI_FONT_SMALL, 0);
        lv_obj_align(lbl_s, LV_ALIGN_RIGHT_MID, 0, 0);
    }
}
#endif

// ---------------- Build Views ----------------

static lv_obj_t *create_hub_dot(lv_obj_t *parent, lv_color_t col)
{
    lv_obj_t *d = lv_obj_create(parent);
    lv_obj_set_size(d, 10, 10);
    lv_obj_set_style_radius(d, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(d, col, 0);
    lv_obj_set_style_bg_opa(d, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(d, 0, 0);
    lv_obj_set_style_pad_all(d, 0, 0);
    lv_obj_set_clickable(d, false);
    return d;
}

static lv_obj_t *create_bento_tile(lv_obj_t *parent, const char *icon, const char *title,
                                   ui_screen_t target, lv_obj_t **out_dot, lv_obj_t **out_sub)
{
    lv_obj_t *tile = lv_button_create(parent);
    lv_obj_set_flex_grow(tile, 1);
    lv_obj_set_height(tile, LV_PCT(100));
    lv_obj_set_style_bg_color(tile, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(tile, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(tile, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(tile, COL_BORDER, 0);
    lv_obj_set_style_border_width(tile, 1, 0);
    lv_obj_set_style_shadow_width(tile, 0, 0);
    lv_obj_set_style_radius(tile, 22, 0);
    lv_obj_set_style_pad_hor(tile, 16, 0);
    lv_obj_set_style_pad_ver(tile, 12, 0);
    lv_obj_set_scrollable(tile, false);
    lv_obj_add_event_cb(tile, on_hub_open_screen, LV_EVENT_CLICKED, (void *)(uintptr_t)target);

    lv_obj_t *hdr = lv_obj_create(tile);
    lv_obj_set_size(hdr, LV_PCT(100), 30);
    lv_obj_align(hdr, LV_ALIGN_TOP_LEFT, 0, 0);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_set_scrollable(hdr, false);
    lv_obj_set_clickable(hdr, false);

    if (icon && icon[0]) {
        lv_obj_t *ic = lv_label_create(hdr);
        lv_label_set_text(ic, icon);
        lv_obj_set_style_text_color(ic, COL_ACCENT, 0);
        lv_obj_set_style_text_font(ic, UI_FONT_BODY, 0);
        lv_obj_align(ic, LV_ALIGN_LEFT_MID, 0, 0);
    }

    lv_obj_t *t = lv_label_create(hdr);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, COL_TEXT, 0);
    lv_obj_set_style_text_font(t, UI_FONT_BODY, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, (icon && icon[0]) ? 28 : 0, 0);

    if (out_dot) {
        lv_obj_t *dot = create_hub_dot(hdr, COL_DIM);
        lv_obj_align(dot, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_hidden(dot, true);
        *out_dot = dot;
    }

    lv_obj_t *sub = lv_label_create(tile);
    lv_label_set_text(sub, "--");
    lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(sub, LV_PCT(100));
    lv_obj_set_style_text_color(sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(sub, UI_FONT_SMALL, 0);
    lv_obj_align(sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    if (out_sub) *out_sub = sub;
    return tile;
}

static void build_bento_hub(lv_obj_t *page)
{
    lv_obj_t *bar = NULL;
    const char *hub_title =
#if CONFIG_BUDDY_PLUGIN_T3
        "BuddyOS";
#else
        CONFIG_BUDDY_DEVICE_NAME;
#endif
    lv_obj_t *body = buddy_ui_create_page_shell(page, hub_title, on_back_to_pebble, NULL, &bar);
    lv_obj_add_event_cb(page, on_hub_gesture, LV_EVENT_GESTURE, NULL);

    if (bar) {
        // Turn top-left Back icon into Home icon to signal return to Pebble
        lv_obj_t *btn_home = lv_obj_get_child(bar, 0);
        if (btn_home && lv_obj_get_child_count(btn_home) > 0) {
            lv_label_set_text(lv_obj_get_child(btn_home, 0), LV_SYMBOL_HOME);
        }
        s_ui.hub_status_lbl = lv_label_create(bar);
        lv_label_set_text(s_ui.hub_status_lbl, "");
        lv_obj_set_style_text_color(s_ui.hub_status_lbl, COL_OK, 0);
        lv_obj_set_style_text_font(s_ui.hub_status_lbl, UI_FONT_SMALL, 0);
        lv_obj_align(s_ui.hub_status_lbl, LV_ALIGN_RIGHT_MID, 0, 0);
    }

#if CONFIG_BUDDY_PLUGIN_T3
    // Row 1 (Hero): T3 Code card + direct "+ Voz" new thread launcher (sibling buttons, zero overlap)
    lv_obj_t *t3_row = lv_obj_create(body);
    lv_obj_set_size(t3_row, LV_PCT(100), 104);
    lv_obj_set_style_bg_opa(t3_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(t3_row, 0, 0);
    lv_obj_set_style_pad_all(t3_row, 0, 0);
    lv_obj_set_flex_flow(t3_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(t3_row, 10, 0);
    lv_obj_set_scrollable(t3_row, false);

    s_ui.hub_t3_card = lv_button_create(t3_row);
    lv_obj_set_flex_grow(s_ui.hub_t3_card, 1);
    lv_obj_set_height(s_ui.hub_t3_card, LV_PCT(100));
    lv_obj_set_style_bg_color(s_ui.hub_t3_card, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_ui.hub_t3_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ui.hub_t3_card, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(s_ui.hub_t3_card, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_ui.hub_t3_card, 1, 0);
    lv_obj_set_style_shadow_width(s_ui.hub_t3_card, 0, 0);
    lv_obj_set_style_radius(s_ui.hub_t3_card, 22, 0);
    lv_obj_set_style_pad_hor(s_ui.hub_t3_card, 18, 0);
    lv_obj_set_style_pad_ver(s_ui.hub_t3_card, 14, 0);
    lv_obj_set_scrollable(s_ui.hub_t3_card, false);
    lv_obj_add_event_cb(s_ui.hub_t3_card, on_hub_open_screen, LV_EVENT_CLICKED, (void *)(uintptr_t)UI_SCR_T3);

    s_ui.hub_t3_dot = create_hub_dot(s_ui.hub_t3_card, COL_DIM);
    lv_obj_align(s_ui.hub_t3_dot, LV_ALIGN_TOP_LEFT, 0, 10);

    lv_obj_t *t3_t = lv_label_create(s_ui.hub_t3_card);
    lv_label_set_text(t3_t, "T3 Code");
    lv_obj_set_style_text_color(t3_t, COL_TEXT, 0);
    lv_obj_set_style_text_font(t3_t, UI_FONT_TITLE, 0);
    lv_obj_align(t3_t, LV_ALIGN_TOP_LEFT, 20, 0);

    s_ui.hub_t3_sub = lv_label_create(s_ui.hub_t3_card);
    lv_label_set_text(s_ui.hub_t3_sub, "Conectando...");
    lv_label_set_long_mode(s_ui.hub_t3_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ui.hub_t3_sub, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.hub_t3_sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.hub_t3_sub, UI_FONT_SMALL, 0);
    lv_obj_align(s_ui.hub_t3_sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    // Direct 1-tap "+ Voz" new thread launcher
    lv_obj_t *btn_voz = lv_button_create(t3_row);
    lv_obj_set_size(btn_voz, 112, LV_PCT(100));
    lv_obj_set_style_bg_color(btn_voz, COL_ACCENT, 0);
    lv_obj_set_style_bg_opa(btn_voz, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn_voz, COL_ACCENT_SOFT, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn_voz, 0, 0);
    lv_obj_set_style_shadow_width(btn_voz, 0, 0);
    lv_obj_set_style_radius(btn_voz, 22, 0);
    lv_obj_set_flex_flow(btn_voz, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(btn_voz, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(btn_voz, 4, 0);
    lv_obj_set_scrollable(btn_voz, false);
    lv_obj_add_event_cb(btn_voz, on_hub_new_t3_clicked, LV_EVENT_CLICKED, NULL);

    lv_obj_t *v_ic = lv_label_create(btn_voz);
    lv_label_set_text(v_ic, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_color(v_ic, COL_BG, 0);
    lv_obj_set_style_text_font(v_ic, UI_FONT_HEADING, 0);

    lv_obj_t *v_lb = lv_label_create(btn_voz);
    lv_label_set_text(v_lb, "+ Voz");
    lv_obj_set_style_text_color(v_lb, COL_BG, 0);
    lv_obj_set_style_text_font(v_lb, UI_FONT_SMALL, 0);

    // Row 2: Avisos (dedicated notifications) + Osvaldo (host health & controls)
    lv_obj_t *row2 = lv_obj_create(body);
    lv_obj_set_size(row2, LV_PCT(100), 104);
    lv_obj_set_style_bg_opa(row2, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row2, 0, 0);
    lv_obj_set_style_pad_all(row2, 0, 0);
    lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row2, 10, 0);
    lv_obj_set_scrollable(row2, false);

    // Avisos tile with live count badge
    s_ui.hub_notify_card = lv_button_create(row2);
    lv_obj_set_flex_grow(s_ui.hub_notify_card, 1);
    lv_obj_set_height(s_ui.hub_notify_card, LV_PCT(100));
    lv_obj_set_style_bg_color(s_ui.hub_notify_card, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_ui.hub_notify_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ui.hub_notify_card, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(s_ui.hub_notify_card, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_ui.hub_notify_card, 1, 0);
    lv_obj_set_style_shadow_width(s_ui.hub_notify_card, 0, 0);
    lv_obj_set_style_radius(s_ui.hub_notify_card, 22, 0);
    lv_obj_set_style_pad_hor(s_ui.hub_notify_card, 16, 0);
    lv_obj_set_style_pad_ver(s_ui.hub_notify_card, 14, 0);
    lv_obj_set_scrollable(s_ui.hub_notify_card, false);
    lv_obj_add_event_cb(s_ui.hub_notify_card, on_hub_open_screen, LV_EVENT_CLICKED, (void *)(uintptr_t)UI_SCR_NOTIFY);

    lv_obj_t *n_t = lv_label_create(s_ui.hub_notify_card);
    lv_label_set_text(n_t, LV_SYMBOL_BELL "  Avisos");
    lv_obj_set_style_text_color(n_t, COL_TEXT, 0);
    lv_obj_set_style_text_font(n_t, UI_FONT_BODY, 0);
    lv_obj_align(n_t, LV_ALIGN_TOP_LEFT, 0, 0);

    s_ui.hub_notify_badge = lv_obj_create(s_ui.hub_notify_card);
    lv_obj_set_size(s_ui.hub_notify_badge, LV_SIZE_CONTENT, 26);
    lv_obj_set_style_min_width(s_ui.hub_notify_badge, 26, 0);
    lv_obj_align(s_ui.hub_notify_badge, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_radius(s_ui.hub_notify_badge, 13, 0);
    lv_obj_set_style_bg_color(s_ui.hub_notify_badge, COL_ERR, 0);
    lv_obj_set_style_bg_opa(s_ui.hub_notify_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.hub_notify_badge, 0, 0);
    lv_obj_set_style_pad_hor(s_ui.hub_notify_badge, 8, 0);
    lv_obj_set_style_pad_ver(s_ui.hub_notify_badge, 0, 0);
    lv_obj_set_scrollable(s_ui.hub_notify_badge, false);
    lv_obj_set_clickable(s_ui.hub_notify_badge, false);
    lv_obj_set_hidden(s_ui.hub_notify_badge, true);

    s_ui.hub_notify_badge_lbl = lv_label_create(s_ui.hub_notify_badge);
    lv_label_set_text(s_ui.hub_notify_badge_lbl, "0");
    lv_obj_set_style_text_color(s_ui.hub_notify_badge_lbl, COL_BG, 0);
    lv_obj_set_style_text_font(s_ui.hub_notify_badge_lbl, UI_FONT_CAPTION, 0);
    lv_obj_center(s_ui.hub_notify_badge_lbl);

    s_ui.hub_notify_sub = lv_label_create(s_ui.hub_notify_card);
    lv_label_set_text(s_ui.hub_notify_sub, "Sin avisos");
    lv_label_set_long_mode(s_ui.hub_notify_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ui.hub_notify_sub, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.hub_notify_sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.hub_notify_sub, UI_FONT_SMALL, 0);
    lv_obj_align(s_ui.hub_notify_sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    // Osvaldo host tile -> Sistema
    create_bento_tile(row2, LV_SYMBOL_CHARGE, "Osvaldo", UI_SCR_SYSTEM, &s_ui.hub_osv_dot, &s_ui.hub_osv_sub);
#endif


#if CONFIG_BUDDY_PLUGIN_TUTORIAL
    lv_obj_t *tut_row = lv_obj_create(body);
    lv_obj_remove_style_all(tut_row);
    lv_obj_set_size(tut_row, LV_PCT(100), 86);
    lv_obj_set_flex_flow(tut_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_scrollable(tut_row, false);
    lv_obj_t *btn_tut = lv_button_create(tut_row);
    lv_obj_set_flex_grow(btn_tut, 1);
    lv_obj_set_height(btn_tut, LV_PCT(100));
    lv_obj_set_style_bg_color(btn_tut, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(btn_tut, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn_tut, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn_tut, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn_tut, 1, 0);
    lv_obj_set_style_shadow_width(btn_tut, 0, 0);
    lv_obj_set_style_radius(btn_tut, 22, 0);
    lv_obj_set_style_pad_hor(btn_tut, 16, 0);
    lv_obj_set_style_pad_ver(btn_tut, 12, 0);
    lv_obj_set_scrollable(btn_tut, false);
    lv_obj_add_event_cb(btn_tut, on_hub_open_tutorial, LV_EVENT_CLICKED, NULL);

    lv_obj_t *tu_t = lv_label_create(btn_tut);
    lv_label_set_text(tu_t, "Cómo usarme");
    lv_obj_set_style_text_color(tu_t, COL_TEXT, 0);
    lv_obj_set_style_text_font(tu_t, UI_FONT_ES_BODY, 0);
    lv_obj_align(tu_t, LV_ALIGN_TOP_LEFT, 0, 0);

    lv_obj_t *tu_s = lv_label_create(btn_tut);
    lv_label_set_text(tu_s, "Tutorial");
    lv_obj_set_style_text_color(tu_s, COL_MUTED, 0);
    lv_obj_set_style_text_font(tu_s, UI_FONT_SMALL, 0);
    lv_obj_align(tu_s, LV_ALIGN_BOTTOM_LEFT, 0, 0);
#endif

#if CONFIG_BUDDY_PLUGIN_MESSAGES
    // Mensajes card + direct "QR" phone-link launcher (both companion and minivaldo)
    lv_obj_t *msg_row = lv_obj_create(body);
    lv_obj_set_size(msg_row, LV_PCT(100), 104);
    lv_obj_set_style_bg_opa(msg_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(msg_row, 0, 0);
    lv_obj_set_style_pad_all(msg_row, 0, 0);
    lv_obj_set_flex_flow(msg_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(msg_row, 10, 0);
    lv_obj_set_scrollable(msg_row, false);

    s_ui.hub_msg_card = lv_button_create(msg_row);
    lv_obj_set_flex_grow(s_ui.hub_msg_card, 1);
    lv_obj_set_height(s_ui.hub_msg_card, LV_PCT(100));
    lv_obj_set_style_bg_color(s_ui.hub_msg_card, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_ui.hub_msg_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ui.hub_msg_card, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(s_ui.hub_msg_card, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_ui.hub_msg_card, 1, 0);
    lv_obj_set_style_shadow_width(s_ui.hub_msg_card, 0, 0);
    lv_obj_set_style_radius(s_ui.hub_msg_card, 22, 0);
    lv_obj_set_style_pad_hor(s_ui.hub_msg_card, 18, 0);
    lv_obj_set_style_pad_ver(s_ui.hub_msg_card, 14, 0);
    lv_obj_set_scrollable(s_ui.hub_msg_card, false);
    lv_obj_add_event_cb(s_ui.hub_msg_card, on_hub_open_messages, LV_EVENT_CLICKED, (void *)0);

    lv_obj_t *mt = lv_label_create(s_ui.hub_msg_card);
    lv_label_set_text(mt, "\xE2\x99\xA5  Mensajes");
    lv_obj_set_style_text_color(mt, lv_color_hex(0xF28B9C), 0);
    lv_obj_set_style_text_font(mt, UI_FONT_ES_TITLE, 0);
    lv_obj_align(mt, LV_ALIGN_TOP_LEFT, 0, 0);

    s_ui.hub_msg_badge = lv_obj_create(s_ui.hub_msg_card);
    lv_obj_set_size(s_ui.hub_msg_badge, LV_SIZE_CONTENT, 26);
    lv_obj_set_style_min_width(s_ui.hub_msg_badge, 26, 0);
    lv_obj_align(s_ui.hub_msg_badge, LV_ALIGN_TOP_RIGHT, 0, 0);
    lv_obj_set_style_radius(s_ui.hub_msg_badge, 13, 0);
    lv_obj_set_style_bg_color(s_ui.hub_msg_badge, lv_color_hex(0xF28B9C), 0);
    lv_obj_set_style_bg_opa(s_ui.hub_msg_badge, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.hub_msg_badge, 0, 0);
    lv_obj_set_style_pad_hor(s_ui.hub_msg_badge, 8, 0);
    lv_obj_set_style_pad_ver(s_ui.hub_msg_badge, 0, 0);
    lv_obj_set_scrollable(s_ui.hub_msg_badge, false);
    lv_obj_set_clickable(s_ui.hub_msg_badge, false);
    lv_obj_set_hidden(s_ui.hub_msg_badge, true);

    s_ui.hub_msg_badge_lbl = lv_label_create(s_ui.hub_msg_badge);
    lv_label_set_text(s_ui.hub_msg_badge_lbl, "0");
    lv_obj_set_style_text_color(s_ui.hub_msg_badge_lbl, COL_BG, 0);
    lv_obj_set_style_text_font(s_ui.hub_msg_badge_lbl, UI_FONT_CAPTION, 0);
    lv_obj_center(s_ui.hub_msg_badge_lbl);

    s_ui.hub_msg_sub = lv_label_create(s_ui.hub_msg_card);
    lv_label_set_text(s_ui.hub_msg_sub, "Conectando...");
    lv_label_set_long_mode(s_ui.hub_msg_sub, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ui.hub_msg_sub, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.hub_msg_sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.hub_msg_sub, UI_FONT_ES_SMALL, 0);
    lv_obj_align(s_ui.hub_msg_sub, LV_ALIGN_BOTTOM_LEFT, 0, 0);

    lv_obj_t *btn_mqr = lv_button_create(msg_row);
    lv_obj_set_size(btn_mqr, 108, LV_PCT(100));
    lv_obj_set_style_bg_color(btn_mqr, COL_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(btn_mqr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn_mqr, COL_BORDER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn_mqr, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn_mqr, 1, 0);
    lv_obj_set_style_shadow_width(btn_mqr, 0, 0);
    lv_obj_set_style_radius(btn_mqr, 22, 0);
    lv_obj_set_flex_flow(btn_mqr, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(btn_mqr, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(btn_mqr, 4, 0);
    lv_obj_set_scrollable(btn_mqr, false);
    lv_obj_add_event_cb(btn_mqr, on_hub_open_messages, LV_EVENT_CLICKED, (void *)1);

    lv_obj_t *qic = lv_label_create(btn_mqr);
    lv_label_set_text(qic, "QR");
    lv_obj_set_style_text_color(qic, COL_WARN, 0);
    lv_obj_set_style_text_font(qic, UI_FONT_HEADING, 0);

    lv_obj_t *qlb = lv_label_create(btn_mqr);
    lv_label_set_text(qlb, "Enviar");
    lv_obj_set_style_text_color(qlb, COL_MUTED, 0);
    lv_obj_set_style_text_font(qlb, UI_FONT_SMALL, 0);
#endif

    // Section caption: SISTEMA
    lv_obj_t *sys_cap = lv_label_create(body);
    lv_label_set_text(sys_cap, "SISTEMA");
    lv_obj_set_style_text_color(sys_cap, COL_MUTED, 0);
    lv_obj_set_style_text_font(sys_cap, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_letter_space(sys_cap, 1, 0);
    lv_obj_set_style_pad_left(sys_cap, 8, 0);

    // Row 3: Control + Wi-Fi
    lv_obj_t *row3 = lv_obj_create(body);
    lv_obj_set_size(row3, LV_PCT(100), 86);
    lv_obj_set_style_bg_opa(row3, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row3, 0, 0);
    lv_obj_set_style_pad_all(row3, 0, 0);
    lv_obj_set_flex_flow(row3, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row3, 10, 0);
    lv_obj_set_scrollable(row3, false);

    create_bento_tile(row3, LV_SYMBOL_SETTINGS, "Control", UI_SCR_SYSTEM, NULL, &s_ui.hub_ctrl_sub);
    create_bento_tile(row3, LV_SYMBOL_WIFI, "Wi-Fi", UI_SCR_WIFI, &s_ui.hub_wifi_dot, &s_ui.hub_wifi_sub);

    // Row 4: Tailscale + OTA (or OTA + Diagnostico when Tailscale plugin is off)
    lv_obj_t *row4 = lv_obj_create(body);
    lv_obj_set_size(row4, LV_PCT(100), 86);
    lv_obj_set_style_bg_opa(row4, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row4, 0, 0);
    lv_obj_set_style_pad_all(row4, 0, 0);
    lv_obj_set_flex_flow(row4, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row4, 10, 0);
    lv_obj_set_scrollable(row4, false);

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
    create_bento_tile(row4, LV_SYMBOL_LOOP, "VPN", UI_SCR_TAILSCALE, &s_ui.hub_ts_dot, &s_ui.hub_ts_sub);
    create_bento_tile(row4, LV_SYMBOL_DOWNLOAD, "OTA", UI_SCR_OTA, &s_ui.hub_ota_dot, &s_ui.hub_ota_sub);

    // Row 5: Diagnostico full-width slim tile
    lv_obj_t *diag_btn = lv_button_create(body);
    lv_obj_set_size(diag_btn, LV_PCT(100), 74);
    lv_obj_set_style_bg_color(diag_btn, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(diag_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(diag_btn, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(diag_btn, COL_BORDER, 0);
    lv_obj_set_style_border_width(diag_btn, 1, 0);
    lv_obj_set_style_shadow_width(diag_btn, 0, 0);
    lv_obj_set_style_radius(diag_btn, 22, 0);
    lv_obj_set_style_pad_hor(diag_btn, 18, 0);
    lv_obj_add_event_cb(diag_btn, on_hub_open_screen, LV_EVENT_CLICKED, (void *)(uintptr_t)UI_SCR_DIAG);

    lv_obj_t *dl = lv_label_create(diag_btn);
    lv_label_set_text(dl, LV_SYMBOL_BATTERY_FULL "  Diagnostico");
    lv_obj_set_style_text_color(dl, COL_TEXT, 0);
    lv_obj_set_style_text_font(dl, UI_FONT_BODY, 0);
    lv_obj_align(dl, LV_ALIGN_LEFT_MID, 0, 0);

    s_ui.hub_diag_sub = lv_label_create(diag_btn);
    lv_label_set_text(s_ui.hub_diag_sub, "Sensores");
    lv_obj_set_style_text_color(s_ui.hub_diag_sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.hub_diag_sub, UI_FONT_SMALL, 0);
    lv_obj_align(s_ui.hub_diag_sub, LV_ALIGN_RIGHT_MID, 0, 0);
#else
    create_bento_tile(row4, LV_SYMBOL_DOWNLOAD, "OTA", UI_SCR_OTA, &s_ui.hub_ota_dot, &s_ui.hub_ota_sub);
    create_bento_tile(row4, LV_SYMBOL_BATTERY_FULL, "Diag", UI_SCR_DIAG, NULL, &s_ui.hub_diag_sub);
#endif
}

static void build_wifi_page(lv_obj_t *page)
{
    lv_obj_t *body = buddy_ui_create_page_shell(page, "Wi-Fi", on_back_smart, NULL, NULL);

    // Status card
    lv_obj_t *top = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(top, 6, 0);

    s_ui.lbl_wifi_state = lv_label_create(top);
    lv_label_set_text(s_ui.lbl_wifi_state, "Desconectado");
    lv_label_set_long_mode(s_ui.lbl_wifi_state, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ui.lbl_wifi_state, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.lbl_wifi_state, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_wifi_state, UI_FONT_TITLE, 0);

    s_ui.lbl_wifi_detail = lv_label_create(top);
    lv_label_set_text(s_ui.lbl_wifi_detail, "Toca Buscar o usa QR Setup");
    lv_label_set_long_mode(s_ui.lbl_wifi_detail, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ui.lbl_wifi_detail, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.lbl_wifi_detail, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_wifi_detail, UI_FONT_SMALL, 0);

    // Giant action buttons row (Buscar + QR Setup)
    lv_obj_t *act = lv_obj_create(body);
    lv_obj_set_size(act, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(act, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(act, 0, 0);
    lv_obj_set_style_pad_all(act, 0, 0);
    lv_obj_set_flex_flow(act, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(act, 12, 0);
    lv_obj_set_scrollable(act, false);

    s_ui.btn_wifi_scan = buddy_ui_create_action_btn(act, LV_SYMBOL_REFRESH " Buscar",
                                                    COL_ACCENT, COL_BG, on_wifi_scan_clicked, NULL);
    lv_obj_set_flex_grow(s_ui.btn_wifi_scan, 1);
    lv_obj_set_height(s_ui.btn_wifi_scan, LV_PCT(100));
    s_ui.lbl_wifi_scan = lv_obj_get_child(s_ui.btn_wifi_scan, 0);

    lv_obj_t *btn_qr = buddy_ui_create_action_btn(act, "QR Setup",
                                                  COL_SURFACE_HI, COL_OK, on_wifi_qr_clicked, NULL);
    lv_obj_set_flex_grow(btn_qr, 1);
    lv_obj_set_height(btn_qr, LV_PCT(100));
    lv_obj_set_style_border_color(btn_qr, COL_OK, 0);
    lv_obj_set_style_border_width(btn_qr, 1, 0);

    // Saved networks (auto-connect picks the strongest visible one)
    s_ui.wifi_saved_title = lv_label_create(body);
    lv_obj_set_style_text_color(s_ui.wifi_saved_title, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.wifi_saved_title, UI_FONT_CAPTION, 0);
    lv_obj_set_style_pad_left(s_ui.wifi_saved_title, 8, 0);

    s_ui.wifi_saved_list = lv_obj_create(body);
    lv_obj_set_size(s_ui.wifi_saved_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ui.wifi_saved_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ui.wifi_saved_list, 0, 0);
    lv_obj_set_style_pad_all(s_ui.wifi_saved_list, 0, 0);
    lv_obj_set_flex_flow(s_ui.wifi_saved_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ui.wifi_saved_list, 10, 0);
    lv_obj_set_scrollable(s_ui.wifi_saved_list, false);

    s_ui.wifi_near_title = lv_label_create(body);
    lv_label_set_text(s_ui.wifi_near_title, "CERCANAS");
    lv_obj_set_style_text_color(s_ui.wifi_near_title, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.wifi_near_title, UI_FONT_CAPTION, 0);
    lv_obj_set_style_pad_left(s_ui.wifi_near_title, 8, 0);

    // Network list container (grows vertically inside scrollable body)
    s_ui.wifi_list = lv_obj_create(body);
    lv_obj_set_size(s_ui.wifi_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ui.wifi_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ui.wifi_list, 0, 0);
    lv_obj_set_style_pad_all(s_ui.wifi_list, 0, 0);
    lv_obj_set_flex_flow(s_ui.wifi_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ui.wifi_list, 10, 0);
    lv_obj_set_scrollable(s_ui.wifi_list, false);

    buddy_wifi_status_t wst = {0};
    buddy_wifi_get_status(&wst);
    s_ui.last_saved_gen = wst.saved_gen;
    s_ui.last_wifi_state = wst.state;
    strlcpy(s_ui.last_wifi_ssid, wst.ssid, sizeof(s_ui.last_wifi_ssid));
    rebuild_wifi_saved(&wst);
    rebuild_wifi_list();
}

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
static void build_tailscale_page(lv_obj_t *page)
{
    lv_obj_t *body = buddy_ui_create_page_shell(page, "Tailscale", on_back_smart, NULL, NULL);

    lv_obj_t *top = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(top, 6, 0);

    s_ui.lbl_ts_state = lv_label_create(top);
    lv_label_set_text(s_ui.lbl_ts_state, "Esperando Wi-Fi...");
    lv_obj_set_style_text_color(s_ui.lbl_ts_state, COL_WARN, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ts_state, UI_FONT_TITLE, 0);

    s_ui.lbl_ts_ip = lv_label_create(top);
    lv_label_set_text(s_ui.lbl_ts_ip, "VPN IP: --");
    lv_obj_set_style_text_color(s_ui.lbl_ts_ip, COL_ACCENT_SOFT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ts_ip, UI_FONT_SMALL, 0);

    // Big QR Login card (shown when NEEDS_LOGIN)
    s_ui.ts_qr_wrap = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(s_ui.ts_qr_wrap, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_ui.ts_qr_wrap, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_ui.ts_qr_wrap, 12, 0);
    lv_obj_set_hidden(s_ui.ts_qr_wrap, true);

    lv_obj_t *qr_bg = lv_obj_create(s_ui.ts_qr_wrap);
    lv_obj_set_size(qr_bg, 224, 224);
    lv_obj_set_style_bg_color(qr_bg, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(qr_bg, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(qr_bg, 0, 0);
    lv_obj_set_style_radius(qr_bg, 16, 0);
    lv_obj_set_style_pad_all(qr_bg, 0, 0);
    lv_obj_set_scrollable(qr_bg, false);

    s_ui.ts_qr = lv_qrcode_create(qr_bg);
    lv_qrcode_set_size(s_ui.ts_qr, 204);
    lv_qrcode_set_dark_color(s_ui.ts_qr, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(s_ui.ts_qr, lv_color_hex(0xFFFFFF));
    lv_obj_center(s_ui.ts_qr);

    lv_obj_t *qr_hint = lv_label_create(s_ui.ts_qr_wrap);
    lv_label_set_text(qr_hint, "Escanea con tu telefono para\naprobar minivaldo en tu Tailnet");
    lv_obj_set_style_text_align(qr_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(qr_hint, COL_TEXT, 0);
    lv_obj_set_style_text_font(qr_hint, UI_FONT_SMALL, 0);

    // Info card (shown when not waiting for QR)
    s_ui.ts_info_wrap = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    s_ui.lbl_ts_info = lv_label_create(s_ui.ts_info_wrap);
    lv_label_set_text(s_ui.lbl_ts_info,
                      "Nodo: minivaldo\nPeer: osvaldo (100.64.0.1)\n\n"
                      "Conecta Wi-Fi primero; el QR\naparecera si necesita login.");
    lv_obj_set_style_text_color(s_ui.lbl_ts_info, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ts_info, UI_FONT_SMALL, 0);

    // Action buttons
    lv_obj_t *btns = lv_obj_create(body);
    lv_obj_set_size(btns, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 12, 0);
    lv_obj_set_scrollable(btns, false);

    lv_obj_t *b1 = buddy_ui_create_action_btn(btns, "Reconectar", COL_SURFACE_HI, COL_TEXT, on_ts_reconnect_clicked, NULL);
    lv_obj_set_flex_grow(b1, 1);
    lv_obj_set_height(b1, LV_PCT(100));

    lv_obj_t *b2 = buddy_ui_create_action_btn(btns, "Reset", COL_SURFACE_HI, COL_WARN, on_ts_reset_clicked, NULL);
    lv_obj_set_flex_grow(b2, 1);
    lv_obj_set_height(b2, LV_PCT(100));
}
#endif

#if CONFIG_BUDDY_PLUGIN_T3
static void build_t3_page(lv_obj_t *page)
{
    // T3 Code screen hosts: thread list, detail, dictation, project picker, and project scope filter
    buddy_ui_t3_build(page, on_back_smart, on_t3_scope_open);

    // Project scope filter sub-page (behind the topbar gear button)
    s_ui.t3_scope_page = lv_obj_create(page);
    lv_obj_t *body = buddy_ui_create_page_shell(s_ui.t3_scope_page, "Proyectos", on_t3_scope_back, NULL, NULL);
    lv_obj_set_hidden(s_ui.t3_scope_page, true);

    lv_obj_t *scope = buddy_ui_create_card(body, LV_PCT(100), 82);
    lv_obj_set_style_pad_hor(scope, 18, 0);
    lv_obj_set_style_pad_ver(scope, 0, 0);

    lv_obj_t *sl = lv_label_create(scope);
    lv_label_set_text(sl, "Todos los proyectos");
    lv_obj_set_style_text_color(sl, COL_TEXT, 0);
    lv_obj_set_style_text_font(sl, UI_FONT_BODY, 0);
    lv_obj_align(sl, LV_ALIGN_LEFT_MID, 0, 0);

    s_ui.sw_osv_all = buddy_ui_create_big_switch(scope, true, on_osv_all_changed, NULL);
    lv_obj_align(s_ui.sw_osv_all, LV_ALIGN_RIGHT_MID, 0, 0);

    s_ui.osv_proj_list = lv_obj_create(body);
    lv_obj_set_size(s_ui.osv_proj_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ui.osv_proj_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ui.osv_proj_list, 0, 0);
    lv_obj_set_style_pad_all(s_ui.osv_proj_list, 0, 0);
    lv_obj_set_flex_flow(s_ui.osv_proj_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ui.osv_proj_list, 10, 0);
    lv_obj_set_scrollable(s_ui.osv_proj_list, false);

    rebuild_osvaldo_projects(NULL);
}
#endif

static void build_ota_page(lv_obj_t *page)
{
    lv_obj_t *body = buddy_ui_create_page_shell(page, "OTA Update", on_back_smart, NULL, NULL);

    lv_obj_t *info = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(info, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 8, 0);

    s_ui.lbl_ota_ver = lv_label_create(info);
    lv_label_set_text(s_ui.lbl_ota_ver, "BuddyOS  (slot --)");
    lv_obj_set_style_text_color(s_ui.lbl_ota_ver, COL_ACCENT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ota_ver, UI_FONT_TITLE, 0);

    s_ui.lbl_ota_urls = lv_label_create(info);
    lv_label_set_text(s_ui.lbl_ota_urls, "Push: conecta Wi-Fi\nPull: osvaldo");
    lv_obj_set_width(s_ui.lbl_ota_urls, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.lbl_ota_urls, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ota_urls, UI_FONT_CAPTION, 0);

    lv_obj_t *prog = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(prog, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(prog, 10, 0);

    s_ui.lbl_ota_msg = lv_label_create(prog);
    lv_label_set_text(s_ui.lbl_ota_msg, "Listo");
    lv_obj_set_style_text_color(s_ui.lbl_ota_msg, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ota_msg, UI_FONT_BODY, 0);

    s_ui.lbl_ota_notes = lv_label_create(prog);
    lv_label_set_text(s_ui.lbl_ota_notes,
#if CONFIG_BUDDY_PLUGIN_T3
                      "Toca Buscar para revisar osvaldo"
#else
                      "Toca Buscar para revisar actualizaciones"
#endif
    );
    lv_label_set_long_mode(s_ui.lbl_ota_notes, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ui.lbl_ota_notes, LV_PCT(100));
    lv_obj_set_style_text_color(s_ui.lbl_ota_notes, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ota_notes, UI_FONT_SMALL, 0);

    s_ui.bar_ota = lv_bar_create(prog);
    lv_obj_set_size(s_ui.bar_ota, LV_PCT(100), 22);
    lv_bar_set_range(s_ui.bar_ota, 0, 100);
    lv_bar_set_value(s_ui.bar_ota, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_ui.bar_ota, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.bar_ota, COL_OK, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_ui.bar_ota, 11, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.bar_ota, 11, LV_PART_INDICATOR);

    lv_obj_t *btns = lv_obj_create(body);
    lv_obj_set_size(btns, LV_PCT(100), 66);
    lv_obj_set_style_bg_opa(btns, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btns, 0, 0);
    lv_obj_set_style_pad_all(btns, 0, 0);
    lv_obj_set_flex_flow(btns, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(btns, 12, 0);
    lv_obj_set_scrollable(btns, false);

    lv_obj_t *b_chk = buddy_ui_create_action_btn(btns, LV_SYMBOL_REFRESH " Buscar",
                                                  COL_SURFACE_HI, COL_TEXT, on_ota_check_clicked, NULL);
    lv_obj_set_flex_grow(b_chk, 1);
    lv_obj_set_height(b_chk, LV_PCT(100));

    s_ui.btn_ota_install = buddy_ui_create_action_btn(btns, LV_SYMBOL_DOWNLOAD " Instalar",
                                                       COL_ACCENT, COL_BG, on_ota_install_clicked, NULL);
    lv_obj_set_flex_grow(s_ui.btn_ota_install, 1);
    lv_obj_set_height(s_ui.btn_ota_install, LV_PCT(100));
}

static lv_obj_t *build_stepper_card(lv_obj_t *parent, const char *title, int init_val,
                                    lv_obj_t **out_val_lbl, lv_obj_t **out_bar,
                                    lv_event_cb_t step_cb, int step_amt)
{
    lv_obj_t *card = buddy_ui_create_card(parent, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 14, 0);

    lv_obj_t *hdr = lv_obj_create(card);
    lv_obj_set_size(hdr, LV_PCT(100), 30);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_all(hdr, 0, 0);
    lv_obj_set_scrollable(hdr, false);

    lv_obj_t *t = lv_label_create(hdr);
    lv_label_set_text(t, title);
    lv_obj_set_style_text_color(t, COL_TEXT, 0);
    lv_obj_set_style_text_font(t, UI_FONT_BODY, 0);
    lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *v = lv_label_create(hdr);
    lv_label_set_text_fmt(v, "%d%%", init_val);
    lv_obj_set_style_text_color(v, COL_OK, 0);
    lv_obj_set_style_text_font(v, UI_FONT_TITLE, 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
    if (out_val_lbl) *out_val_lbl = v;

    lv_obj_t *row = lv_obj_create(card);
    lv_obj_set_size(row, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_scrollable(row, false);

    lv_obj_t *bm = buddy_ui_create_action_btn(row, "-", COL_SURFACE_HI, COL_TEXT,
                                              step_cb, (void *)(intptr_t)(-step_amt));
    lv_obj_set_size(bm, 74, 62);
    lv_obj_set_style_text_font(lv_obj_get_child(bm, 0), UI_FONT_BIG, 0);

    lv_obj_t *bar = lv_bar_create(row);
    lv_obj_set_flex_grow(bar, 1);
    lv_obj_set_height(bar, 26);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, init_val, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 13, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 13, LV_PART_INDICATOR);
    lv_obj_set_style_anim_duration(bar, 140, 0);
    if (out_bar) *out_bar = bar;

    lv_obj_t *bp = buddy_ui_create_action_btn(row, "+", COL_SURFACE_HI, COL_TEXT,
                                              step_cb, (void *)(intptr_t)(step_amt));
    lv_obj_set_size(bp, 74, 62);
    lv_obj_set_style_text_font(lv_obj_get_child(bp, 0), UI_FONT_BIG, 0);

    return card;
}

static void build_system_page(lv_obj_t *page)
{
    const buddy_board_caps_t *caps = buddy_board_get_caps();
    lv_obj_t *bar = NULL;
    lv_obj_t *body = buddy_ui_create_page_shell(page, "Sistema", on_back_smart, NULL, &bar);

    if (bar) {
        s_ui.sys_status_lbl = lv_label_create(bar);
        lv_label_set_text(s_ui.sys_status_lbl, "");
        lv_obj_set_style_text_color(s_ui.sys_status_lbl, COL_OK, 0);
        lv_obj_set_style_text_font(s_ui.sys_status_lbl, UI_FONT_SMALL, 0);
        lv_obj_align(s_ui.sys_status_lbl, LV_ALIGN_RIGHT_MID, 0, 0);
    }

#if CONFIG_BUDDY_PLUGIN_T3
    // Osvaldo host health card (moved out of T3 threads)
    lv_obj_t *host = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(host, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(host, 12, 0);

    s_ui.lbl_osv_state = lv_label_create(host);
    lv_label_set_text(s_ui.lbl_osv_state, "Esperando Tailscale...");
    lv_obj_set_style_text_color(s_ui.lbl_osv_state, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_osv_state, UI_FONT_BODY, 0);

    lv_obj_t *mrow = lv_obj_create(host);
    lv_obj_set_size(mrow, LV_PCT(100), 66);
    lv_obj_set_style_bg_opa(mrow, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mrow, 0, 0);
    lv_obj_set_style_pad_all(mrow, 0, 0);
    lv_obj_set_flex_flow(mrow, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(mrow, 10, 0);
    lv_obj_set_scrollable(mrow, false);

    lv_obj_t **vals[3] = { &s_ui.lbl_osv_cpu, &s_ui.lbl_osv_ram, &s_ui.lbl_osv_run };
    static const char *mlbls[3] = { "CPU", "RAM", "ACTIVOS" };
    for (int i = 0; i < 3; i++) {
        lv_obj_t *box = lv_obj_create(mrow);
        lv_obj_set_flex_grow(box, 1);
        lv_obj_set_height(box, LV_PCT(100));
        lv_obj_set_style_bg_color(box, COL_SURFACE_HI, 0);
        lv_obj_set_style_border_width(box, 0, 0);
        lv_obj_set_style_radius(box, 16, 0);
        lv_obj_set_style_pad_all(box, 6, 0);
        lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_scrollable(box, false);

        lv_obj_t *k = lv_label_create(box);
        lv_label_set_text(k, mlbls[i]);
        lv_obj_set_style_text_color(k, COL_MUTED, 0);
        lv_obj_set_style_text_font(k, UI_FONT_CAPTION, 0);

        *vals[i] = lv_label_create(box);
        lv_label_set_text(*vals[i], "--");
        lv_obj_set_style_text_color(*vals[i], i == 2 ? COL_OK : COL_TEXT, 0);
        lv_obj_set_style_text_font(*vals[i], UI_FONT_TITLE, 0);
    }
#endif

    build_stepper_card(body, "Brillo AMOLED", caps ? caps->brightness_pct : 80,
                       &s_ui.lbl_dev_bri, &s_ui.bar_dev_bri, on_dev_bri_step, 15);

    // Avatar style selector card -> dedicated 10-style grid picker
    lv_obj_t *av_card = lv_button_create(body);
    lv_obj_set_size(av_card, LV_PCT(100), 86);
    lv_obj_set_style_bg_color(av_card, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(av_card, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(av_card, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(av_card, COL_BORDER, 0);
    lv_obj_set_style_border_width(av_card, 1, 0);
    lv_obj_set_style_shadow_width(av_card, 0, 0);
    lv_obj_set_style_radius(av_card, 22, 0);
    lv_obj_set_style_pad_hor(av_card, 18, 0);
    lv_obj_set_style_pad_ver(av_card, 12, 0);
    lv_obj_set_scrollable(av_card, false);
    lv_obj_add_event_cb(av_card, on_hub_open_screen, LV_EVENT_CLICKED, (void *)(uintptr_t)UI_SCR_AVATAR);

    const avatar_style_spec_t *cur_av = avatar_style_get_spec(s_ui.avatar_style);
    s_ui.dot_sys_avatar = lv_obj_create(av_card);
    lv_obj_set_size(s_ui.dot_sys_avatar, 18, 18);
    lv_obj_set_style_radius(s_ui.dot_sys_avatar, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ui.dot_sys_avatar, lv_color_hex(cur_av->eye_top[FACE_PAL_NORMAL]), 0);
    lv_obj_set_style_bg_opa(s_ui.dot_sys_avatar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.dot_sys_avatar, 0, 0);
    lv_obj_set_clickable(s_ui.dot_sys_avatar, false);
    lv_obj_align(s_ui.dot_sys_avatar, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *av_t = lv_label_create(av_card);
    lv_label_set_text(av_t, "Estilo del avatar");
    lv_obj_set_style_text_color(av_t, COL_TEXT, 0);
    lv_obj_set_style_text_font(av_t, UI_FONT_BODY, 0);
    lv_obj_align(av_t, LV_ALIGN_TOP_LEFT, 30, 0);

    s_ui.lbl_sys_avatar = lv_label_create(av_card);
    lv_label_set_text(s_ui.lbl_sys_avatar, cur_av->name);
    lv_obj_set_style_text_color(s_ui.lbl_sys_avatar, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_sys_avatar, UI_FONT_ES_SMALL, 0);
    lv_obj_align(s_ui.lbl_sys_avatar, LV_ALIGN_BOTTOM_LEFT, 30, 0);

    lv_obj_t *av_chv = lv_label_create(av_card);
    lv_label_set_text(av_chv, LV_SYMBOL_RIGHT);
    lv_obj_set_style_text_color(av_chv, COL_MUTED, 0);
    lv_obj_set_style_text_font(av_chv, UI_FONT_BODY, 0);
    lv_obj_align(av_chv, LV_ALIGN_RIGHT_MID, 0, 0);

    build_stepper_card(body, "Volumen", buddy_audio_get_volume(),
                       &s_ui.lbl_dev_vol, &s_ui.bar_dev_vol, on_dev_vol_step, 10);

    // Alerts toggle card
    lv_obj_t *al_card = buddy_ui_create_card(body, LV_PCT(100), 82);
    lv_obj_set_style_pad_hor(al_card, 18, 0);
    lv_obj_set_style_pad_ver(al_card, 0, 0);

    lv_obj_t *al = lv_label_create(al_card);
    lv_label_set_text(al, "Alertas de audio");
    lv_obj_set_style_text_color(al, COL_TEXT, 0);
    lv_obj_set_style_text_font(al, UI_FONT_BODY, 0);
    lv_obj_align(al, LV_ALIGN_LEFT_MID, 0, 0);

    s_ui.sw_dev_alerts = buddy_ui_create_big_switch(al_card, buddy_audio_get_alerts_enabled(),
                                                    on_dev_alerts_changed, NULL);
    lv_obj_align(s_ui.sw_dev_alerts, LV_ALIGN_RIGHT_MID, 0, 0);

    // Avatar tone voice toggle card
    lv_obj_t *vo_card = buddy_ui_create_card(body, LV_PCT(100), 82);
    lv_obj_set_style_pad_hor(vo_card, 18, 0);
    lv_obj_set_style_pad_ver(vo_card, 0, 0);

    lv_obj_t *vo = lv_label_create(vo_card);
    lv_label_set_text(vo, "Voz del avatar");
    lv_obj_set_style_text_color(vo, COL_TEXT, 0);
    lv_obj_set_style_text_font(vo, UI_FONT_BODY, 0);
    lv_obj_align(vo, LV_ALIGN_LEFT_MID, 0, 0);

    s_ui.sw_dev_voice = buddy_ui_create_big_switch(vo_card, buddy_audio_get_voice_enabled(),
                                                   on_dev_voice_changed, NULL);
    lv_obj_align(s_ui.sw_dev_voice, LV_ALIGN_RIGHT_MID, 0, 0);

    // Night Mode toggle card
    lv_obj_t *ni_card = buddy_ui_create_card(body, LV_PCT(100), 82);
    lv_obj_set_style_pad_hor(ni_card, 18, 0);
    lv_obj_set_style_pad_ver(ni_card, 0, 0);

    lv_obj_t *ni = lv_label_create(ni_card);
    lv_label_set_text(ni, "Modo noche 00-08h");
    lv_obj_set_style_text_color(ni, COL_TEXT, 0);
    lv_obj_set_style_text_font(ni, UI_FONT_BODY, 0);
    lv_obj_align(ni, LV_ALIGN_LEFT_MID, 0, 0);

    s_ui.sw_dev_night = buddy_ui_create_big_switch(ni_card, s_ui.night_mode_enabled,
                                                   on_dev_night_changed, NULL);
    lv_obj_align(s_ui.sw_dev_night, LV_ALIGN_RIGHT_MID, 0, 0);


    lv_obj_t *chime = buddy_ui_create_action_btn(body, LV_SYMBOL_AUDIO "  Probar sonido",
                                                  COL_SURFACE_HI, COL_TEXT, on_dev_chime_clicked, NULL);
    lv_obj_set_size(chime, LV_PCT(100), 64);

    // Quick shortcuts to system modules (reachable even when swiping left straight from Pebble)
    lv_obj_t *sh_cap = lv_label_create(body);
    lv_label_set_text(sh_cap, "RED Y MANTENCION");
    lv_obj_set_style_text_color(sh_cap, COL_MUTED, 0);
    lv_obj_set_style_text_font(sh_cap, UI_FONT_CAPTION, 0);
    lv_obj_set_style_pad_left(sh_cap, 8, 0);

    lv_obj_t *sh1 = lv_obj_create(body);
    lv_obj_set_size(sh1, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(sh1, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sh1, 0, 0);
    lv_obj_set_style_pad_all(sh1, 0, 0);
    lv_obj_set_flex_flow(sh1, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(sh1, 10, 0);
    lv_obj_set_scrollable(sh1, false);

    lv_obj_t *bw = buddy_ui_create_action_btn(sh1, LV_SYMBOL_WIFI "  Wi-Fi", COL_SURFACE_HI, COL_TEXT,
                                              on_hub_open_screen, (void *)(uintptr_t)UI_SCR_WIFI);
    lv_obj_set_flex_grow(bw, 1);
    lv_obj_set_height(bw, LV_PCT(100));

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
    lv_obj_t *bt = buddy_ui_create_action_btn(sh1, LV_SYMBOL_LOOP "  VPN", COL_SURFACE_HI, COL_TEXT,
                                              on_hub_open_screen, (void *)(uintptr_t)UI_SCR_TAILSCALE);
    lv_obj_set_flex_grow(bt, 1);
    lv_obj_set_height(bt, LV_PCT(100));
#endif

    lv_obj_t *sh2 = lv_obj_create(body);
    lv_obj_set_size(sh2, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(sh2, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(sh2, 0, 0);
    lv_obj_set_style_pad_all(sh2, 0, 0);
    lv_obj_set_flex_flow(sh2, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(sh2, 10, 0);
    lv_obj_set_scrollable(sh2, false);

    lv_obj_t *bo = buddy_ui_create_action_btn(sh2, LV_SYMBOL_DOWNLOAD "  OTA", COL_SURFACE_HI, COL_TEXT,
                                              on_hub_open_screen, (void *)(uintptr_t)UI_SCR_OTA);
    lv_obj_set_flex_grow(bo, 1);
    lv_obj_set_height(bo, LV_PCT(100));

    lv_obj_t *bd = buddy_ui_create_action_btn(sh2, LV_SYMBOL_BATTERY_FULL "  Diag", COL_SURFACE_HI, COL_TEXT,
                                              on_hub_open_screen, (void *)(uintptr_t)UI_SCR_DIAG);
    lv_obj_set_flex_grow(bd, 1);
    lv_obj_set_height(bd, LV_PCT(100));

    lv_obj_t *sys = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(sys, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(sys, 6, 0);

    lv_obj_t *st = lv_label_create(sys);
    lv_label_set_text(st, "MEMORIA LIBRE");
    lv_obj_set_style_text_color(st, COL_MUTED, 0);
    lv_obj_set_style_text_font(st, UI_FONT_CAPTION, 0);

    s_ui.lbl_dev_sys = lv_label_create(sys);
    lv_label_set_text(s_ui.lbl_dev_sys, "Midiendo...");
    lv_obj_set_style_text_color(s_ui.lbl_dev_sys, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_dev_sys, UI_FONT_SMALL, 0);
}

static void build_avatar_page(lv_obj_t *page)
{
    lv_obj_t *bar = NULL;
    lv_obj_t *body = buddy_ui_create_page_shell(page, "Avatar", on_back_smart, NULL, &bar);

    if (bar) {
        lv_obj_t *btn_ver = buddy_ui_create_action_btn(bar, "Ver", COL_ACCENT, COL_BG,
                                                       on_back_to_pebble, NULL);
        lv_obj_set_size(btn_ver, 76, 50);
        lv_obj_set_style_radius(btn_ver, 25, 0);
        lv_obj_set_style_pad_all(btn_ver, 0, 0);
        lv_obj_align(btn_ver, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_t *vl = lv_obj_get_child(btn_ver, 0);
        if (vl) lv_obj_set_style_text_font(vl, UI_FONT_SMALL, 0);
    }

    // 2-column grid of 10 tactile Avatar style cards with mini live eye swatches
    for (int row_i = 0; row_i < AVATAR_STYLE_COUNT; row_i += 2) {
        lv_obj_t *row = lv_obj_create(body);
        lv_obj_set_size(row, LV_PCT(100), 118);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 10, 0);
        lv_obj_set_scrollable(row, false);

        for (int col_i = 0; col_i < 2 && (row_i + col_i) < AVATAR_STYLE_COUNT; col_i++) {
            int idx = row_i + col_i;
            const avatar_style_spec_t *sp = avatar_style_get_spec((avatar_style_t)idx);

            lv_obj_t *card = lv_button_create(row);
            lv_obj_set_flex_grow(card, 1);
            lv_obj_set_height(card, LV_PCT(100));
            lv_obj_set_style_bg_color(card, COL_SURFACE, 0);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(card, COL_SURFACE_HI, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(card, COL_BORDER, 0);
            lv_obj_set_style_border_width(card, 1, 0);
            lv_obj_set_style_shadow_width(card, 0, 0);
            lv_obj_set_style_radius(card, 22, 0);
            lv_obj_set_style_pad_hor(card, 14, 0);
            lv_obj_set_style_pad_ver(card, 12, 0);
            lv_obj_set_scrollable(card, false);
            lv_obj_add_event_cb(card, on_avatar_style_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);
            s_ui.avatar_cards[idx] = card;

            // Mini dark bezel preview with two styled eyes
            lv_obj_t *sw = lv_obj_create(card);
            lv_obj_set_size(sw, 62, 34);
            lv_obj_align(sw, LV_ALIGN_TOP_LEFT, 0, 0);
            lv_obj_set_style_bg_color(sw, COL_BG, 0);
            lv_obj_set_style_bg_opa(sw, LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(sw, COL_BORDER, 0);
            lv_obj_set_style_border_width(sw, 1, 0);
            lv_obj_set_style_radius(sw, 10, 0);
            lv_obj_set_style_pad_all(sw, 0, 0);
            lv_obj_set_scrollable(sw, false);
            lv_obj_set_clickable(sw, false);

            int32_t ew = (int32_t)(14.0f * sp->w_scale);
            int32_t eh = (int32_t)(16.0f * sp->h_scale);
            int32_t er = (sp->r_ratio <= 0.001f) ? 0 : (int32_t)((ew < eh ? ew : eh) * sp->r_ratio);
            for (int e = 0; e < 2; e++) {
                lv_obj_t *me = lv_obj_create(sw);
                lv_obj_remove_style_all(me);
                lv_obj_set_size(me, ew, eh);
                lv_obj_set_style_radius(me, er, 0);
                lv_obj_set_style_bg_color(me, lv_color_hex(sp->eye_top[FACE_PAL_NORMAL]), 0);
                lv_obj_set_style_bg_grad_color(me, lv_color_hex(sp->eye_bot[FACE_PAL_NORMAL]), 0);
                lv_obj_set_style_bg_grad_dir(me, LV_GRAD_DIR_VER, 0);
                lv_obj_set_style_bg_opa(me, LV_OPA_COVER, 0);
                lv_obj_align(me, LV_ALIGN_CENTER, (e == 0) ? -12 : 12, 0);
                lv_obj_set_clickable(me, false);
                if (sp->eye_detail == AVATAR_EYE_DETAIL_PUPIL) {
                    lv_obj_t *mp = lv_obj_create(me);
                    lv_obj_remove_style_all(mp);
                    lv_obj_set_size(mp, 6, 6);
                    lv_obj_set_style_radius(mp, LV_RADIUS_CIRCLE, 0);
                    lv_obj_set_style_bg_color(mp, lv_color_hex(0x16120E), 0);
                    lv_obj_set_style_bg_opa(mp, LV_OPA_COVER, 0);
                    lv_obj_center(mp);
                    lv_obj_set_clickable(mp, false);
                }
            }

            lv_obj_t *chk = lv_label_create(card);
            lv_label_set_text(chk, LV_SYMBOL_OK);
            lv_obj_set_style_text_color(chk, lv_color_hex(sp->eye_top[FACE_PAL_NORMAL]), 0);
            lv_obj_set_style_text_font(chk, UI_FONT_BODY, 0);
            lv_obj_align(chk, LV_ALIGN_TOP_RIGHT, 0, 2);
            lv_obj_set_hidden(chk, true);
            s_ui.avatar_checks[idx] = chk;

            lv_obj_t *nm = lv_label_create(card);
            lv_label_set_text(nm, sp->name);
            lv_obj_set_style_text_color(nm, COL_TEXT, 0);
            lv_obj_set_style_text_font(nm, UI_FONT_ES_BODY, 0);
            lv_obj_align(nm, LV_ALIGN_BOTTOM_LEFT, 0, -24);

            lv_obj_t *tg = lv_label_create(card);
            lv_label_set_text(tg, sp->tagline);
            lv_label_set_long_mode(tg, LV_LABEL_LONG_DOT);
            lv_obj_set_width(tg, LV_PCT(100));
            lv_obj_set_style_text_color(tg, COL_MUTED, 0);
            lv_obj_set_style_text_font(tg, UI_FONT_ES_SMALL, 0);
            lv_obj_align(tg, LV_ALIGN_BOTTOM_LEFT, 0, 0);
        }
    }

    refresh_avatar_picker_ui();
}

static void build_modals(lv_obj_t *scr)
{
    // 1. Optimized Big-Key QWERTY Password Modal
    //    Reclaims top/bottom margins: 472x292 px keyboard with 10/9/9/3 layout + key popovers!
    s_ui.pw_modal = lv_obj_create(scr);
    lv_obj_set_size(s_ui.pw_modal, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_ui.pw_modal, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_ui.pw_modal, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.pw_modal, 0, 0);
    lv_obj_set_style_pad_all(s_ui.pw_modal, 0, 0);
    lv_obj_set_scrollable(s_ui.pw_modal, false);
    lv_obj_set_hidden(s_ui.pw_modal, true);

    // Compact curved-safe top bar (y=14..64)
    lv_obj_t *pw_top = lv_obj_create(s_ui.pw_modal);
    lv_obj_set_size(pw_top, 376, 50);
    lv_obj_align(pw_top, LV_ALIGN_TOP_MID, 0, 14);
    lv_obj_set_style_bg_opa(pw_top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(pw_top, 0, 0);
    lv_obj_set_style_pad_all(pw_top, 0, 0);
    lv_obj_set_scrollable(pw_top, false);

    lv_obj_t *btn_cancel = buddy_ui_create_action_btn(pw_top, LV_SYMBOL_LEFT, COL_SURFACE_HI, COL_TEXT,
                                                      on_pw_cancel, NULL);
    lv_obj_set_size(btn_cancel, 60, 48);
    lv_obj_set_style_radius(btn_cancel, 24, 0);
    lv_obj_align(btn_cancel, LV_ALIGN_LEFT_MID, 0, 0);

    s_ui.lbl_pw_ssid = lv_label_create(pw_top);
    lv_label_set_text(s_ui.lbl_pw_ssid, "Wi-Fi");
    lv_label_set_long_mode(s_ui.lbl_pw_ssid, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ui.lbl_pw_ssid, 224);
    lv_obj_set_style_text_align(s_ui.lbl_pw_ssid, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_ui.lbl_pw_ssid, COL_ACCENT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_pw_ssid, UI_FONT_BODY, 0);
    lv_obj_align(s_ui.lbl_pw_ssid, LV_ALIGN_CENTER, -6, 0);

    lv_obj_t *btn_to_qr = buddy_ui_create_action_btn(pw_top, "QR", COL_SURFACE_HI, COL_OK,
                                                     on_pw_to_qr_clicked, NULL);
    lv_obj_set_size(btn_to_qr, 68, 48);
    lv_obj_set_style_radius(btn_to_qr, 24, 0);
    lv_obj_set_style_border_color(btn_to_qr, COL_OK, 0);
    lv_obj_set_style_border_width(btn_to_qr, 1, 0);
    lv_obj_set_style_text_font(lv_obj_get_child(btn_to_qr, 0), UI_FONT_SMALL, 0);
    lv_obj_align(btn_to_qr, LV_ALIGN_RIGHT_MID, 0, 0);

    // Password input row (y=70..124): big textarea + show/hide eye toggle
    s_ui.ta_pw = lv_textarea_create(s_ui.pw_modal);
    lv_textarea_set_one_line(s_ui.ta_pw, true);
    lv_textarea_set_placeholder_text(s_ui.ta_pw, "Clave Wi-Fi...");
    lv_obj_set_size(s_ui.ta_pw, 368, 54);
    lv_obj_set_pos(s_ui.ta_pw, 24, 70);
    lv_obj_set_style_bg_color(s_ui.ta_pw, COL_SURFACE, 0);
    lv_obj_set_style_border_color(s_ui.ta_pw, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_ui.ta_pw, 1, 0);
    lv_obj_set_style_radius(s_ui.ta_pw, 16, 0);
    lv_obj_set_style_text_color(s_ui.ta_pw, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ui.ta_pw, UI_FONT_BODY, 0);
    lv_obj_set_style_pad_hor(s_ui.ta_pw, 14, 0);
    lv_obj_set_style_pad_ver(s_ui.ta_pw, 12, 0);

    s_ui.btn_pw_eye = buddy_ui_create_action_btn(s_ui.pw_modal, LV_SYMBOL_EYE_OPEN, COL_SURFACE_HI, COL_ACCENT_SOFT,
                                                 on_pw_eye_clicked, NULL);
    lv_obj_set_size(s_ui.btn_pw_eye, 56, 54);
    lv_obj_set_pos(s_ui.btn_pw_eye, 400, 70);
    lv_obj_set_style_radius(s_ui.btn_pw_eye, 16, 0);

    // Full-width maximized QWERTY keyboard (y=132..424 -> 472x292 px, ~45-50x68 px keys!)
    s_ui.kb_pw = lv_keyboard_create(s_ui.pw_modal);
    lv_obj_set_size(s_ui.kb_pw, 472, 292);
    lv_obj_align(s_ui.kb_pw, LV_ALIGN_TOP_MID, 0, 132);
    lv_obj_set_style_bg_color(s_ui.kb_pw, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_ui.kb_pw, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.kb_pw, 0, 0);
    lv_obj_set_style_pad_all(s_ui.kb_pw, 4, 0);
    lv_obj_set_style_pad_row(s_ui.kb_pw, 6, 0);
    lv_obj_set_style_pad_column(s_ui.kb_pw, 4, 0);

    // Key styling (large readable font, high contrast, popover magnifier)
    lv_obj_set_style_bg_color(s_ui.kb_pw, COL_SURFACE_HI, LV_PART_ITEMS);
    lv_obj_set_style_bg_color(s_ui.kb_pw, COL_ACCENT, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_text_color(s_ui.kb_pw, COL_TEXT, LV_PART_ITEMS);
    lv_obj_set_style_text_color(s_ui.kb_pw, COL_BG, LV_PART_ITEMS | LV_STATE_PRESSED);
    lv_obj_set_style_bg_color(s_ui.kb_pw, COL_SURFACE, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_text_color(s_ui.kb_pw, COL_OK, LV_PART_ITEMS | LV_STATE_CHECKED);
    lv_obj_set_style_border_color(s_ui.kb_pw, COL_BORDER, LV_PART_ITEMS);
    lv_obj_set_style_border_width(s_ui.kb_pw, 1, LV_PART_ITEMS);
    lv_obj_set_style_radius(s_ui.kb_pw, 12, LV_PART_ITEMS);
    lv_obj_set_style_text_font(s_ui.kb_pw, UI_FONT_BODY, LV_PART_ITEMS);

    lv_keyboard_set_map(s_ui.kb_pw, LV_KEYBOARD_MODE_TEXT_LOWER, s_kb_map_lc, s_kb_ctrl_lc);
    lv_keyboard_set_map(s_ui.kb_pw, LV_KEYBOARD_MODE_TEXT_UPPER, s_kb_map_uc, s_kb_ctrl_uc);
    lv_keyboard_set_map(s_ui.kb_pw, LV_KEYBOARD_MODE_SPECIAL,    s_kb_map_sp, s_kb_ctrl_sp);
    lv_keyboard_set_mode(s_ui.kb_pw, LV_KEYBOARD_MODE_TEXT_LOWER);
    lv_keyboard_set_popovers(s_ui.kb_pw, true);
    lv_keyboard_set_textarea(s_ui.kb_pw, s_ui.ta_pw);
    lv_obj_add_event_cb(s_ui.kb_pw, on_pw_kb_event, LV_EVENT_ALL, NULL);

    // 2. Wi-Fi QR Setup Portal Modal (SoftAP + Captive Portal)
    s_ui.qr_modal = lv_obj_create(scr);
    lv_obj_t *qr_body = buddy_ui_create_page_shell(s_ui.qr_modal, "Wi-Fi QR", on_qr_close_clicked, NULL, NULL);
    lv_obj_set_scrollable(qr_body, false);
    lv_obj_set_flex_align(qr_body, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_top(qr_body, 4, 0);
    lv_obj_set_style_pad_bottom(qr_body, 22, 0);
    lv_obj_set_style_pad_row(qr_body, 8, 0);
    lv_obj_set_hidden(s_ui.qr_modal, true);

    lv_obj_t *qr_box = lv_obj_create(qr_body);
    lv_obj_set_size(qr_box, 212, 212);
    lv_obj_set_style_bg_color(qr_box, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(qr_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(qr_box, 0, 0);
    lv_obj_set_style_radius(qr_box, 18, 0);
    lv_obj_set_style_pad_all(qr_box, 0, 0);
    lv_obj_set_scrollable(qr_box, false);

    s_ui.wifi_qr = lv_qrcode_create(qr_box);
    lv_qrcode_set_size(s_ui.wifi_qr, 192);
    lv_qrcode_set_dark_color(s_ui.wifi_qr, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(s_ui.wifi_qr, lv_color_hex(0xFFFFFF));
    lv_obj_center(s_ui.wifi_qr);

    s_ui.lbl_qr_step = lv_label_create(qr_body);
    lv_label_set_text(s_ui.lbl_qr_step, "1. Escanea para conectar");
    lv_obj_set_style_text_align(s_ui.lbl_qr_step, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_ui.lbl_qr_step, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ui.lbl_qr_step, UI_FONT_BODY, 0);

    s_ui.lbl_qr_sub = lv_label_create(qr_body);
    lv_label_set_text(s_ui.lbl_qr_sub, "Red: " CONFIG_BUDDY_AP_SSID);
    lv_obj_set_style_text_align(s_ui.lbl_qr_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_ui.lbl_qr_sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_qr_sub, UI_FONT_SMALL, 0);

    lv_obj_t *btn_qr_kb = buddy_ui_create_action_btn(qr_body, LV_SYMBOL_KEYBOARD "  Teclado QWERTY",
                                                     COL_SURFACE_HI, COL_TEXT, on_qr_to_kb_clicked, NULL);
    lv_obj_set_size(btn_qr_kb, 286, 56);
    lv_obj_set_style_text_font(lv_obj_get_child(btn_qr_kb, 0), UI_FONT_SMALL, 0);

    // 3. Global OTA Flashing Overlay
    s_ui.ota_overlay = lv_obj_create(scr);
    lv_obj_set_size(s_ui.ota_overlay, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_ui.ota_overlay, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_ui.ota_overlay, LV_OPA_90, 0);
    lv_obj_set_style_border_width(s_ui.ota_overlay, 0, 0);
    lv_obj_set_scrollable(s_ui.ota_overlay, false);
    lv_obj_set_hidden(s_ui.ota_overlay, true);

    lv_obj_t *ov_card = buddy_ui_create_card(s_ui.ota_overlay, 396, 230);
    lv_obj_center(ov_card);

    lv_obj_t *ov_t = lv_label_create(ov_card);
    lv_label_set_text(ov_t, LV_SYMBOL_DOWNLOAD "  BuddyOS Update");
    lv_obj_set_style_text_color(ov_t, COL_ACCENT, 0);
    lv_obj_set_style_text_font(ov_t, UI_FONT_TITLE, 0);
    lv_obj_align(ov_t, LV_ALIGN_TOP_MID, 0, 4);

    s_ui.lbl_ov_pct = lv_label_create(ov_card);
    lv_label_set_text(s_ui.lbl_ov_pct, "0%");
    lv_obj_set_style_text_color(s_ui.lbl_ov_pct, COL_OK, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ov_pct, UI_FONT_HERO, 0);
    lv_obj_align(s_ui.lbl_ov_pct, LV_ALIGN_CENTER, 0, -6);

    s_ui.bar_ov = lv_bar_create(ov_card);
    lv_obj_set_size(s_ui.bar_ov, 344, 22);
    lv_bar_set_range(s_ui.bar_ov, 0, 100);
    lv_obj_set_style_bg_color(s_ui.bar_ov, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.bar_ov, COL_OK, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_ui.bar_ov, 11, LV_PART_MAIN);
    lv_obj_set_style_radius(s_ui.bar_ov, 11, LV_PART_INDICATOR);
    lv_obj_align(s_ui.bar_ov, LV_ALIGN_BOTTOM_MID, 0, -38);

    s_ui.lbl_ov_msg = lv_label_create(ov_card);
    lv_label_set_text(s_ui.lbl_ov_msg, "Actualizando firmware...");
    lv_obj_set_style_text_color(s_ui.lbl_ov_msg, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ui.lbl_ov_msg, UI_FONT_SMALL, 0);
    lv_obj_align(s_ui.lbl_ov_msg, LV_ALIGN_BOTTOM_MID, 0, -4);
}

// ---------------- Telemetry & State Sync Task ----------------

static void format_top_status(char *buf, size_t len, const buddy_power_status_t *pwr, bool pwr_ok,
                              const buddy_wifi_status_t *wst)
{
    char clk[16] = {0};
    if (wst && wst->time_synced) {
        time_t now = 0;
        struct tm ti = {0};
        time(&now);
        localtime_r(&now, &ti);
        strftime(clk, sizeof(clk), "%H:%M", &ti);
    }

    if (pwr_ok && pwr && pwr->battery_connected) {
        if (clk[0]) {
            snprintf(buf, len, "%s%d%%  %s",
                     pwr->charging ? LV_SYMBOL_CHARGE " " : "",
                     pwr->battery_percent, clk);
        } else {
            snprintf(buf, len, "%s %d%%",
                     pwr->charging ? LV_SYMBOL_CHARGE : LV_SYMBOL_BATTERY_FULL,
                     pwr->battery_percent);
        }
    } else if (clk[0]) {
        snprintf(buf, len, "USB  %s", clk);
    } else {
        snprintf(buf, len, "BuddyOS");
    }
}

static void set_dot_state(lv_obj_t *dot, uint32_t hex)
{
    if (!dot) return;
    bool show = (hex != 0);
    if (lv_obj_is_hidden(dot) == show) {
        lv_obj_set_hidden(dot, !show);
    }
    if (show) {
        lv_obj_set_style_bg_color(dot, lv_color_hex(hex), 0);
    }
}

static void update_hub_live_data(const buddy_power_status_t *pwr, bool pwr_ok,
                                 const buddy_wifi_status_t *wst,
                                 const buddy_ts_status_t *tst,
                                 const buddy_ota_status_t *ost,
                                 const buddy_osvaldo_status_t *osv,
                                 const buddy_msg_status_t *msg)
{
    char buf[64];
    format_top_status(buf, sizeof(buf), pwr, pwr_ok, wst);
    buddy_ui_set_text_if_changed(s_ui.hub_status_lbl, buf);

#if CONFIG_BUDDY_PLUGIN_T3
    // 1. T3 Code hero card
    uint32_t t3_hex = 0x585650;
    bool t3_urgent = false;
    if (osv && osv->reachable) {
        if (osv->waiting > 0) {
            snprintf(buf, sizeof(buf), "%u pregunta%s%s",
                     (unsigned)osv->waiting, osv->waiting == 1 ? "" : "s",
                     osv->running > 0 ? "  " LV_SYMBOL_BULLET "  activo" : "");
            t3_hex = 0xE09668;
            t3_urgent = true;
        } else if (osv->running > 0) {
            snprintf(buf, sizeof(buf), "%u activo%s%s",
                     (unsigned)osv->running, osv->running == 1 ? "" : "s",
                     osv->inbox > 0 ? "  " LV_SYMBOL_BULLET "  por revisar" : "");
            t3_hex = 0x98C7B3;
        } else if (osv->inbox > 0) {
            snprintf(buf, sizeof(buf), "%d por revisar", (int)osv->inbox);
            t3_hex = 0x98C7B3;
        } else {
            snprintf(buf, sizeof(buf), "Al dia");
            t3_hex = 0x98C7B3;
        }
    } else {
        snprintf(buf, sizeof(buf), "Offline");
    }
    buddy_ui_set_text_if_changed(s_ui.hub_t3_sub, buf);
    set_dot_state(s_ui.hub_t3_dot, t3_hex);
    if (s_ui.hub_t3_card) {
        lv_obj_set_style_border_color(s_ui.hub_t3_card, t3_urgent ? COL_WARN : COL_BORDER, 0);
    }

    // 2. Avisos card (buddy-notify)
    uint16_t notes = (osv && osv->reachable) ? osv->notes : 0;
    if (s_ui.hub_notify_badge) {
        bool show = (notes > 0);
        if (lv_obj_is_hidden(s_ui.hub_notify_badge) == show) {
            lv_obj_set_hidden(s_ui.hub_notify_badge, !show);
        }
        if (show) {
            snprintf(buf, sizeof(buf), "%u", (unsigned)notes);
            buddy_ui_set_text_if_changed(s_ui.hub_notify_badge_lbl, buf);
            lv_color_t bcol = (osv->notify_level == BUDDY_NOTIFY_ERROR) ? COL_ERR :
                              (osv->notify_level == BUDDY_NOTIFY_OK) ? COL_OK : COL_WARN;
            lv_obj_set_style_bg_color(s_ui.hub_notify_badge, bcol, 0);
            if (s_ui.hub_notify_card) lv_obj_set_style_border_color(s_ui.hub_notify_card, bcol, 0);
        } else if (s_ui.hub_notify_card) {
            lv_obj_set_style_border_color(s_ui.hub_notify_card, COL_BORDER, 0);
        }
    }
    if (notes > 0 && osv->notify_title[0]) {
        buddy_ui_set_text_if_changed(s_ui.hub_notify_sub, osv->notify_title);
    } else if (notes > 0) {
        snprintf(buf, sizeof(buf), "%u pendiente%s", (unsigned)notes, notes == 1 ? "" : "s");
        buddy_ui_set_text_if_changed(s_ui.hub_notify_sub, buf);
    } else {
        buddy_ui_set_text_if_changed(s_ui.hub_notify_sub, (osv && osv->reachable) ? "Sin avisos" : "Offline");
    }

    // 3. Osvaldo host card
    if (osv && osv->reachable) {
        snprintf(buf, sizeof(buf), "CPU %u%%  " LV_SYMBOL_BULLET "  %u%%",
                 (unsigned)osv->cpu_pct, (unsigned)osv->ram_pct);
        set_dot_state(s_ui.hub_osv_dot, 0x98C7B3);
    } else {
        snprintf(buf, sizeof(buf), "Offline");
        set_dot_state(s_ui.hub_osv_dot, 0x585650);
    }
    buddy_ui_set_text_if_changed(s_ui.hub_osv_sub, buf);
#else
    (void)osv;
#endif

#if CONFIG_BUDDY_PLUGIN_MESSAGES
    // Mensajes live card
    if (s_ui.hub_msg_badge) {
        uint16_t unread = (msg && msg->reachable) ? msg->unread : 0;
        bool show = (unread > 0);
        if (lv_obj_is_hidden(s_ui.hub_msg_badge) == show) {
            lv_obj_set_hidden(s_ui.hub_msg_badge, !show);
        }
        if (show) {
            snprintf(buf, sizeof(buf), "%u", (unsigned)unread);
            buddy_ui_set_text_if_changed(s_ui.hub_msg_badge_lbl, buf);
            if (s_ui.hub_msg_card) lv_obj_set_style_border_color(s_ui.hub_msg_card, lv_color_hex(0xF28B9C), 0);
        } else if (s_ui.hub_msg_card) {
            lv_obj_set_style_border_color(s_ui.hub_msg_card, COL_BORDER, 0);
        }
    }
    if (s_ui.hub_msg_sub) {
        if (!msg || !msg->configured) {
            buddy_ui_set_text_if_changed(s_ui.hub_msg_sub, "Configurar token");
        } else if (!msg->reachable) {
            buddy_ui_set_text_if_changed(s_ui.hub_msg_sub, msg->last_error[0] ? msg->last_error : "Conectando...");
        } else if (msg->latest.id > 0) {
            if (msg->latest.text[0] != '\0') {
                snprintf(buf, sizeof(buf), "%.16s: %.40s", msg->latest.from, msg->latest.text);
            } else {
                snprintf(buf, sizeof(buf), "De %.20s (%s)", msg->latest.from, msg->latest.kind);
            }
            buddy_ui_set_text_if_changed(s_ui.hub_msg_sub, buf);
        } else {
            buddy_ui_set_text_if_changed(s_ui.hub_msg_sub, "Sin mensajes aún");
        }
    }
#else
    (void)msg;
#endif

    // 4. Control tile
    snprintf(buf, sizeof(buf), "Brillo %d%%", s_ui.user_brightness);
    buddy_ui_set_text_if_changed(s_ui.hub_ctrl_sub, buf);

    // 5. Wi-Fi tile
    if (wst && wst->state == BUDDY_WIFI_CONNECTED) {
        buddy_ui_set_text_if_changed(s_ui.hub_wifi_sub, wst->ssid);
        set_dot_state(s_ui.hub_wifi_dot, 0x98C7B3);
    } else if (wst && wst->state == BUDDY_WIFI_CONNECTING) {
        buddy_ui_set_text_if_changed(s_ui.hub_wifi_sub, "Conectando...");
        set_dot_state(s_ui.hub_wifi_dot, 0xE09668);
    } else {
        buddy_ui_set_text_if_changed(s_ui.hub_wifi_sub, "Sin Wi-Fi");
        set_dot_state(s_ui.hub_wifi_dot, 0xE88574);
    }

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
    // 6. Tailscale tile
    if (tst && tst->state == BUDDY_TS_CONNECTED) {
        buddy_ui_set_text_if_changed(s_ui.hub_ts_sub, "Conectado");
        set_dot_state(s_ui.hub_ts_dot, 0x98C7B3);
    } else if (tst && tst->state == BUDDY_TS_NEEDS_LOGIN) {
        buddy_ui_set_text_if_changed(s_ui.hub_ts_sub, "Requiere QR");
        set_dot_state(s_ui.hub_ts_dot, 0xE09668);
    } else {
        buddy_ui_set_text_if_changed(s_ui.hub_ts_sub, "Inactivo");
        set_dot_state(s_ui.hub_ts_dot, 0x585650);
    }
#else
    (void)tst;
#endif

    // 7. OTA tile
    if (ost && ost->state == BUDDY_OTA_UPDATE_AVAILABLE) {
        snprintf(buf, sizeof(buf), "v%s lista!", ost->remote_version);
        set_dot_state(s_ui.hub_ota_dot, 0xE09668);
    } else {
        snprintf(buf, sizeof(buf), "v%s", ost ? ost->current_version : "--");
        set_dot_state(s_ui.hub_ota_dot, 0);
    }
    buddy_ui_set_text_if_changed(s_ui.hub_ota_sub, buf);

    // 8. Diag tile
    if (pwr_ok && pwr && pwr->battery_connected) {
        snprintf(buf, sizeof(buf), "Bat %d%%  " LV_SYMBOL_RIGHT, pwr->battery_percent);
    } else {
        snprintf(buf, sizeof(buf), "Sensores  " LV_SYMBOL_RIGHT);
    }
    buddy_ui_set_text_if_changed(s_ui.hub_diag_sub, buf);
}

static void update_ui_slow(const buddy_power_status_t *pwr, bool pwr_ok,
                           const buddy_wifi_status_t *wst,
                           const buddy_ts_status_t *tst,
                           const buddy_ota_status_t *ost,
                           const buddy_osvaldo_status_t *osv,
                           const buddy_msg_status_t *msg,
                           size_t free_int, size_t free_psram)
{
    // An automatic update runs while nobody is around: it only shows itself if someone comes.
    bool show_ov = (ost->state == BUDDY_OTA_FLASHING || ost->state == BUDDY_OTA_REBOOTING) &&
                   !(ost->automatic && lv_display_get_inactive_time(NULL) > 30000);
    bool on_battery = (pwr_ok && pwr && pwr->battery_connected && !pwr->vbus_in);

    // Low-battery eco cap (<= 20% on battery, hysteresis exit >= 23% or USB).
    // Preserve previous state on transient I2C read failures.
    bool next_low_batt = s_ui.low_battery;
    if (pwr_ok && pwr) {
        if (!on_battery) {
            next_low_batt = false;
        } else if (pwr->battery_percent >= 0) {
            next_low_batt = s_ui.low_battery
                                ? (pwr->battery_percent < UI_LOW_BATT_EXIT_PCT)
                                : (pwr->battery_percent <= UI_LOW_BATT_PCT);
        }
    }
    if (next_low_batt != s_ui.low_battery) {
        s_ui.low_battery = next_low_batt;
        ESP_LOGI(TAG, "Low-battery eco mode -> %s (batt=%d%%)",
                 next_low_batt ? "ON" : "OFF",
                 (pwr_ok && pwr) ? pwr->battery_percent : -1);
        ui_reapply_brightness();
    }

    // 1. Global OTA flashing overlay
    if (show_ov) {
        if (s_fade.state != HW_FADE_IDLE) {
            s_fade.target_bri_pct = effective_awake_bri();
            hw_fade_cancel_and_restore();
        }
        if (s_ui.shell_dimmed) {
            s_ui.shell_dimmed = false;
            buddy_batlog_set_screen_dim(false);
            ui_apply_brightness(effective_awake_bri());
        }
        lv_obj_set_hidden(s_ui.ota_overlay, false);
        buddy_ui_pebble_wake(false);
        lv_obj_move_foreground(s_ui.ota_overlay);
        lv_label_set_text_fmt(s_ui.lbl_ov_pct, "%d%%", ost->progress_pct);
        lv_bar_set_value(s_ui.bar_ov, ost->progress_pct, LV_ANIM_OFF);
        lv_label_set_text(s_ui.lbl_ov_msg, ost->message);
    } else if (!lv_obj_is_hidden(s_ui.ota_overlay)) {
        lv_obj_set_hidden(s_ui.ota_overlay, true);
    }

    // 2. Pebble view
    if (s_ui.active_scr == UI_SCR_PEBBLE) {
        buddy_ui_pebble_sync_messages(msg);
        const int dim_before = pebble_dim_pct();
        buddy_ui_pebble_sync(pwr, pwr_ok, wst, tst, ost, osv);
        if (dim_before != pebble_dim_pct() && s_ui.peb_power_mode == PEBBLE_POWER_SLEEP) {
            ui_reapply_brightness();   // night fell, or it was (un)plugged while asleep
        }
        return;
    }

    // 3. Auto-return to Pebble after inactivity (so menus don't stay stuck or block sleep)
    uint32_t idle_ms = lv_display_get_inactive_time(NULL);
    bool qr_open = (s_ui.qr_modal && !lv_obj_is_hidden(s_ui.qr_modal));
    bool pw_open = (s_ui.pw_modal && !lv_obj_is_hidden(s_ui.pw_modal));
    bool ts_qr_open = (s_ui.active_scr == UI_SCR_TAILSCALE && tst && tst->state == BUDDY_TS_NEEDS_LOGIN);
    bool diag_live = buddy_ui_diag_is_fps_active() || buddy_ui_diag_needs_imu() || buddy_ui_diag_needs_mic();
    bool voice_busy = buddy_ui_t3_is_voice_open();
    bool msg_hold = (s_ui.active_scr == UI_SCR_MESSAGES && buddy_plugin_messages_prevent_auto_return());

    if (!show_ov && !qr_open && !pw_open && !ts_qr_open && !diag_live && !voice_busy && !msg_hold &&
        idle_ms >= UI_SHELL_RETURN_PEBBLE_MS) {
        s_ui.auto_return_pebble = true;
        navigate_to(UI_SCR_PEBBLE);
        return;
    }

    // Fallback auto-dim on battery for guarded views (QR setup, keyboard, live diag)
    if (on_battery && !show_ov && !buddy_ui_diag_is_fps_active() && !voice_busy) {
        if (idle_ms >= UI_SHELL_IDLE_DIM_MS && !s_ui.shell_dimmed) {
            s_ui.shell_dimmed = true;
            buddy_batlog_set_screen_dim(true);
            ui_apply_brightness(capped_bri(UI_SHELL_DIM_BRI_PCT));
        } else if (idle_ms < UI_SHELL_IDLE_DIM_MS && s_ui.shell_dimmed) {
            s_ui.shell_dimmed = false;
            buddy_batlog_set_screen_dim(false);
            ui_apply_brightness(effective_awake_bri());
        }
    } else if (s_ui.shell_dimmed) {
        s_ui.shell_dimmed = false;
        buddy_batlog_set_screen_dim(false);
        ui_apply_brightness(effective_awake_bri());
    }

    // 4. Wi-Fi QR Setup Portal modal live update
    if (s_ui.qr_modal && !lv_obj_is_hidden(s_ui.qr_modal)) {
        buddy_wifi_portal_status_t pst = {0};
        buddy_wifi_portal_get_status(&pst);
        if (pst.submitted_gen != s_ui.last_portal_submitted_gen) {
            s_ui.last_portal_submitted_gen = pst.submitted_gen;
            buddy_ui_modal_hide(s_ui.qr_modal);
        } else if (pst.active && pst.qr_payload[0] != '\0') {
            if (strcmp(s_ui.last_wifi_qr, pst.qr_payload) != 0) {
                strlcpy(s_ui.last_wifi_qr, pst.qr_payload, sizeof(s_ui.last_wifi_qr));
                lv_qrcode_update(s_ui.wifi_qr, s_ui.last_wifi_qr, strlen(s_ui.last_wifi_qr));
            }
            if (pst.client_connected) {
                lv_label_set_text(s_ui.lbl_qr_step, "2. Abre la pagina de Wi-Fi");
                lv_obj_set_style_text_color(s_ui.lbl_qr_step, COL_OK, 0);
                lv_label_set_text(s_ui.lbl_qr_sub, pst.portal_url);
            } else {
                lv_label_set_text(s_ui.lbl_qr_step, "1. Escanea para conectar");
                lv_obj_set_style_text_color(s_ui.lbl_qr_step, COL_TEXT, 0);
                lv_label_set_text_fmt(s_ui.lbl_qr_sub, "Red: %s", pst.ap_ssid);
            }
        }
    }

    // 5. Active screen update
    switch (s_ui.active_scr) {
        case UI_SCR_HUB:
            update_hub_live_data(pwr, pwr_ok, wst, tst, ost, osv, msg);
            break;

#if CONFIG_BUDDY_PLUGIN_MESSAGES
        case UI_SCR_MESSAGES:
            buddy_plugin_messages_update(msg);
            break;
#endif

        case UI_SCR_WIFI:
            if (wst->state == BUDDY_WIFI_CONNECTED) {
                lv_label_set_text_fmt(s_ui.lbl_wifi_state, "%s (%d dBm)", wst->ssid, (int)wst->rssi);
                lv_obj_set_style_text_color(s_ui.lbl_wifi_state, COL_OK, 0);
                lv_label_set_text_fmt(s_ui.lbl_wifi_detail, "IP: %s", wst->ip);
            } else if (wst->state == BUDDY_WIFI_CONNECTING) {
                lv_label_set_text_fmt(s_ui.lbl_wifi_state, "Conectando a %s...", wst->ssid);
                lv_obj_set_style_text_color(s_ui.lbl_wifi_state, COL_WARN, 0);
                lv_label_set_text(s_ui.lbl_wifi_detail,
                                  wst->last_error[0] ? wst->last_error : "Espera un momento...");
            } else {
                lv_label_set_text(s_ui.lbl_wifi_state, "Desconectado");
                lv_obj_set_style_text_color(s_ui.lbl_wifi_state, COL_TEXT, 0);
                lv_label_set_text(s_ui.lbl_wifi_detail,
                                  wst->last_error[0] ? wst->last_error : "Toca Buscar o usa QR Setup");
            }
            lv_label_set_text(s_ui.lbl_wifi_scan, wst->scanning ? "Buscando..." : LV_SYMBOL_REFRESH " Buscar");
            if (wst->saved_gen != s_ui.last_saved_gen || wst->state != s_ui.last_wifi_state ||
                strcmp(wst->ssid, s_ui.last_wifi_ssid) != 0) {
                bool saved_changed = (wst->saved_gen != s_ui.last_saved_gen);
                s_ui.last_saved_gen = wst->saved_gen;
                s_ui.last_wifi_state = wst->state;
                strlcpy(s_ui.last_wifi_ssid, wst->ssid, sizeof(s_ui.last_wifi_ssid));
                rebuild_wifi_saved(wst);
                if (saved_changed) {
                    rebuild_wifi_list(); // refresh "saved" checkmarks
                }
            }
            if (wst->scan_gen != s_ui.last_scan_gen) {
                s_ui.last_scan_gen = wst->scan_gen;
                rebuild_wifi_list();
            }
            break;

#if CONFIG_BUDDY_PLUGIN_TAILSCALE
        case UI_SCR_TAILSCALE:
            if (tst->state == BUDDY_TS_CONNECTED) {
                lv_label_set_text(s_ui.lbl_ts_state, "Tailscale Conectado");
                lv_obj_set_style_text_color(s_ui.lbl_ts_state, COL_OK, 0);
                lv_label_set_text_fmt(s_ui.lbl_ts_ip, "VPN: %s  " LV_SYMBOL_BULLET "  %s",
                                      tst->vpn_ip,
                                      tst->osvaldo_direct ? "Direct" : (tst->osvaldo_online ? "Relay" : "Idle"));
                lv_obj_set_hidden(s_ui.ts_qr_wrap, true);
                lv_obj_set_hidden(s_ui.ts_info_wrap, false);
                lv_label_set_text_fmt(s_ui.lbl_ts_info,
                                      "Nodo: minivaldo\nPeers: %d\nosvaldo: %s\n\nPush OTA:\nhttp://%s/",
                                      tst->peer_count, tst->osvaldo_ip, tst->vpn_ip);
            } else if (tst->state == BUDDY_TS_NEEDS_LOGIN && tst->auth_url[0] != '\0') {
                lv_label_set_text(s_ui.lbl_ts_state, "Escanea QR para Login");
                lv_obj_set_style_text_color(s_ui.lbl_ts_state, COL_WARN, 0);
                lv_label_set_text(s_ui.lbl_ts_ip, "Esperando aprobacion...");
                lv_obj_set_hidden(s_ui.ts_info_wrap, true);
                lv_obj_set_hidden(s_ui.ts_qr_wrap, false);
                if (strcmp(s_ui.last_ts_qr_url, tst->auth_url) != 0) {
                    strlcpy(s_ui.last_ts_qr_url, tst->auth_url, sizeof(s_ui.last_ts_qr_url));
                    lv_qrcode_update(s_ui.ts_qr, tst->auth_url, strlen(tst->auth_url));
                }
            } else {
                const char *st_str = (tst->state == BUDDY_TS_CONNECTING) ? "Conectando Tailscale..." :
                                     (tst->state == BUDDY_TS_AUTH_FAILED) ? "Error de autenticacion" :
                                     (tst->state == BUDDY_TS_ERROR) ? "Error en Tailscale" :
                                     "Esperando Wi-Fi...";
                lv_label_set_text(s_ui.lbl_ts_state, st_str);
                lv_obj_set_style_text_color(s_ui.lbl_ts_state,
                                            (tst->state == BUDDY_TS_AUTH_FAILED || tst->state == BUDDY_TS_ERROR) ? COL_ERR : COL_WARN, 0);
                lv_label_set_text(s_ui.lbl_ts_ip, "VPN IP: --");
                lv_obj_set_hidden(s_ui.ts_qr_wrap, true);
                lv_obj_set_hidden(s_ui.ts_info_wrap, false);
            }
            break;
#endif

#if CONFIG_BUDDY_PLUGIN_T3
        case UI_SCR_T3:
            if (osv && osv->reachable) {
                lv_obj_set_state(s_ui.sw_osv_all, LV_STATE_CHECKED, osv->all_projects);
                if (osv->projects_gen != s_ui.last_osv_proj_gen) {
                    s_ui.last_osv_proj_gen = osv->projects_gen;
                    rebuild_osvaldo_projects(osv);
                }
            }
            buddy_ui_t3_update(osv);
            break;

        case UI_SCR_NOTIFY:
            buddy_ui_notify_update();
            break;
#endif

        case UI_SCR_OTA:
            lv_label_set_text_fmt(s_ui.lbl_ota_ver, "BuddyOS v%s  (%s)",
                                  ost->current_version, ost->running_partition);
            if (wst->state == BUDDY_WIFI_CONNECTED) {
                lv_label_set_text_fmt(s_ui.lbl_ota_urls, "Push: http://%s/\nPull: %s",
                                      wst->ip, ost->manifest_url);
            } else {
                lv_label_set_text_fmt(s_ui.lbl_ota_urls, "Conecta Wi-Fi primero\nPull: %s", ost->manifest_url);
            }
            lv_label_set_text(s_ui.lbl_ota_msg, ost->message);
            if (ost->remote_notes[0] != '\0') {
                lv_label_set_text_fmt(s_ui.lbl_ota_notes, "v%s: %s", ost->remote_version, ost->remote_notes);
            }
            lv_bar_set_value(s_ui.bar_ota, ost->progress_pct, LV_ANIM_OFF);

            bool can_install = (ost->state == BUDDY_OTA_UPDATE_AVAILABLE || ost->state == BUDDY_OTA_UP_TO_DATE) &&
                               ost->remote_bin_url[0] != '\0';
            lv_obj_set_style_bg_color(s_ui.btn_ota_install, can_install ? COL_ACCENT : COL_SURFACE_HI, 0);
            lv_obj_t *inst_lbl = lv_obj_get_child(s_ui.btn_ota_install, 0);
            if (inst_lbl) {
                lv_obj_set_style_text_color(inst_lbl, can_install ? COL_BG : COL_MUTED, 0);
            }
            break;

        case UI_SCR_SYSTEM: {
            char sbuf[48];
            format_top_status(sbuf, sizeof(sbuf), pwr, pwr_ok, wst);
            buddy_ui_set_text_if_changed(s_ui.sys_status_lbl, sbuf);

#if CONFIG_BUDDY_PLUGIN_T3
            if (osv && osv->reachable) {
                snprintf(sbuf, sizeof(sbuf), "%s  " LV_SYMBOL_BULLET "  Online", osv->host[0] ? osv->host : "Osvaldo");
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_state, sbuf);
                lv_obj_set_style_text_color(s_ui.lbl_osv_state, COL_OK, 0);
                snprintf(sbuf, sizeof(sbuf), "%u%%", (unsigned)osv->cpu_pct);
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_cpu, sbuf);
                snprintf(sbuf, sizeof(sbuf), "%u%%", (unsigned)osv->ram_pct);
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_ram, sbuf);
                snprintf(sbuf, sizeof(sbuf), "%u", (unsigned)osv->running);
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_run, sbuf);
            } else {
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_state,
                                             (tst->state == BUDDY_TS_CONNECTED) ? "Conectando a osvaldo..." : "Esperando Tailscale...");
                lv_obj_set_style_text_color(s_ui.lbl_osv_state, COL_MUTED, 0);
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_cpu, "--");
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_ram, "--");
                buddy_ui_set_text_if_changed(s_ui.lbl_osv_run, "0");
            }
#endif
            snprintf(sbuf, sizeof(sbuf), "RAM interna: %u KB\nPSRAM Octal: %u KB",
                     (unsigned)free_int, (unsigned)free_psram);
            buddy_ui_set_text_if_changed(s_ui.lbl_dev_sys, sbuf);
            break;
        }

        case UI_SCR_DIAG:
            buddy_ui_diag_update_sys(pwr, pwr_ok, free_int, free_psram);
            buddy_ui_diag_update_battery();
            break;

        default:
            break;
    }
}

static void IRAM_ATTR on_touch_wake_isr(void)
{
    s_touch_wake_pending = true;
    TaskHandle_t t = s_telem_task;
    if (t) {
        BaseType_t hpw = pdFALSE;
        vTaskNotifyGiveFromISR(t, &hpw);
        if (hpw) portYIELD_FROM_ISR();
    }
}

// Persists the Pebble slow mood to NVS (outside the display lock: flash writes stall LVGL).
// Saves when it moved more than min_diff since the last save.
static void save_pebble_mood(const buddy_mood_t *m, float min_diff)
{
    static buddy_mood_t s_saved;
    static bool s_has_saved = false;
    if (s_has_saved && buddy_mood_diff(m, &s_saved) < min_diff) return;
    time_t now = time(NULL);
    buddy_mood_nvs_save(m, (now > 1700000000) ? (int64_t)now : 0);
    s_saved = *m;
    s_has_saved = true;
}

#define UI_MOOD_SAVE_PERIOD_US (10LL * 60LL * 1000000LL)

// ---------------------------------------------------------------------------
// Motion task: owns the IMU mode and turns accelerometer samples into face gestures.
//   Diag -> IMU open                 FULL   (telemetry task reads it for the Diag page)
//   panel off OR Pebble Stage 1 DIM  WOM    INT1 wakes this task; ~1.2 s of samples confirm
//                                           a pick-up / shake / turn-over before waking
//   Pebble face awake on screen      MOTION accel-only low-power 21 Hz, polled every 48 ms
//   anything else                    OFF

static void IRAM_ATTR on_imu_wake_isr(void)
{
    s_imu_wake_irq = true;
    TaskHandle_t t = s_motion_task;
    if (t) {
        BaseType_t hpw = pdFALSE;
        vTaskNotifyGiveFromISR(t, &hpw);
        if (hpw) portYIELD_FROM_ISR();
    }
}

typedef struct {
    buddy_motion_t m;
    int64_t last_us;
    uint32_t pending;          // events not yet delivered to the face
    float sent_tx, sent_ty;
    bool sent_down;
} motion_ctx_t;

// Reads one sample and feeds the classifier. Returns the events it fired.
static uint32_t motion_sample(motion_ctx_t *c)
{
    float sx, sy, sz;
    if (buddy_imu_read_accel_g(&sx, &sy, &sz) != ESP_OK) return 0;
    float a[3] = { UI_IMU_SX * sx, UI_IMU_SY * sy, UI_IMU_SZ * sz };
    // Right after a mode switch the low-power ODR has not produced a sample yet
    if (a[0] * a[0] + a[1] * a[1] + a[2] * a[2] < 0.04f) return 0;
    int64_t now_us = esp_timer_get_time();
    float dt = (c->last_us > 0) ? (float)(now_us - c->last_us) / 1000000.0f
                                : (float)UI_MOTION_PERIOD_MS / 1000.0f;
    c->last_us = now_us;
    uint32_t evt = buddy_motion_feed(&c->m, a, dt);
    s_ui.face_down = buddy_motion_is_face_down(&c->m);
    if (evt) {
        ESP_LOGI(TAG, "motion:%s%s%s%s",
                 (evt & MOTION_EVT_SHAKE) ? " shake" : "",
                 (evt & MOTION_EVT_PICKUP) ? " pickup" : "",
                 (evt & MOTION_EVT_FACE_DOWN) ? " face-down" : "",
                 (evt & MOTION_EVT_FACE_UP) ? " face-up" : "");
    }
    return evt;
}

// Hands pending events and tilt changes to the face (short display lock, skipped when
// nothing changed so a resting device costs no LVGL locking).
static void motion_deliver(motion_ctx_t *c)
{
    float tx, ty;
    buddy_motion_tilt(&c->m, &tx, &ty);
    bool down = buddy_motion_is_face_down(&c->m);
    if (c->pending == 0 && fabsf(tx - c->sent_tx) < 0.03f && fabsf(ty - c->sent_ty) < 0.03f &&
        down == c->sent_down) {
        return;
    }
    if (!buddy_display_lock(30)) return;  // retry on the next sample
    buddy_ui_pebble_motion(c->pending, tx, ty, down);
    buddy_display_unlock();
    c->pending = 0;
    c->sent_tx = tx;
    c->sent_ty = ty;
    c->sent_down = down;
}

static void motion_task(void *arg)
{
    (void)arg;
    static motion_ctx_t c;
    buddy_motion_init(&c.m);

    while (1) {
        bool panel_off = buddy_board_is_display_sleeping();
        bool pebble_on_scr = (s_ui.ui_ready && s_ui.active_scr == UI_SCR_PEBBLE);
        bool dim_sleep = (!panel_off && pebble_on_scr && s_ui.peb_sleeping);
        buddy_imu_mode_t want = BUDDY_IMU_MODE_OFF;
        if (buddy_ui_diag_needs_imu()) {
            want = BUDDY_IMU_MODE_FULL;
        } else if (panel_off || dim_sleep) {
            want = BUDDY_IMU_MODE_WOM;
        } else if (pebble_on_scr) {
            want = BUDDY_IMU_MODE_MOTION;
        }

        if (want != buddy_imu_get_mode()) {
            s_imu_wake_irq = false;
            if (buddy_imu_set_mode(want) != ESP_OK && want == BUDDY_IMU_MODE_WOM) {
                buddy_imu_set_mode(BUDDY_IMU_MODE_OFF);  // no INT line: stay asleep, touch still wakes
            }
            c.last_us = 0;
            c.sent_tx = 99.0f;  // re-send tilt / face-down to the face on the next sample
            if (want == BUDDY_IMU_MODE_WOM) {
                buddy_motion_assume_still(&c.m);
            }
        }

        switch (buddy_imu_get_mode()) {
        case BUDDY_IMU_MODE_MOTION:
            c.pending |= motion_sample(&c);
            motion_deliver(&c);
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(UI_MOTION_PERIOD_MS));
            break;

        case BUDDY_IMU_MODE_WOM: {
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
            bool still_wom = buddy_board_is_display_sleeping() ||
                             (s_ui.ui_ready && s_ui.active_scr == UI_SCR_PEBBLE && s_ui.peb_sleeping);
            if (!s_imu_wake_irq || !still_wom) break;
            s_imu_wake_irq = false;
            buddy_imu_wom_ack();

            // Something moved: sample for a moment and only wake for a real
            // pick-up, shake, turn-over (or face-down while still in Stage 1 DIM;
            // extend up to UI_WOM_VERIFY_MAX_MS while a face-down flip is settling).
            buddy_imu_set_mode(BUDDY_IMU_MODE_MOTION);
            c.last_us = 0;
            uint32_t evt = 0;
            int min_steps = UI_WOM_VERIFY_MS / UI_MOTION_PERIOD_MS;
            int max_steps = UI_WOM_VERIFY_MAX_MS / UI_MOTION_PERIOD_MS;
            for (int i = 0; i < max_steps; i++) {
                vTaskDelay(pdMS_TO_TICKS(UI_MOTION_PERIOD_MS));
                evt |= motion_sample(&c);
                if (evt & (MOTION_EVT_PICKUP | MOTION_EVT_SHAKE | MOTION_EVT_FACE_UP)) break;
                bool panel_on = !buddy_board_is_display_sleeping();
                if (panel_on && (evt & MOTION_EVT_FACE_DOWN)) break;
                if (i + 1 >= min_steps && (!panel_on || !buddy_motion_is_settling_down(&c.m))) break;
            }
            c.pending |= evt;
            if (evt & (MOTION_EVT_PICKUP | MOTION_EVT_SHAKE | MOTION_EVT_FACE_UP)) {
                if (buddy_board_is_display_sleeping()) {
                    s_ui.motion_wake_pending = true;
                    TaskHandle_t t = s_telem_task;
                    if (t) xTaskNotifyGive(t);
                    // Give the telemetry task a moment to bring the panel back
                    for (int i = 0; i < 20 && buddy_board_is_display_sleeping(); i++) {
                        vTaskDelay(pdMS_TO_TICKS(25));
                    }
                } else {
                    // Stage 1 DIM: deliver directly to wake Pebble immediately
                    motion_deliver(&c);
                }
            } else if (!buddy_board_is_display_sleeping() && (evt & MOTION_EVT_FACE_DOWN)) {
                motion_deliver(&c);
                buddy_ui_notify_telemetry();
            } else {
                buddy_motion_assume_still(&c.m);
            }
            break;  // the loop re-arms WOM (still asleep/dark) or switches to MOTION
        }

        default:
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(400));
            break;
        }
    }
}

static void load_ui_prefs_nvs(void)
{
    s_ui.night_mode_enabled = true;
    s_ui.night_mode_dirty = false;
    s_ui.avatar_style = AVATAR_CLASSIC;
    s_ui.avatar_style_dirty = false;
    nvs_handle_t h;
    if (nvs_open(UI_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        uint8_t en = 1;
        if (nvs_get_u8(h, "night_en", &en) == ESP_OK) {
            s_ui.night_mode_enabled = (en != 0);
        }
        uint8_t av = (uint8_t)s_ui.avatar_style;
        if (nvs_get_u8(h, "avatar_style", &av) == ESP_OK && av < AVATAR_STYLE_COUNT) {
            s_ui.avatar_style = (avatar_style_t)av;
        }
        nvs_close(h);
    }
}

static void save_ui_prefs_nvs(void)
{
    bool save_night = s_ui.night_mode_dirty;
    bool save_avatar = s_ui.avatar_style_dirty;
    bool en = s_ui.night_mode_enabled;
    avatar_style_t av = s_ui.avatar_style;
    s_ui.night_mode_dirty = false;
    s_ui.avatar_style_dirty = false;
    nvs_handle_t h;
    if (nvs_open(UI_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        if (save_night) {
            nvs_set_u8(h, "night_en", en ? 1 : 0);
            ESP_LOGI(TAG, "Night Mode (00-08h) -> %s", en ? "ON" : "OFF");
        }
        if (save_avatar) {
            nvs_set_u8(h, "avatar_style", (uint8_t)av);
            ESP_LOGI(TAG, "Avatar style -> %s (%u)", avatar_style_name(av), (unsigned)av);
        }
        nvs_commit(h);
        nvs_close(h);
    }
}

static bool night_window_active(uint32_t *out_secs_until_end)
{
    if (!s_ui.night_mode_enabled) return false;
    time_t now = 0;
    time(&now);
    if (now < 1700000000) return false; // SNTP time not synced yet
    struct tm lt;
    localtime_r(&now, &lt);
    bool in_win = (lt.tm_hour >= UI_NIGHT_START_HOUR && lt.tm_hour < UI_NIGHT_END_HOUR);
    if (in_win && out_secs_until_end) {
        int cur_s = lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
        int end_s = UI_NIGHT_END_HOUR * 3600;
        int rem = end_s - cur_s;
        *out_secs_until_end = (rem > 0) ? (uint32_t)rem : 1U;
    }
    return in_win;
}

// Waits for motion_task to classify a wake-on-motion IRQ into a real gesture (pick-up/shake/turn-over)
// or return to WOM (nightstand bump). Returns true if the display should wake.
static bool verify_night_imu_wake(void)
{
    s_ui.motion_wake_pending = false;
    s_imu_wake_irq = true;
    if (s_motion_task) xTaskNotifyGive(s_motion_task);
    for (int i = 0; i < 80; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));
        if (s_touch_wake_pending || s_ui.motion_wake_pending) return true;
        if (i >= 4 && !s_imu_wake_irq && buddy_imu_get_mode() == BUDDY_IMU_MODE_WOM) return false;
    }
    return s_touch_wake_pending || s_ui.motion_wake_pending;
}

// Runs explicit Light Sleep chunks while Wi-Fi + Tailscale are suspended during Night Mode.
// Returns true if the AMOLED panel should wake immediately (touch, confirmed IMU, or USB).
static bool run_night_sleep_loop(int64_t last_sample_us)
{
    uint32_t rem_s = 0;
    night_window_active(&rem_s);
    ESP_LOGI(TAG, "Entering Night Mode light sleep (%lu s until %02d:00)",
             (unsigned long)rem_s, UI_NIGHT_END_HOUR);

    while (1) {
        // Catch any touch or IMU trigger that happened while suspending Wi-Fi/Tailscale or verifying.
        if (s_touch_wake_pending || s_ui.motion_wake_pending) {
            ESP_LOGI(TAG, "Night Mode woken by pending touch/motion");
            return true;
        }
        if (s_imu_wake_irq) {
            if (verify_night_imu_wake()) {
                ESP_LOGI(TAG, "Night Mode woken by pending IMU gesture");
                return true;
            }
        }

        // Enforce 240 s batlog cadence even across discarded IMU nightstand bumps.
        int64_t now_us = esp_timer_get_time();
        if ((now_us - last_sample_us) >= (int64_t)UI_NIGHT_SLEEP_CHUNK_S * 1000000LL) {
            buddy_batlog_sample_now();
            last_sample_us = now_us;
        }

        rem_s = 0;
        if (!night_window_active(&rem_s)) {
            ESP_LOGI(TAG, "Night Mode ended (%02d:00 schedule)", UI_NIGHT_END_HOUR);
            return false; // silent morning reconnect
        }

        buddy_power_status_t npwr = {0};
        if (buddy_power_is_ready() && buddy_power_read(&npwr) == ESP_OK && npwr.vbus_in) {
            ESP_LOGI(TAG, "Night Mode ended (USB plugged in)");
            return !s_ui.face_down;
        }

        // Ensure IMU is in WOM before arming GPIO17 sleep wakeup
        if (buddy_imu_is_ready() && buddy_imu_get_mode() != BUDDY_IMU_MODE_WOM) {
            if (s_motion_task) xTaskNotifyGive(s_motion_task);
            for (int i = 0; i < 12 && buddy_imu_get_mode() != BUDDY_IMU_MODE_WOM; i++) {
                vTaskDelay(pdMS_TO_TICKS(30));
            }
        }

        // Re-check pending wake flags right before sleeping so short taps/WoMs are never lost.
        if (s_touch_wake_pending || s_ui.motion_wake_pending) {
            return true;
        }
        if (s_imu_wake_irq) {
            continue;
        }

        int64_t next_sample_s = ((last_sample_us + (int64_t)UI_NIGHT_SLEEP_CHUNK_S * 1000000LL) -
                                 esp_timer_get_time() + 999999LL) / 1000000LL;
        if (next_sample_s < 1) next_sample_s = 1;
        uint32_t chunk_s = (rem_s < (uint32_t)next_sample_s) ? rem_s : (uint32_t)next_sample_s;
        if (chunk_s == 0) chunk_s = 1;

        buddy_night_wake_t why = buddy_board_night_light_sleep(chunk_s);
        if (why == BUDDY_NIGHT_WAKE_TOUCH) {
            ESP_LOGI(TAG, "Night Mode woken by touch");
            s_touch_wake_pending = true;
            return true;
        }
        if (why == BUDDY_NIGHT_WAKE_IMU) {
            if (verify_night_imu_wake()) {
                ESP_LOGI(TAG, "Night Mode woken by confirmed IMU gesture");
                return true;
            }
            // Nightstand tap: stay in Night Mode; top of loop handles remaining sample timer.
            continue;
        }
        if (why == BUDDY_NIGHT_WAKE_TIMER) {
            buddy_batlog_sample_now();
            last_sample_us = esp_timer_get_time();
            continue;
        }

        ESP_LOGW(TAG, "Night Mode sleep interrupted unexpectedly; resuming normal standby");
        return false;
    }
}

static void telemetry_task(void *arg)
{
    (void)arg;
    uint32_t fast_tick = 0;
    int64_t last_mood_save_us = esp_timer_get_time();
    int64_t panel_off_since_us = 0;
    int64_t night_retry_after_us = 0;
    bool night_pause_armed = false;
    bool force_slow = true;
    uint32_t last_seen_osv_seq = 0;
    uint32_t last_seen_msg_seq = 0;
    uint16_t sleeping_runs = 0;
    unsigned retry_wake = 0;

    while (1) {
        if (s_ui.night_mode_dirty || s_ui.avatar_style_dirty) {
            save_ui_prefs_nvs();
        }

        if (buddy_board_is_display_sleeping()) {
            if (panel_off_since_us == 0) {
                panel_off_since_us = esp_timer_get_time();
            }

            buddy_power_status_t pwr = {0};
            bool pwr_ok = buddy_power_is_ready() && (buddy_power_read(&pwr) == ESP_OK);
            bool on_battery = (pwr_ok && pwr.battery_connected && !pwr.vbus_in);

            buddy_ota_status_t ost = {0};
            buddy_ota_get_status(&ost);
            bool ota_active = (ost.state == BUDDY_OTA_FLASHING || ost.state == BUDDY_OTA_REBOOTING);
            buddy_ota_auto_tick(pwr_ok && pwr.vbus_in, pwr_ok ? pwr.battery_percent : -1,
                                !buddy_audio_is_busy());

            static EXT_RAM_BSS_ATTR buddy_osvaldo_status_t osv_chk;
            buddy_osvaldo_get_status(&osv_chk);
            bool osv_new_evt = (osv_chk.reachable && osv_chk.event_seq != last_seen_osv_seq);
            bool osv_active = (osv_chk.reachable && (osv_chk.running > 0 || osv_chk.waiting > 0));

            static EXT_RAM_BSS_ATTR buddy_msg_status_t msg_chk;
            buddy_msg_get_status(&msg_chk);
            bool msg_new_evt = (msg_chk.reachable && msg_chk.event_seq != last_seen_msg_seq);

            bool work_wake = buddy_work_wakes_panel(&sleeping_runs, osv_chk.reachable,
                                                     osv_chk.running, osv_chk.waiting, osv_new_evt) ||
                             msg_new_evt;
            // Face down it stays dark through USB power and Osvaldo activity; turning it
            // over (motion task) or touching it wakes it.
            bool face_down = s_ui.face_down;
            if (retry_wake || s_touch_wake_pending || s_ui.motion_wake_pending || (ota_active && !ost.automatic) ||
                (!face_down && (!on_battery || work_wake))) {
                if (night_pause_armed) {
                    night_pause_armed = false;
                    buddy_osvaldo_set_paused(false);
                    buddy_msg_set_paused(false);
                }
                panel_off_since_us = 0;
                unsigned wake = retry_wake | (s_touch_wake_pending ? WAKE_TOUCH : 0) |
                                (s_ui.motion_wake_pending ? WAKE_MOTION : 0) |
                                (work_wake && !face_down ? WAKE_T3 : 0) |
                                (!on_battery && !face_down ? WAKE_POWER : 0) |
                                (ota_active ? WAKE_OTA : 0);
                s_touch_wake_pending = false;
                s_ui.motion_wake_pending = false;
                s_ui.sleep_entered_us = 0;
                buddy_board_set_light_sleep_allowed(false);
                ui_set_telem_cpu_boost(!on_battery || ota_active);
                buddy_wifi_set_power_save(false);
                if (buddy_board_set_display_sleep(false) != ESP_OK) {
                    // The worker is still paused. A touch IRQ or T3 event may be one-shot.
                    retry_wake = wake;
                    vTaskDelay(pdMS_TO_TICKS(250));
                    continue;
                }
                retry_wake = 0;
                buddy_observe_panel(false, wake);
                if (s_motion_task) {
                    xTaskNotifyGive(s_motion_task);  // leave wake-on-motion right away
                }
                if (buddy_display_lock(250)) {
                    buddy_ui_pebble_wake(false);
                    buddy_ui_anim_boost(300);
                    lv_obj_invalidate(lv_screen_active());
                    buddy_display_unlock();
                }
                force_slow = true;
            } else {
                bool audio_busy = buddy_audio_is_busy() || buddy_audio_is_recording();
                buddy_wifi_portal_status_t pst = {0};
                buddy_wifi_portal_get_status(&pst);
                int64_t now_us = esp_timer_get_time();
                int64_t off_age_s = (now_us - panel_off_since_us) / 1000000LL;

                bool want_night = on_battery && !ota_active &&
                                  (face_down || (!osv_active && !osv_new_evt && !msg_new_evt)) &&
                                  !audio_busy && !pst.active &&
                                  night_window_active(NULL) &&
                                  (off_age_s >= UI_NIGHT_ENTER_DELAY_S) &&
                                  (now_us >= night_retry_after_us);

                if (want_night) {
                    if (!night_pause_armed) {
                        night_pause_armed = true;
                        buddy_osvaldo_set_paused(true);
                        buddy_msg_set_paused(true);
                    }
                    if (buddy_osvaldo_is_paused() && buddy_msg_is_paused()) {
                        buddy_board_set_light_sleep_allowed(false);
                        ui_set_telem_cpu_boost(false);
                        bool aborted_by_user = s_touch_wake_pending || s_ui.motion_wake_pending;
                        if (!aborted_by_user && buddy_tailscale_suspend() == ESP_OK) {
                            aborted_by_user = s_touch_wake_pending || s_ui.motion_wake_pending;
                            if (!aborted_by_user && buddy_wifi_suspend() == ESP_OK) {
                                vTaskDelay(pdMS_TO_TICKS(100));
                                buddy_batlog_sample_now();
                                bool wake_disp = run_night_sleep_loop(esp_timer_get_time());
                                buddy_wifi_resume();
                                buddy_tailscale_resume();
                                night_pause_armed = false;
                                buddy_osvaldo_set_paused(false);
                                buddy_msg_set_paused(false);
                                panel_off_since_us = esp_timer_get_time();
                                night_retry_after_us = 0;
                                if (wake_disp) {
                                    s_touch_wake_pending = true;
                                }
                                continue;
                            }
                        }
                        // User woke mid-suspend or suspend failed: restore cleanly
                        buddy_wifi_resume();
                        buddy_tailscale_resume();
                        night_pause_armed = false;
                        buddy_osvaldo_set_paused(false);
                        buddy_msg_set_paused(false);
                        if (!aborted_by_user) {
                            night_retry_after_us = esp_timer_get_time() + 60LL * 1000000LL;
                        }
                        continue;
                    }
                } else if (night_pause_armed) {
                    night_pause_armed = false;
                    buddy_osvaldo_set_paused(false);
                    buddy_msg_set_paused(false);
                }

                ui_set_telem_cpu_boost(false);
                buddy_wifi_set_power_save(true);
                if (!buddy_board_set_light_sleep_allowed(on_battery && !ota_active && !audio_busy)) {
                    s_touch_wake_pending = true;
                    continue;
                }
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(10000));
                continue;
            }
        }
        panel_off_since_us = 0;
        if (night_pause_armed) {
            night_pause_armed = false;
            buddy_osvaldo_set_paused(false);
            buddy_msg_set_paused(false);
        }

        bool want_imu = buddy_ui_diag_needs_imu();
        bool want_mic = buddy_ui_diag_needs_mic();
        bool fast_mode = want_imu || want_mic;

        buddy_imu_data_t imu = {0};
        bool imu_ok = false;
        // The motion task owns the IMU mode (FULL while Diag -> IMU is open)
        if (want_imu && buddy_imu_is_ready() && buddy_imu_get_mode() == BUDDY_IMU_MODE_FULL) {
            imu_ok = (buddy_imu_read(&imu) == ESP_OK);
        }

        buddy_mic_levels_t mic = {0};
        bool mic_ok = false;
        if (buddy_audio_is_ready()) {
            buddy_audio_set_mic_enabled(want_mic);
            if (want_mic) {
                mic_ok = (buddy_audio_sample_mic(&mic) == ESP_OK);
            }
        }

        bool update_slow = force_slow || !fast_mode || (fast_tick % 10 == 0);
        force_slow = false;

        buddy_power_status_t pwr = {0};
        bool pwr_ok = false;
        buddy_wifi_status_t wst = {0};
        buddy_ts_status_t tst = {0};
        buddy_ota_status_t ost = {0};
        static EXT_RAM_BSS_ATTR buddy_osvaldo_status_t osv;
        static EXT_RAM_BSS_ATTR buddy_msg_status_t msg;

        if (update_slow) {
            if (buddy_power_is_ready()) {
                pwr_ok = (buddy_power_read(&pwr) == ESP_OK);
            }
            buddy_wifi_get_status(&wst);
            buddy_tailscale_get_status(&tst);
            buddy_ota_get_status(&ost);
            buddy_osvaldo_get_status(&osv);
            buddy_msg_get_status(&msg);
        }

        bool ui_locked = false;
        bool ota_active = false;
        bool peb_sleeping = false;
        buddy_pebble_power_mode_t peb_power = PEBBLE_POWER_AWAKE;
        bool work_off = false;
        bool fps_active = false;
        bool shell_dimmed = false;
        bool low_batt = false;
        bool nobody_here = false;
        buddy_mood_t peb_mood = {0};
        bool peb_mood_ok = false;
        if (buddy_display_lock(50)) {
            ui_locked = true;
            if (update_slow) {
                size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
                size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024;
                update_ui_slow(&pwr, pwr_ok, &wst, &tst, &ost, &osv, &msg, free_int, free_psram);
                if (osv.reachable) last_seen_osv_seq = osv.event_seq;
                if (msg.reachable) last_seen_msg_seq = msg.event_seq;
            }
            if (imu_ok) {
                buddy_ui_diag_update_imu(&imu);
            }
            if (mic_ok) {
                buddy_ui_diag_update_mic(&mic);
            }
            ota_active = (ost.state == BUDDY_OTA_FLASHING || ost.state == BUDDY_OTA_REBOOTING);
            peb_sleeping = buddy_ui_pebble_is_sleeping();
            peb_power = buddy_ui_pebble_get_power_mode();
            work_off = buddy_ui_pebble_work_off_due();
            fps_active = buddy_ui_diag_is_fps_active();
            shell_dimmed = s_ui.shell_dimmed;
            low_batt = s_ui.low_battery;
            nobody_here = s_ui.active_scr == UI_SCR_PEBBLE && !buddy_plugin_tutorial_is_active() &&
                          lv_display_get_inactive_time(NULL) >= UI_NOBODY_HERE_MS;
            buddy_ui_pebble_observe(low_batt, ota_active);
            s_ui.peb_sleeping = peb_sleeping;
            s_ui.peb_power_mode = peb_power;
            if (update_slow) {
                buddy_ui_pebble_get_mood(&peb_mood);
                peb_mood_ok = true;
            }
            buddy_display_unlock();
        }

        if (peb_mood_ok && (esp_timer_get_time() - last_mood_save_us) >= UI_MOOD_SAVE_PERIOD_US) {
            last_mood_save_us = esp_timer_get_time();
            save_pebble_mood(&peb_mood, 0.02f);
        }

        if (update_slow && ui_locked) {
            buddy_ota_auto_tick(pwr_ok && pwr.vbus_in, pwr_ok ? pwr.battery_percent : -1,
                                nobody_here && !buddy_audio_is_busy());
            bool on_battery = (pwr_ok && pwr.battery_connected && !pwr.vbus_in);
            bool face_down = s_ui.face_down;
            bool deep_idle = peb_sleeping && (on_battery || face_down) && !ota_active;
            bool work_dim = (peb_power == PEBBLE_POWER_WORK_DIM);
            int64_t off_delay_s = face_down
                                      ? UI_FACE_DOWN_OFF_DELAY_S
                                      : (low_batt ? UI_PANEL_OFF_LOW_BATT_S : UI_PANEL_OFF_DELAY_S);
            // FreeRTOS already raises CPU frequency for runnable tasks. Keep the
            // short anim_boost, without holding a second lock for seconds after touch.
            bool need_cpu = !on_battery ? !deep_idle : (ota_active || fps_active || fast_mode);
            bool wifi_max_ps = deep_idle || (on_battery && !ota_active && (work_dim || shell_dimmed));
            ui_set_telem_cpu_boost(need_cpu);
            buddy_wifi_set_power_save(wifi_max_ps);

            bool unattended = work_off && on_battery && !face_down && !ota_active &&
                              osv.reachable && osv.running && !osv.waiting;
            if (deep_idle || unattended) {
                int64_t now_us = esp_timer_get_time();
                if (!unattended && s_ui.sleep_entered_us == 0) {
                    s_ui.sleep_entered_us = now_us;
                } else if (unattended || (now_us - s_ui.sleep_entered_us) >= off_delay_s * 1000000LL) {
                    s_touch_wake_pending = false;
                    s_ui.motion_wake_pending = false;
                    if (peb_mood_ok) {
                        save_pebble_mood(&peb_mood, 0.005f);
                    }
                    ui_set_telem_cpu_boost(false);
                    sleeping_runs = unattended ? osv.running : 0;
                    if (buddy_board_set_display_sleep(true) == ESP_OK) {
                        buddy_observe_panel(true, 0);
                        if (s_motion_task) xTaskNotifyGive(s_motion_task);
                    }
                    continue;
                }
            } else {
                s_ui.sleep_entered_us = 0;
            }
        }

        uint32_t delay_ms;
        if (fast_mode) {
            fast_tick++;
            delay_ms = 50;
        } else {
            fast_tick = 0;
            if (ota_active) {
                delay_ms = 250;
            } else if (peb_sleeping) {
                delay_ms = 3000;
            } else {
                delay_ms = 1000;
            }
        }

        if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(delay_ms)) > 0) {
            force_slow = true;
        }
    }
}

esp_err_t buddy_ui_start(void)
{
    if (!s_ui.boost_lock) {
        s_ui.boost_lock = xSemaphoreCreateMutex();
    }
    s_ui.telem_cpu_boost = true; // matches initial boot boost from buddy_board_init()
    load_ui_prefs_nvs();

    if (!buddy_display_lock(1000)) {
        ESP_LOGE(TAG, "Failed to acquire display lock");
        return ESP_ERR_TIMEOUT;
    }

    const buddy_board_caps_t *caps = buddy_board_get_caps();
    s_ui.user_brightness = caps ? caps->brightness_pct : 80;
    s_fade.target_bri_pct = s_ui.user_brightness;
    s_fade.cur_raw = bri_pct_to_raw(s_ui.user_brightness);
    s_fade.state = HW_FADE_IDLE;

    lv_obj_t *scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, COL_BG, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(scr, false);

    // 0. Full-screen Avatar companion face (Home view, pure AMOLED #000)
    buddy_ui_pebble_build(scr, on_pebble_action, on_pebble_power_changed);
    buddy_ui_avatar_set_style(s_ui.avatar_style);
    s_ui.pages[UI_SCR_PEBBLE] = NULL;

    // 1..N Full-screen Radial Menu & Watch-Grade Module Pages
    for (int i = 1; i < UI_SCR_COUNT; i++) {
        s_ui.pages[i] = lv_obj_create(scr);
        lv_obj_set_hidden(s_ui.pages[i], true);
    }

    build_bento_hub(s_ui.pages[UI_SCR_HUB]);
#if CONFIG_BUDDY_PLUGIN_T3
    build_t3_page(s_ui.pages[UI_SCR_T3]);
    buddy_ui_notify_build(s_ui.pages[UI_SCR_NOTIFY], on_back_smart);
#endif
#if CONFIG_BUDDY_PLUGIN_MESSAGES
    buddy_plugin_messages_build(s_ui.pages[UI_SCR_MESSAGES], on_msg_exit);
#endif
    build_avatar_page(s_ui.pages[UI_SCR_AVATAR]);
    build_system_page(s_ui.pages[UI_SCR_SYSTEM]);
    build_wifi_page(s_ui.pages[UI_SCR_WIFI]);
#if CONFIG_BUDDY_PLUGIN_TAILSCALE
    build_tailscale_page(s_ui.pages[UI_SCR_TAILSCALE]);
#endif
    build_ota_page(s_ui.pages[UI_SCR_OTA]);
    buddy_ui_diag_build(s_ui.pages[UI_SCR_DIAG], on_back_smart);

    build_modals(scr);
    navigate_to(UI_SCR_PEBBLE);
    s_ui.ui_ready = true;

    // Instant 240 MHz + 60 Hz boost on any touch contact
    for (lv_indev_t *indev = lv_indev_get_next(NULL); indev != NULL; indev = lv_indev_get_next(indev)) {
        lv_indev_add_event_cb(indev, on_indev_pressed_cb, LV_EVENT_PRESSED, NULL);
    }

    // Run LVGL display refresh at 30 Hz by default (Diag -> FPS raises it on demand)
    // and hook LV_EVENT_REFR_READY to complete hardware 0x51 dip-to-black fades.
    lv_display_t *disp = lv_display_get_default();
    if (disp) {
        lv_display_add_event_cb(disp, hw_fade_refr_ready_cb, LV_EVENT_REFR_READY, NULL);
        buddy_ui_set_refresh_period(33);
    }

    // Flush the first clean full frame into CO5300 GRAM while emitters are still at 0x00
    // (from s_co5300_init_cmds), then turn brightness on to avoid boot-time GRAM/white flash.
    lv_obj_invalidate(scr);
    lv_refr_now(NULL);
    vTaskDelay(pdMS_TO_TICKS(20));
    const bool quiet = buddy_ota_quiet_boot() && s_ui.active_scr == UI_SCR_PEBBLE;
    if (quiet) buddy_ui_pebble_doze();
    esp_err_t brightness_err = buddy_board_set_brightness(quiet ? UI_PEBBLE_DIM_BRI_PCT : s_ui.user_brightness);
    buddy_display_unlock();
    if (brightness_err != ESP_OK) return brightness_err;

    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(telemetry_task, "buddy_telem", 8192, NULL, 3, &s_telem_task, 0, MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ok = xTaskCreatePinnedToCore(telemetry_task, "buddy_telem", 6144, NULL, 3, &s_telem_task, 0);
    }
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to start telemetry task");
        return ESP_ERR_NO_MEM;
    }

    buddy_board_set_touch_wake_cb(on_touch_wake_isr);

    if (buddy_imu_is_ready()) {
        buddy_imu_set_wake_cb(on_imu_wake_isr);
        BaseType_t mok = xTaskCreatePinnedToCoreWithCaps(motion_task, "buddy_motion", 4096, NULL, 3,
                                                         &s_motion_task, 0, MALLOC_CAP_SPIRAM);
        if (mok != pdPASS) {
            ESP_LOGW(TAG, "Motion task not started (IMU gestures disabled)");
        }
    }
    buddy_osvaldo_register_wake_cb(buddy_ui_notify_telemetry);
    buddy_msg_register_wake_cb(buddy_ui_notify_telemetry);

    ESP_LOGI(TAG, "BuddyOS UI v3 started (4-way Pebble Gestures + Bento Hub + Split T3/Avisos)");
    return ESP_OK;
}
