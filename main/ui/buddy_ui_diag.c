#include "buddy_ui_diag.h"
#include "buddy_ui_common.h"

#include <stdio.h>
#include "esp_timer.h"
#include "buddy_batlog.h"
#include "buddy_perf.h"
#include "buddy_ui_pebble.h"

enum {
    DIAG_SUB_SYS = 0,
    DIAG_SUB_BAT,
    DIAG_SUB_IMU,
    DIAG_SUB_AUDIO,
    DIAG_SUB_TOUCH,
    DIAG_SUB_FPS,
    DIAG_SUB_COUNT,
    DIAG_SUB_MENU = DIAG_SUB_COUNT,
};

#define BAT_CHART_POINTS   120
#define BAT_CHART_WINDOW_S (6 * 3600)
#define FPS_ARENA_W        UI_CONTENT_W
#define FPS_ARENA_H        196
#define FPS_BALL_COUNT     8

typedef enum {
    FPS_MODE_SWEEP = 0,
    FPS_MODE_BOUNCE = 1,
    FPS_MODE_FULL = 2,
} fps_test_mode_t;

typedef struct {
    lv_obj_t *obj;
    float x, y;
    float vx, vy;
} fps_ball_t;

typedef struct {
    int64_t refr_start_us;
    int64_t flush_start_us;
    int64_t window_start_us;
    int64_t refr_sum_us;
    int64_t flush_sum_us;
    uint32_t frame_cnt;
    bool flushed_this_frame;
    float last_fps;
    float last_frame_ms;
    float last_flush_ms;
} fps_perf_t;

static struct {
    bool visible;
    uint32_t active_sub;
    lv_obj_t *menu_page;
    lv_obj_t *sub_pages[DIAG_SUB_COUNT];

    // Sys
    lv_obj_t *lbl_power_detail;
    lv_obj_t *lbl_mem_detail;
    lv_obj_t *lbl_brightness_val;
    lv_obj_t *bar_brightness;

    // Battery history
    lv_obj_t *lbl_bat_pct;
    lv_obj_t *lbl_bat_state;
    lv_obj_t *lbl_bat_rate;
    lv_obj_t *lbl_bat_foot;
    lv_obj_t *bat_chart;
    lv_chart_series_t *bat_series;
    uint32_t bat_gen;

    // IMU
    lv_obj_t *imu_puck;
    lv_obj_t *lbl_imu_angles;
    lv_obj_t *lbl_imu_accel;
    lv_obj_t *lbl_imu_gyro;

    // Audio
    lv_obj_t *bar_mic_l;
    lv_obj_t *bar_mic_r;
    lv_obj_t *lbl_mic_peak;
    lv_obj_t *lbl_vol_val;
    lv_obj_t *bar_vol;

    // Touch
    lv_obj_t *touch_pad;
    lv_obj_t *touch_dot;
    lv_obj_t *lbl_touch_coords;

    // FPS
    lv_obj_t *lbl_fps_big;
    lv_obj_t *lbl_fps_timing;
    lv_obj_t *lbl_fps_info;
    lv_obj_t *fps_arena;
    lv_obj_t *fps_ufo_fast;
    lv_obj_t *fps_ufo_med;
    lv_obj_t *fps_tear_bar;
    lv_obj_t *fps_mode_btns[3];
    lv_obj_t *fps_rate_btns[3];
    fps_ball_t fps_balls[FPS_BALL_COUNT];
    lv_timer_t *fps_timer;
} s_diag;

static fps_perf_t s_perf = {0};
static fps_test_mode_t s_fps_mode = FPS_MODE_SWEEP;
static uint32_t s_fps_rate_idx = 1;
static float s_sweep_x_fast = 0.0f;
static float s_sweep_x_med = 0.0f;
static float s_tear_x = 0.0f;
static float s_full_hue = 0.0f;
static int64_t s_fps_last_anim_us = 0;

static uint32_t s_refresh_ms = 33;

void buddy_ui_set_refresh_period(uint32_t period_ms)
{
    lv_display_t *disp = lv_display_get_default();
    lv_timer_t *timer = disp ? lv_display_get_refr_timer(disp) : NULL;
    if (timer) {
        lv_timer_set_period(timer, period_ms);
        s_refresh_ms = period_ms;
    }
}

static void sync_fps_timer_state(void)
{
    if (!s_diag.fps_timer) return;
    static bool s_fps_was_active = false;
    bool fps_active = s_diag.visible && (s_diag.active_sub == DIAG_SUB_FPS);
    if (s_diag.visible) {
        buddy_batlog_set_view(fps_active ? BUDDY_BATLOG_VIEW_DIAG_FPS
                                         : BUDDY_BATLOG_VIEW_DIAG);
    }

    if (fps_active) {
        s_fps_was_active = true;
        static const uint32_t periods_ms[3] = { 33, 16, 1 };
        uint32_t period = periods_ms[s_fps_rate_idx <= 2 ? s_fps_rate_idx : 1];
        buddy_ui_set_refresh_period(period);
        lv_timer_set_period(s_diag.fps_timer, period);

        int64_t now = esp_timer_get_time();
        s_fps_last_anim_us = now;
        s_perf.window_start_us = now;
        s_perf.frame_cnt = 0;
        s_perf.refr_sum_us = 0;
        s_perf.flush_sum_us = 0;
        lv_timer_resume(s_diag.fps_timer);
    } else {
        lv_timer_pause(s_diag.fps_timer);
        if (s_fps_was_active) {
            s_fps_was_active = false;
            buddy_ui_set_refresh_period(33);
        }
    }
}

static lv_obj_t *diag_page_for_idx(uint32_t idx)
{
    if (idx == DIAG_SUB_MENU) return s_diag.menu_page;
    if (idx < DIAG_SUB_COUNT) return s_diag.sub_pages[idx];
    return NULL;
}

static void select_sub_tab(uint32_t idx, bool animate)
{
    if (idx > DIAG_SUB_MENU) idx = DIAG_SUB_MENU;
    uint32_t prev = s_diag.active_sub;
    s_diag.active_sub = idx;

    if (idx == DIAG_SUB_BAT) {
        s_diag.bat_gen = UINT32_MAX; // force chart refresh on entry
    }
    sync_fps_timer_state();

    if (animate && s_diag.visible && prev != idx) {
        lv_obj_t *from = diag_page_for_idx(prev);
        lv_obj_t *to = diag_page_for_idx(idx);
        bool forward = (prev == DIAG_SUB_MENU && idx < DIAG_SUB_MENU);
        buddy_ui_slide_pages(from, to, forward);
    } else {
        if (s_diag.menu_page) {
            lv_anim_delete(s_diag.menu_page, NULL);
            lv_obj_set_pos(s_diag.menu_page, 0, 0);
            lv_obj_set_hidden(s_diag.menu_page, idx != DIAG_SUB_MENU);
        }
        for (uint32_t i = 0; i < DIAG_SUB_COUNT; i++) {
            if (s_diag.sub_pages[i]) {
                lv_anim_delete(s_diag.sub_pages[i], NULL);
                lv_obj_set_pos(s_diag.sub_pages[i], 0, 0);
                lv_obj_set_hidden(s_diag.sub_pages[i], i != idx);
            }
        }
    }

    buddy_ui_notify_telemetry();
}

static void on_diag_tile_clicked(lv_event_t *e)
{
    select_sub_tab((uint32_t)(uintptr_t)lv_event_get_user_data(e), true);
}

static void on_diag_sub_back(lv_event_t *e)
{
    (void)e;
    select_sub_tab(DIAG_SUB_MENU, true);
}

static lv_obj_t *create_badge(lv_obj_t *parent, const char *name, bool ok)
{
    lv_obj_t *pill = lv_obj_create(parent);
    lv_obj_set_height(pill, 44);
    lv_obj_set_flex_grow(pill, 1);
    lv_obj_set_style_bg_color(pill, ok ? lv_color_hex(0x0F2B23) : lv_color_hex(0x2F1518), 0);
    lv_obj_set_style_border_color(pill, ok ? COL_OK : COL_ERR, 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, 18, 0);
    lv_obj_set_style_pad_all(pill, 0, 0);
    lv_obj_set_scrollable(pill, false);

    lv_obj_t *lbl = lv_label_create(pill);
    lv_label_set_text_fmt(lbl, "%s %s", ok ? LV_SYMBOL_OK : LV_SYMBOL_CLOSE, name);
    lv_obj_set_style_text_color(lbl, ok ? COL_OK : COL_ERR, 0);
    lv_obj_set_style_text_font(lbl, UI_FONT_SMALL, 0);
    lv_obj_center(lbl);
    return pill;
}

static void on_diag_bri_step(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    const buddy_board_caps_t *caps = buddy_board_get_caps();
    int v = (caps ? caps->brightness_pct : 80) + delta;
    if (v < 10) v = 10;
    if (v > 100) v = 100;
    buddy_ui_set_user_brightness(v);
    if (s_diag.lbl_brightness_val) {
        lv_label_set_text_fmt(s_diag.lbl_brightness_val, "%d%%", v);
    }
    if (s_diag.bar_brightness) {
        buddy_ui_anim_boost(160);
        lv_bar_set_value(s_diag.bar_brightness, v, LV_ANIM_ON);
    }
}

static void on_diag_vol_step(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int v = buddy_audio_get_volume() + delta;
    if (v < 0) v = 0;
    if (v > 100) v = 100;
    buddy_audio_set_volume(v);
    if (s_diag.lbl_vol_val) {
        lv_label_set_text_fmt(s_diag.lbl_vol_val, "%d%%", v);
    }
    if (s_diag.bar_vol) {
        buddy_ui_anim_boost(160);
        lv_bar_set_value(s_diag.bar_vol, v, LV_ANIM_ON);
    }
}

static void on_diag_chime_clicked(lv_event_t *e)
{
    (void)e;
    buddy_audio_play_chime();
}

static void on_touch_pad_event(lv_event_t *e)
{
    (void)e;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;

    lv_point_t pt;
    lv_indev_get_point(indev, &pt);

    lv_area_t area;
    lv_obj_get_coords(s_diag.touch_pad, &area);

    int32_t lx = pt.x - area.x1;
    int32_t ly = pt.y - area.y1;
    int32_t w = lv_area_get_width(&area);
    int32_t h = lv_area_get_height(&area);

    if (lx < 16) lx = 16;
    if (lx > w - 16) lx = w - 16;
    if (ly < 16) ly = 16;
    if (ly > h - 16) ly = h - 16;

    lv_obj_set_pos(s_diag.touch_dot, lx - 16, ly - 16);
    lv_obj_set_hidden(s_diag.touch_dot, false);
    lv_label_set_text_fmt(s_diag.lbl_touch_coords, "X=%d   Y=%d", (int)pt.x, (int)pt.y);
}

static void fps_disp_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    int64_t now = esp_timer_get_time();

    switch (code) {
        case LV_EVENT_REFR_START:
            s_perf.refr_start_us = now;
            s_perf.flushed_this_frame = false;
            break;
        case LV_EVENT_FLUSH_START:
            s_perf.flushed_this_frame = true;
            s_perf.flush_start_us = now;
            break;
        case LV_EVENT_FLUSH_WAIT_START:
            s_perf.flush_start_us = now;
            break;
        case LV_EVENT_FLUSH_FINISH:
        case LV_EVENT_FLUSH_WAIT_FINISH:
            if (s_perf.flush_start_us > 0) {
                s_perf.flush_sum_us += (now - s_perf.flush_start_us);
                s_perf.flush_start_us = 0;
            }
            break;
        case LV_EVENT_REFR_READY:
            if (s_perf.flushed_this_frame) {
                buddy_perf_frame(now, now - s_perf.refr_start_us, s_refresh_ms,
                                 buddy_ui_pebble_confetti_active(), buddy_ui_diag_is_fps_active());
                s_perf.refr_sum_us += (now - s_perf.refr_start_us);
                s_perf.frame_cnt++;
                if (s_perf.window_start_us == 0) {
                    s_perf.window_start_us = now;
                }
                int64_t dt_us = now - s_perf.window_start_us;
                if (dt_us >= 500000) {
                    s_perf.last_fps = (float)s_perf.frame_cnt * 1000000.0f / (float)dt_us;
                    s_perf.last_frame_ms = (float)s_perf.refr_sum_us / ((float)s_perf.frame_cnt * 1000.0f);
                    s_perf.last_flush_ms = (float)s_perf.flush_sum_us / ((float)s_perf.frame_cnt * 1000.0f);
                    s_perf.window_start_us = now;
                    s_perf.frame_cnt = 0;
                    s_perf.refr_sum_us = 0;
                    s_perf.flush_sum_us = 0;
                }
            }
            break;
        default:
            break;
    }
}

static void fps_update_mode_ui(void)
{
    static const char *mode_names[3] = { "Sweep", "Bounce", "Full" };
    static const char *rate_names[3] = { "30 Hz", "60 Hz", "MAX" };

    for (int i = 0; i < 3; i++) {
        if (s_diag.fps_mode_btns[i]) {
            lv_obj_set_state(s_diag.fps_mode_btns[i], LV_STATE_CHECKED, (uint32_t)i == (uint32_t)s_fps_mode);
        }
        if (s_diag.fps_rate_btns[i]) {
            lv_obj_set_state(s_diag.fps_rate_btns[i], LV_STATE_CHECKED, (uint32_t)i == s_fps_rate_idx);
        }
    }

    bool show_sweep = (s_fps_mode == FPS_MODE_SWEEP);
    bool show_bounce = (s_fps_mode == FPS_MODE_BOUNCE);
    bool show_full = (s_fps_mode == FPS_MODE_FULL);

    lv_obj_set_hidden(s_diag.fps_ufo_fast, !show_sweep);
    lv_obj_set_hidden(s_diag.fps_ufo_med, !show_sweep);
    lv_obj_set_hidden(s_diag.fps_tear_bar, !(show_sweep || show_full));

    for (int i = 0; i < FPS_BALL_COUNT; i++) {
        lv_obj_set_hidden(s_diag.fps_balls[i].obj, !show_bounce);
    }

    if (!show_full) {
        lv_obj_set_style_bg_color(s_diag.fps_arena, lv_color_hex(0x06090F), 0);
    }

    if (s_diag.lbl_fps_info) {
        lv_label_set_text_fmt(s_diag.lbl_fps_info, "%s  " LV_SYMBOL_BULLET "  %s",
                              mode_names[s_fps_mode], rate_names[s_fps_rate_idx]);
    }
}

static void fps_apply_rate(uint32_t rate_idx)
{
    static const uint32_t periods_ms[3] = { 33, 16, 1 };
    if (rate_idx > 2) rate_idx = 1;
    s_fps_rate_idx = rate_idx;

    uint32_t period = periods_ms[rate_idx];
    buddy_ui_set_refresh_period(period);
    if (s_diag.fps_timer) {
        lv_timer_set_period(s_diag.fps_timer, period);
    }

    int64_t now = esp_timer_get_time();
    s_perf.window_start_us = now;
    s_perf.frame_cnt = 0;
    s_perf.refr_sum_us = 0;
    s_perf.flush_sum_us = 0;

    fps_update_mode_ui();
}

static void on_fps_mode_clicked(lv_event_t *e)
{
    s_fps_mode = (fps_test_mode_t)(uintptr_t)lv_event_get_user_data(e);
    int64_t now = esp_timer_get_time();
    s_perf.window_start_us = now;
    s_perf.frame_cnt = 0;
    s_perf.refr_sum_us = 0;
    s_perf.flush_sum_us = 0;
    fps_update_mode_ui();
}

static void on_fps_rate_clicked(lv_event_t *e)
{
    fps_apply_rate((uint32_t)(uintptr_t)lv_event_get_user_data(e));
}

static void fps_anim_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (!s_diag.visible || s_diag.active_sub != DIAG_SUB_FPS) return;

    int64_t now = esp_timer_get_time();
    float dt = (s_fps_last_anim_us > 0) ? (float)(now - s_fps_last_anim_us) / 1000000.0f : 0.016f;
    s_fps_last_anim_us = now;
    if (dt > 0.1f) dt = 0.1f;

    const float arena_w = (float)(FPS_ARENA_W - 2);
    const float arena_h = (float)(FPS_ARENA_H - 2);

    if (s_fps_mode == FPS_MODE_SWEEP) {
        s_sweep_x_fast += 420.0f * dt;
        if (s_sweep_x_fast > arena_w) s_sweep_x_fast -= (arena_w + 40.0f);

        s_sweep_x_med += 240.0f * dt;
        if (s_sweep_x_med > arena_w) s_sweep_x_med -= (arena_w + 40.0f);

        s_tear_x += 340.0f * dt;
        if (s_tear_x > arena_w) s_tear_x -= (arena_w + 8.0f);

        lv_obj_set_pos(s_diag.fps_ufo_fast, (int32_t)s_sweep_x_fast, 24);
        lv_obj_set_pos(s_diag.fps_ufo_med, (int32_t)s_sweep_x_med, 122);
        lv_obj_set_pos(s_diag.fps_tear_bar, (int32_t)s_tear_x, 8);
    } else if (s_fps_mode == FPS_MODE_BOUNCE) {
        for (int i = 0; i < FPS_BALL_COUNT; i++) {
            fps_ball_t *b = &s_diag.fps_balls[i];
            b->x += b->vx * dt;
            b->y += b->vy * dt;
            if (b->x < 4.0f) { b->x = 4.0f; b->vx = -b->vx; }
            else if (b->x > arena_w - 30.0f) { b->x = arena_w - 30.0f; b->vx = -b->vx; }
            if (b->y < 4.0f) { b->y = 4.0f; b->vy = -b->vy; }
            else if (b->y > arena_h - 30.0f) { b->y = arena_h - 30.0f; b->vy = -b->vy; }
            lv_obj_set_pos(b->obj, (int32_t)b->x, (int32_t)b->y);
        }
    } else if (s_fps_mode == FPS_MODE_FULL) {
        s_full_hue += 120.0f * dt;
        if (s_full_hue >= 360.0f) s_full_hue -= 360.0f;
        lv_color_t c = lv_color_hsv_to_rgb((uint16_t)s_full_hue, 80, 65);
        lv_obj_set_style_bg_color(s_diag.fps_arena, c, 0);

        s_tear_x += 340.0f * dt;
        if (s_tear_x > arena_w) s_tear_x -= (arena_w + 8.0f);
        lv_obj_set_pos(s_diag.fps_tear_bar, (int32_t)s_tear_x, 8);

        lv_obj_invalidate(lv_screen_active());
    }

    static int64_t last_lbl_us = 0;
    if (now - last_lbl_us >= 250000) {
        last_lbl_us = now;
        int fps_int = (int)(s_perf.last_fps + 0.5f);
        lv_label_set_text_fmt(s_diag.lbl_fps_big, "%d", fps_int);
        lv_color_t fps_col = (fps_int >= 55) ? COL_OK : ((fps_int >= 30) ? COL_WARN : COL_ERR);
        lv_obj_set_style_text_color(s_diag.lbl_fps_big, fps_col, 0);

        char tbuf[64];
        snprintf(tbuf, sizeof(tbuf), "%.1f ms  /  %.1f ms",
                 s_perf.last_frame_ms, s_perf.last_flush_ms);
        lv_label_set_text(s_diag.lbl_fps_timing, tbuf);
    }
}

static lv_obj_t *create_ufo_block(lv_obj_t *parent, lv_color_t color)
{
    lv_obj_t *blk = lv_obj_create(parent);
    lv_obj_set_size(blk, 42, 44);
    lv_obj_set_style_bg_color(blk, color, 0);
    lv_obj_set_style_bg_opa(blk, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(blk, 0, 0);
    lv_obj_set_style_radius(blk, 10, 0);
    lv_obj_set_style_pad_all(blk, 0, 0);
    lv_obj_set_scrollable(blk, false);

    lv_obj_t *core = lv_obj_create(blk);
    lv_obj_set_size(core, 6, 30);
    lv_obj_set_style_bg_color(core, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(core, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(core, 0, 0);
    lv_obj_set_style_radius(core, 3, 0);
    lv_obj_center(core);
    return blk;
}

static lv_obj_t *create_stepper_row(lv_obj_t *parent, int init_val, lv_obj_t **out_bar,
                                    lv_event_cb_t step_cb, int step_amt)
{
    lv_obj_t *row = lv_obj_create(parent);
    lv_obj_set_size(row, LV_PCT(100), 64);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_scrollable(row, false);

    lv_obj_t *btn_m = buddy_ui_create_action_btn(row, "-", COL_SURFACE_HI, COL_TEXT,
                                                 step_cb, (void *)(intptr_t)(-step_amt));
    lv_obj_set_size(btn_m, 72, 60);
    lv_obj_set_style_text_font(lv_obj_get_child(btn_m, 0), UI_FONT_BIG, 0);

    lv_obj_t *bar = lv_bar_create(row);
    lv_obj_set_flex_grow(bar, 1);
    lv_obj_set_height(bar, 24);
    lv_bar_set_range(bar, 0, 100);
    lv_bar_set_value(bar, init_val, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(bar, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(bar, 12, LV_PART_MAIN);
    lv_obj_set_style_radius(bar, 12, LV_PART_INDICATOR);
    lv_obj_set_style_anim_duration(bar, 140, 0);
    if (out_bar) *out_bar = bar;

    lv_obj_t *btn_p = buddy_ui_create_action_btn(row, "+", COL_SURFACE_HI, COL_TEXT,
                                                 step_cb, (void *)(intptr_t)(step_amt));
    lv_obj_set_size(btn_p, 72, 60);
    lv_obj_set_style_text_font(lv_obj_get_child(btn_p, 0), UI_FONT_BIG, 0);

    return row;
}

static void build_sys_sub(lv_obj_t *body)
{
    const buddy_board_caps_t *caps = buddy_board_get_caps();

    lv_obj_t *row1 = lv_obj_create(body);
    lv_obj_set_size(row1, LV_PCT(100), 46);
    lv_obj_set_style_bg_opa(row1, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row1, 0, 0);
    lv_obj_set_style_pad_all(row1, 0, 0);
    lv_obj_set_flex_flow(row1, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row1, 10, 0);
    lv_obj_set_scrollable(row1, false);
    create_badge(row1, "AMOLED", caps->display_ok);
    create_badge(row1, "PMU", caps->power_ok);

    lv_obj_t *row2 = lv_obj_create(body);
    lv_obj_set_size(row2, LV_PCT(100), 46);
    lv_obj_set_style_bg_opa(row2, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row2, 0, 0);
    lv_obj_set_style_pad_all(row2, 0, 0);
    lv_obj_set_flex_flow(row2, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(row2, 10, 0);
    lv_obj_set_scrollable(row2, false);
    create_badge(row2, "IMU", caps->imu_ok);
    create_badge(row2, "AUDIO", caps->audio_ok);

    lv_obj_t *pwr_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(pwr_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(pwr_card, 8, 0);
    lv_obj_t *pwr_title = lv_label_create(pwr_card);
    lv_label_set_text(pwr_title, "POWER (AXP2101)");
    lv_obj_set_style_text_color(pwr_title, COL_MUTED, 0);
    lv_obj_set_style_text_font(pwr_title, UI_FONT_CAPTION, 0);

    s_diag.lbl_power_detail = lv_label_create(pwr_card);
    lv_label_set_text(s_diag.lbl_power_detail, "Leyendo PMU...");
    lv_obj_set_style_text_color(s_diag.lbl_power_detail, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_power_detail, UI_FONT_SMALL, 0);

    lv_obj_t *mem_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(mem_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(mem_card, 8, 0);
    lv_obj_t *mem_title = lv_label_create(mem_card);
    lv_label_set_text(mem_title, "MEMORIA (ESP32-S3R8)");
    lv_obj_set_style_text_color(mem_title, COL_MUTED, 0);
    lv_obj_set_style_text_font(mem_title, UI_FONT_CAPTION, 0);

    s_diag.lbl_mem_detail = lv_label_create(mem_card);
    lv_label_set_text(s_diag.lbl_mem_detail, "Midiendo heap...");
    lv_obj_set_style_text_color(s_diag.lbl_mem_detail, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_mem_detail, UI_FONT_SMALL, 0);

    lv_obj_t *bri_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(bri_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(bri_card, 12, 0);

    lv_obj_t *bhdr = lv_obj_create(bri_card);
    lv_obj_set_size(bhdr, LV_PCT(100), 30);
    lv_obj_set_style_bg_opa(bhdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bhdr, 0, 0);
    lv_obj_set_style_pad_all(bhdr, 0, 0);
    lv_obj_set_scrollable(bhdr, false);

    lv_obj_t *bri_title = lv_label_create(bhdr);
    lv_label_set_text(bri_title, "Brillo AMOLED");
    lv_obj_set_style_text_color(bri_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(bri_title, UI_FONT_BODY, 0);
    lv_obj_align(bri_title, LV_ALIGN_LEFT_MID, 0, 0);

    s_diag.lbl_brightness_val = lv_label_create(bhdr);
    lv_label_set_text_fmt(s_diag.lbl_brightness_val, "%d%%", caps->brightness_pct);
    lv_obj_set_style_text_color(s_diag.lbl_brightness_val, COL_OK, 0);
    lv_obj_set_style_text_font(s_diag.lbl_brightness_val, UI_FONT_TITLE, 0);
    lv_obj_align(s_diag.lbl_brightness_val, LV_ALIGN_RIGHT_MID, 0, 0);

    create_stepper_row(bri_card, caps->brightness_pct, &s_diag.bar_brightness, on_diag_bri_step, 15);
}

static void build_bat_sub(lv_obj_t *body)
{
    lv_obj_t *sum = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(sum, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(sum, 6, 0);

    lv_obj_t *top = lv_obj_create(sum);
    lv_obj_set_size(top, LV_PCT(100), 48);
    lv_obj_set_style_bg_opa(top, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(top, 0, 0);
    lv_obj_set_style_pad_all(top, 0, 0);
    lv_obj_set_scrollable(top, false);

    s_diag.lbl_bat_pct = lv_label_create(top);
    lv_label_set_text(s_diag.lbl_bat_pct, "--%");
    lv_obj_set_style_text_color(s_diag.lbl_bat_pct, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_bat_pct, UI_FONT_HERO, 0);
    lv_obj_align(s_diag.lbl_bat_pct, LV_ALIGN_LEFT_MID, 0, 0);

    s_diag.lbl_bat_state = lv_label_create(top);
    lv_label_set_text(s_diag.lbl_bat_state, "Midiendo...");
    lv_obj_set_style_text_color(s_diag.lbl_bat_state, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_diag.lbl_bat_state, UI_FONT_SMALL, 0);
    lv_obj_align(s_diag.lbl_bat_state, LV_ALIGN_RIGHT_MID, 0, 0);

    s_diag.lbl_bat_rate = lv_label_create(sum);
    lv_label_set_text(s_diag.lbl_bat_rate, "Recolectando muestras...");
    lv_obj_set_style_text_color(s_diag.lbl_bat_rate, COL_ACCENT_SOFT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_bat_rate, UI_FONT_SMALL, 0);

    lv_obj_t *hist = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(hist, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(hist, 10, 0);

    lv_obj_t *ht = lv_label_create(hist);
    lv_label_set_text(ht, "ULTIMAS 6 HORAS (%)");
    lv_obj_set_style_text_color(ht, COL_MUTED, 0);
    lv_obj_set_style_text_font(ht, UI_FONT_CAPTION, 0);

    s_diag.bat_chart = lv_chart_create(hist);
    lv_obj_set_size(s_diag.bat_chart, LV_PCT(100), 154);
    lv_chart_set_type(s_diag.bat_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_axis_range(s_diag.bat_chart, LV_CHART_AXIS_PRIMARY_Y, 0, 100);
    lv_chart_set_point_count(s_diag.bat_chart, BAT_CHART_POINTS);
    lv_chart_set_div_line_count(s_diag.bat_chart, 5, 0);
    lv_chart_set_update_mode(s_diag.bat_chart, LV_CHART_UPDATE_MODE_SHIFT);
    lv_obj_set_style_bg_color(s_diag.bat_chart, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_diag.bat_chart, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_diag.bat_chart, 0, 0);
    lv_obj_set_style_radius(s_diag.bat_chart, 12, 0);
    lv_obj_set_style_pad_all(s_diag.bat_chart, 8, 0);
    lv_obj_set_style_line_color(s_diag.bat_chart, COL_BORDER, LV_PART_MAIN);
    lv_obj_set_style_line_width(s_diag.bat_chart, 3, LV_PART_ITEMS);
    lv_obj_set_style_width(s_diag.bat_chart, 0, LV_PART_INDICATOR);
    lv_obj_set_style_height(s_diag.bat_chart, 0, LV_PART_INDICATOR);
    s_diag.bat_series = lv_chart_add_series(s_diag.bat_chart, COL_OK, LV_CHART_AXIS_PRIMARY_Y);
    lv_chart_set_all_values(s_diag.bat_chart, s_diag.bat_series, LV_CHART_POINT_NONE);

    s_diag.lbl_bat_foot = lv_label_create(hist);
    lv_label_set_text(s_diag.lbl_bat_foot, "");
    lv_obj_set_style_text_color(s_diag.lbl_bat_foot, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_diag.lbl_bat_foot, UI_FONT_CAPTION, 0);
}

static void build_imu_sub(lv_obj_t *body)
{
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    lv_obj_t *arena = lv_obj_create(body);
    lv_obj_set_size(arena, 184, 184);
    lv_obj_set_style_radius(arena, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(arena, COL_SURFACE, 0);
    lv_obj_set_style_border_color(arena, COL_BORDER, 0);
    lv_obj_set_style_border_width(arena, 2, 0);
    lv_obj_set_style_pad_all(arena, 0, 0);
    lv_obj_set_scrollable(arena, false);

    lv_obj_t *ring = lv_obj_create(arena);
    lv_obj_set_size(ring, 56, 56);
    lv_obj_set_style_radius(ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(ring, COL_BORDER, 0);
    lv_obj_set_style_border_width(ring, 1, 0);
    lv_obj_center(ring);

    s_diag.imu_puck = lv_obj_create(arena);
    lv_obj_set_size(s_diag.imu_puck, 30, 30);
    lv_obj_set_style_radius(s_diag.imu_puck, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_diag.imu_puck, COL_ACCENT, 0);
    lv_obj_set_style_border_width(s_diag.imu_puck, 0, 0);
    lv_obj_center(s_diag.imu_puck);

    lv_obj_t *info_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(info_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info_card, 8, 0);

    s_diag.lbl_imu_angles = lv_label_create(info_card);
    lv_label_set_text(s_diag.lbl_imu_angles, "Pitch --  Roll --");
    lv_obj_set_style_text_color(s_diag.lbl_imu_angles, COL_ACCENT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_imu_angles, UI_FONT_BODY, 0);

    s_diag.lbl_imu_accel = lv_label_create(info_card);
    lv_label_set_text(s_diag.lbl_imu_accel, "Accel: --");
    lv_obj_set_style_text_color(s_diag.lbl_imu_accel, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_imu_accel, UI_FONT_SMALL, 0);

    s_diag.lbl_imu_gyro = lv_label_create(info_card);
    lv_label_set_text(s_diag.lbl_imu_gyro, "Gyro: --");
    lv_obj_set_style_text_color(s_diag.lbl_imu_gyro, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_diag.lbl_imu_gyro, UI_FONT_SMALL, 0);
}

static void build_audio_sub(lv_obj_t *body)
{
    lv_obj_t *mic_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(mic_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(mic_card, 12, 0);

    lv_obj_t *mhdr = lv_obj_create(mic_card);
    lv_obj_set_size(mhdr, LV_PCT(100), 28);
    lv_obj_set_style_bg_opa(mhdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(mhdr, 0, 0);
    lv_obj_set_style_pad_all(mhdr, 0, 0);
    lv_obj_set_scrollable(mhdr, false);

    lv_obj_t *mic_title = lv_label_create(mhdr);
    lv_label_set_text(mic_title, "MICROFONOS (ES7210)");
    lv_obj_set_style_text_color(mic_title, COL_MUTED, 0);
    lv_obj_set_style_text_font(mic_title, UI_FONT_CAPTION, 0);
    lv_obj_align(mic_title, LV_ALIGN_LEFT_MID, 0, 0);

    s_diag.lbl_mic_peak = lv_label_create(mhdr);
    lv_label_set_text(s_diag.lbl_mic_peak, "Peak 0");
    lv_obj_set_style_text_color(s_diag.lbl_mic_peak, COL_OK, 0);
    lv_obj_set_style_text_font(s_diag.lbl_mic_peak, UI_FONT_SMALL, 0);
    lv_obj_align(s_diag.lbl_mic_peak, LV_ALIGN_RIGHT_MID, 0, 0);

    s_diag.bar_mic_l = lv_bar_create(mic_card);
    lv_obj_set_size(s_diag.bar_mic_l, LV_PCT(100), 22);
    lv_bar_set_range(s_diag.bar_mic_l, 0, 100);
    lv_obj_set_style_bg_color(s_diag.bar_mic_l, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_diag.bar_mic_l, COL_OK, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_diag.bar_mic_l, 11, LV_PART_MAIN);
    lv_obj_set_style_radius(s_diag.bar_mic_l, 11, LV_PART_INDICATOR);

    s_diag.bar_mic_r = lv_bar_create(mic_card);
    lv_obj_set_size(s_diag.bar_mic_r, LV_PCT(100), 22);
    lv_bar_set_range(s_diag.bar_mic_r, 0, 100);
    lv_obj_set_style_bg_color(s_diag.bar_mic_r, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_diag.bar_mic_r, COL_ACCENT, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_diag.bar_mic_r, 11, LV_PART_MAIN);
    lv_obj_set_style_radius(s_diag.bar_mic_r, 11, LV_PART_INDICATOR);

    lv_obj_t *spk_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(spk_card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(spk_card, 14, 0);

    lv_obj_t *shdr = lv_obj_create(spk_card);
    lv_obj_set_size(shdr, LV_PCT(100), 30);
    lv_obj_set_style_bg_opa(shdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(shdr, 0, 0);
    lv_obj_set_style_pad_all(shdr, 0, 0);
    lv_obj_set_scrollable(shdr, false);

    lv_obj_t *spk_title = lv_label_create(shdr);
    lv_label_set_text(spk_title, "Volumen");
    lv_obj_set_style_text_color(spk_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(spk_title, UI_FONT_BODY, 0);
    lv_obj_align(spk_title, LV_ALIGN_LEFT_MID, 0, 0);

    s_diag.lbl_vol_val = lv_label_create(shdr);
    lv_label_set_text_fmt(s_diag.lbl_vol_val, "%d%%", buddy_audio_get_volume());
    lv_obj_set_style_text_color(s_diag.lbl_vol_val, COL_OK, 0);
    lv_obj_set_style_text_font(s_diag.lbl_vol_val, UI_FONT_TITLE, 0);
    lv_obj_align(s_diag.lbl_vol_val, LV_ALIGN_RIGHT_MID, 0, 0);

    create_stepper_row(spk_card, buddy_audio_get_volume(), &s_diag.bar_vol, on_diag_vol_step, 10);

    lv_obj_t *btn = buddy_ui_create_action_btn(spk_card, LV_SYMBOL_AUDIO "  Probar sonido",
                                                COL_ACCENT, COL_BG, on_diag_chime_clicked, NULL);
    lv_obj_set_size(btn, LV_PCT(100), 62);
}

static void build_touch_sub(lv_obj_t *body)
{
    lv_obj_set_scrollable(body, false);

    lv_obj_t *swatch_row = lv_obj_create(body);
    lv_obj_set_size(swatch_row, LV_PCT(100), 34);
    lv_obj_set_style_bg_opa(swatch_row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(swatch_row, 0, 0);
    lv_obj_set_style_pad_all(swatch_row, 0, 0);
    lv_obj_set_flex_flow(swatch_row, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_column(swatch_row, 8, 0);
    lv_obj_set_scrollable(swatch_row, false);

    const uint32_t colors[6] = { 0xFF0000, 0x00FF00, 0x0066FF, 0x22D3EE, 0xFFFFFF, 0x000000 };
    for (int i = 0; i < 6; i++) {
        lv_obj_t *sw = lv_obj_create(swatch_row);
        lv_obj_set_height(sw, 30);
        lv_obj_set_flex_grow(sw, 1);
        lv_obj_set_style_bg_color(sw, lv_color_hex(colors[i]), 0);
        lv_obj_set_style_border_color(sw, COL_BORDER, 0);
        lv_obj_set_style_border_width(sw, 1, 0);
        lv_obj_set_style_radius(sw, 8, 0);
        lv_obj_set_scrollable(sw, false);
    }

    s_diag.lbl_touch_coords = lv_label_create(body);
    lv_label_set_text(s_diag.lbl_touch_coords, "Toca o arrastra abajo");
    lv_obj_set_style_text_color(s_diag.lbl_touch_coords, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_diag.lbl_touch_coords, UI_FONT_SMALL, 0);

    s_diag.touch_pad = buddy_ui_create_card(body, LV_PCT(100), 258);
    lv_obj_set_style_pad_all(s_diag.touch_pad, 0, 0);
    lv_obj_set_clickable(s_diag.touch_pad, true);
    lv_obj_add_event_cb(s_diag.touch_pad, on_touch_pad_event, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(s_diag.touch_pad, on_touch_pad_event, LV_EVENT_PRESSING, NULL);

    s_diag.touch_dot = lv_obj_create(s_diag.touch_pad);
    lv_obj_set_size(s_diag.touch_dot, 32, 32);
    lv_obj_set_style_radius(s_diag.touch_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_diag.touch_dot, COL_ACCENT, 0);
    lv_obj_set_style_border_color(s_diag.touch_dot, COL_OK, 0);
    lv_obj_set_style_border_width(s_diag.touch_dot, 3, 0);
    lv_obj_set_hidden(s_diag.touch_dot, true);
    lv_obj_set_clickable(s_diag.touch_dot, false);
}

static void build_fps_sub(lv_obj_t *body)
{
    lv_obj_t *metrics = buddy_ui_create_card(body, LV_PCT(100), 78);
    lv_obj_set_style_pad_hor(metrics, 16, 0);
    lv_obj_set_style_pad_ver(metrics, 8, 0);

    s_diag.lbl_fps_big = lv_label_create(metrics);
    lv_label_set_text(s_diag.lbl_fps_big, "--");
    lv_obj_set_style_text_color(s_diag.lbl_fps_big, COL_OK, 0);
    lv_obj_set_style_text_font(s_diag.lbl_fps_big, UI_FONT_HERO, 0);
    lv_obj_align(s_diag.lbl_fps_big, LV_ALIGN_LEFT_MID, 0, 0);

    lv_obj_t *fps_unit = lv_label_create(metrics);
    lv_label_set_text(fps_unit, "FPS");
    lv_obj_set_style_text_color(fps_unit, COL_MUTED, 0);
    lv_obj_set_style_text_font(fps_unit, UI_FONT_SMALL, 0);
    lv_obj_align(fps_unit, LV_ALIGN_LEFT_MID, 84, 6);

    s_diag.lbl_fps_timing = lv_label_create(metrics);
    lv_label_set_text(s_diag.lbl_fps_timing, "-- ms / -- ms");
    lv_obj_set_style_text_color(s_diag.lbl_fps_timing, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_diag.lbl_fps_timing, UI_FONT_SMALL, 0);
    lv_obj_align(s_diag.lbl_fps_timing, LV_ALIGN_TOP_RIGHT, 0, 4);

    s_diag.lbl_fps_info = lv_label_create(metrics);
    lv_label_set_text(s_diag.lbl_fps_info, "Sweep  " LV_SYMBOL_BULLET "  60 Hz");
    lv_obj_set_style_text_color(s_diag.lbl_fps_info, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_diag.lbl_fps_info, UI_FONT_CAPTION, 0);
    lv_obj_align(s_diag.lbl_fps_info, LV_ALIGN_BOTTOM_RIGHT, 0, -4);

    s_diag.fps_arena = lv_obj_create(body);
    lv_obj_set_size(s_diag.fps_arena, LV_PCT(100), FPS_ARENA_H);
    lv_obj_set_style_bg_color(s_diag.fps_arena, lv_color_hex(0x06090F), 0);
    lv_obj_set_style_bg_opa(s_diag.fps_arena, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_diag.fps_arena, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_diag.fps_arena, 1, 0);
    lv_obj_set_style_radius(s_diag.fps_arena, 18, 0);
    lv_obj_set_style_pad_all(s_diag.fps_arena, 0, 0);
    lv_obj_set_style_clip_corner(s_diag.fps_arena, true, 0);
    lv_obj_set_scrollable(s_diag.fps_arena, false);

    for (int i = 1; i <= 3; i++) {
        lv_obj_t *guide = lv_obj_create(s_diag.fps_arena);
        lv_obj_set_size(guide, 1, FPS_ARENA_H - 16);
        lv_obj_set_style_bg_color(guide, lv_color_hex(0x162030), 0);
        lv_obj_set_style_bg_opa(guide, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(guide, 0, 0);
        lv_obj_set_pos(guide, (FPS_ARENA_W * i) / 4, 8);
    }

    s_diag.fps_ufo_fast = create_ufo_block(s_diag.fps_arena, COL_ACCENT);
    s_diag.fps_ufo_med  = create_ufo_block(s_diag.fps_arena, COL_OK);

    s_diag.fps_tear_bar = lv_obj_create(s_diag.fps_arena);
    lv_obj_set_size(s_diag.fps_tear_bar, 6, FPS_ARENA_H - 16);
    lv_obj_set_style_bg_color(s_diag.fps_tear_bar, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_diag.fps_tear_bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_diag.fps_tear_bar, 0, 0);
    lv_obj_set_style_radius(s_diag.fps_tear_bar, 3, 0);

    static const uint32_t ball_cols[FPS_BALL_COUNT] = {
        0x22D3EE, 0x34D399, 0xFBBF24, 0xF87171,
        0xE879F9, 0x60A5FA, 0xA3E635, 0xF8FAFC
    };
    static const float ball_vx[FPS_BALL_COUNT] = { 210, -250, 175, -195, 280, -225, 155, -265 };
    static const float ball_vy[FPS_BALL_COUNT] = { 145, 185, -165, -135, 120, -195, 205, 150 };

    for (int i = 0; i < FPS_BALL_COUNT; i++) {
        lv_obj_t *b = lv_obj_create(s_diag.fps_arena);
        lv_obj_set_size(b, 28, 28);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(b, lv_color_hex(ball_cols[i]), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 0, 0);
        lv_obj_set_scrollable(b, false);

        s_diag.fps_balls[i].obj = b;
        s_diag.fps_balls[i].x = 24.0f + (float)(i * 46);
        s_diag.fps_balls[i].y = 18.0f + (float)((i % 4) * 34);
        s_diag.fps_balls[i].vx = ball_vx[i];
        s_diag.fps_balls[i].vy = ball_vy[i];
        lv_obj_set_pos(b, (int32_t)s_diag.fps_balls[i].x, (int32_t)s_diag.fps_balls[i].y);
    }

    // Two comfortable big segmented rows (54 px tall each!)
    lv_obj_t *mode_grp = lv_obj_create(body);
    lv_obj_set_size(mode_grp, LV_PCT(100), 54);
    lv_obj_set_style_bg_color(mode_grp, COL_SURFACE, 0);
    lv_obj_set_style_border_color(mode_grp, COL_BORDER, 0);
    lv_obj_set_style_border_width(mode_grp, 1, 0);
    lv_obj_set_style_radius(mode_grp, 22, 0);
    lv_obj_set_style_pad_all(mode_grp, 5, 0);
    lv_obj_set_style_pad_column(mode_grp, 6, 0);
    lv_obj_set_flex_flow(mode_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_scrollable(mode_grp, false);

    s_diag.fps_mode_btns[0] = buddy_ui_create_seg_btn(mode_grp, "Sweep", on_fps_mode_clicked, 0, UI_FONT_SMALL);
    s_diag.fps_mode_btns[1] = buddy_ui_create_seg_btn(mode_grp, "Bounce", on_fps_mode_clicked, 1, UI_FONT_SMALL);
    s_diag.fps_mode_btns[2] = buddy_ui_create_seg_btn(mode_grp, "Full", on_fps_mode_clicked, 2, UI_FONT_SMALL);

    lv_obj_t *rate_grp = lv_obj_create(body);
    lv_obj_set_size(rate_grp, LV_PCT(100), 54);
    lv_obj_set_style_bg_color(rate_grp, COL_SURFACE, 0);
    lv_obj_set_style_border_color(rate_grp, COL_BORDER, 0);
    lv_obj_set_style_border_width(rate_grp, 1, 0);
    lv_obj_set_style_radius(rate_grp, 22, 0);
    lv_obj_set_style_pad_all(rate_grp, 5, 0);
    lv_obj_set_style_pad_column(rate_grp, 6, 0);
    lv_obj_set_flex_flow(rate_grp, LV_FLEX_FLOW_ROW);
    lv_obj_set_scrollable(rate_grp, false);

    s_diag.fps_rate_btns[0] = buddy_ui_create_seg_btn(rate_grp, "30 Hz", on_fps_rate_clicked, 0, UI_FONT_SMALL);
    s_diag.fps_rate_btns[1] = buddy_ui_create_seg_btn(rate_grp, "60 Hz", on_fps_rate_clicked, 1, UI_FONT_SMALL);
    s_diag.fps_rate_btns[2] = buddy_ui_create_seg_btn(rate_grp, "MAX", on_fps_rate_clicked, 2, UI_FONT_SMALL);

    s_diag.fps_timer = lv_timer_create(fps_anim_timer_cb, 16, NULL);
    lv_timer_pause(s_diag.fps_timer);

    lv_display_t *disp = lv_display_get_default();
    if (disp) {
        lv_display_add_event_cb(disp, fps_disp_event_cb, LV_EVENT_REFR_START, NULL);
        lv_display_add_event_cb(disp, fps_disp_event_cb, LV_EVENT_REFR_READY, NULL);
        lv_display_add_event_cb(disp, fps_disp_event_cb, LV_EVENT_FLUSH_START, NULL);
        lv_display_add_event_cb(disp, fps_disp_event_cb, LV_EVENT_FLUSH_FINISH, NULL);
        lv_display_add_event_cb(disp, fps_disp_event_cb, LV_EVENT_FLUSH_WAIT_START, NULL);
        lv_display_add_event_cb(disp, fps_disp_event_cb, LV_EVENT_FLUSH_WAIT_FINISH, NULL);
    }

    fps_update_mode_ui();
}

static void build_diag_menu(lv_obj_t *parent, lv_event_cb_t on_back)
{
    s_diag.menu_page = lv_obj_create(parent);
    lv_obj_t *body = buddy_ui_create_page_shell(s_diag.menu_page, "Diagnostico", on_back, NULL, NULL);

    static const struct {
        const char *icon;
        const char *title;
        const char *sub;
    } tiles[DIAG_SUB_COUNT] = {
        { LV_SYMBOL_SETTINGS,     "Sistema",  "PMU y RAM" },
        { LV_SYMBOL_BATTERY_FULL, "Bateria",  "Grafico 6h" },
        { LV_SYMBOL_GPS,          "IMU",      "Tilt y Gyro" },
        { LV_SYMBOL_AUDIO,        "Audio",    "Mic y Parlante" },
        { LV_SYMBOL_EDIT,         "Touch",    "CST9220" },
        { LV_SYMBOL_REFRESH,      "FPS",      "Rendimiento" },
    };

    for (uint32_t row_idx = 0; row_idx < 3; row_idx++) {
        lv_obj_t *row = lv_obj_create(body);
        lv_obj_set_size(row, LV_PCT(100), 116);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 14, 0);
        lv_obj_set_scrollable(row, false);

        for (uint32_t col = 0; col < 2; col++) {
            uint32_t idx = row_idx * 2 + col;
            lv_obj_t *btn = lv_button_create(row);
            lv_obj_set_flex_grow(btn, 1);
            lv_obj_set_height(btn, LV_PCT(100));
            lv_obj_set_style_bg_color(btn, COL_SURFACE, 0);
            lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(btn, COL_SURFACE_HI, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(btn, COL_BORDER, 0);
            lv_obj_set_style_border_width(btn, 1, 0);
            lv_obj_set_style_shadow_width(btn, 0, 0);
            lv_obj_set_style_radius(btn, 24, 0);
            lv_obj_set_style_pad_all(btn, 14, 0);
            lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
            lv_obj_add_event_cb(btn, on_diag_tile_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);

            lv_obj_t *ico = lv_label_create(btn);
            lv_label_set_text(ico, tiles[idx].icon);
            lv_obj_set_style_text_color(ico, idx == DIAG_SUB_BAT ? COL_OK : COL_ACCENT, 0);
            lv_obj_set_style_text_font(ico, UI_FONT_TITLE, 0);

            lv_obj_t *txt_wrap = lv_obj_create(btn);
            lv_obj_set_size(txt_wrap, LV_PCT(100), LV_SIZE_CONTENT);
            lv_obj_set_style_bg_opa(txt_wrap, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(txt_wrap, 0, 0);
            lv_obj_set_style_pad_all(txt_wrap, 0, 0);
            lv_obj_set_flex_flow(txt_wrap, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_style_pad_row(txt_wrap, 2, 0);
            lv_obj_set_scrollable(txt_wrap, false);
            lv_obj_set_clickable(txt_wrap, false);

            lv_obj_t *t = lv_label_create(txt_wrap);
            lv_label_set_text(t, tiles[idx].title);
            lv_obj_set_style_text_color(t, COL_TEXT, 0);
            lv_obj_set_style_text_font(t, UI_FONT_BODY, 0);

            lv_obj_t *s = lv_label_create(txt_wrap);
            lv_label_set_text(s, tiles[idx].sub);
            lv_obj_set_style_text_color(s, COL_MUTED, 0);
            lv_obj_set_style_text_font(s, UI_FONT_CAPTION, 0);
        }
    }
}

void buddy_ui_diag_build(lv_obj_t *parent, lv_event_cb_t on_back)
{
    lv_obj_set_size(parent, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(parent, COL_BG, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(parent, 0, 0);
    lv_obj_set_style_pad_all(parent, 0, 0);
    lv_obj_set_scrollable(parent, false);

    build_diag_menu(parent, on_back);

    static const char *sub_titles[DIAG_SUB_COUNT] = {
        "Sistema", "Bateria", "IMU", "Audio", "Touch", "FPS"
    };

    lv_obj_t *bodies[DIAG_SUB_COUNT];
    for (uint32_t i = 0; i < DIAG_SUB_COUNT; i++) {
        s_diag.sub_pages[i] = lv_obj_create(parent);
        bodies[i] = buddy_ui_create_page_shell(s_diag.sub_pages[i], sub_titles[i], on_diag_sub_back, NULL, NULL);
    }

    build_sys_sub(bodies[DIAG_SUB_SYS]);
    build_bat_sub(bodies[DIAG_SUB_BAT]);
    build_imu_sub(bodies[DIAG_SUB_IMU]);
    build_audio_sub(bodies[DIAG_SUB_AUDIO]);
    build_touch_sub(bodies[DIAG_SUB_TOUCH]);
    build_fps_sub(bodies[DIAG_SUB_FPS]);

    select_sub_tab(DIAG_SUB_MENU, false);
}

void buddy_ui_diag_set_visible(bool visible)
{
    bool was_visible = s_diag.visible;
    s_diag.visible = visible;
    if (!visible) {
        if (was_visible) {
            select_sub_tab(DIAG_SUB_MENU, false);
        }
    } else {
        sync_fps_timer_state();
    }
}

bool buddy_ui_diag_needs_imu(void)
{
    return s_diag.visible && s_diag.active_sub == DIAG_SUB_IMU;
}

bool buddy_ui_diag_needs_mic(void)
{
    return s_diag.visible && s_diag.active_sub == DIAG_SUB_AUDIO;
}

bool buddy_ui_diag_is_fps_active(void)
{
    return s_diag.visible && s_diag.active_sub == DIAG_SUB_FPS;
}

void buddy_ui_diag_update_sys(const buddy_power_status_t *pwr, bool pwr_ok,
                               size_t free_int_kb, size_t free_psram_kb)
{
    if (!s_diag.visible || s_diag.active_sub != DIAG_SUB_SYS) return;
    if (s_diag.lbl_power_detail) {
        if (pwr_ok && pwr) {
            lv_label_set_text_fmt(
                s_diag.lbl_power_detail,
                "%s (%d%%)  " LV_SYMBOL_BULLET "  %s\nVBAT %u mV  " LV_SYMBOL_BULLET "  VBUS %u mV",
                pwr->battery_connected ? "Bateria" : "Sin bat",
                pwr->battery_connected ? pwr->battery_percent : 0,
                pwr->charging ? "Cargando" : (pwr->vbus_in ? "USB" : "Descarga"),
                (unsigned)pwr->vbat_mv,
                (unsigned)pwr->vbus_mv);
        } else if (!buddy_power_is_ready()) {
            lv_label_set_text(s_diag.lbl_power_detail, "AXP2101 no detectado (0x34)");
        }
    }
    if (s_diag.lbl_mem_detail) {
        lv_label_set_text_fmt(s_diag.lbl_mem_detail,
                              "RAM interna: %u KB libre\nPSRAM Octal: %u KB libre",
                              (unsigned)free_int_kb, (unsigned)free_psram_kb);
    }
}

void buddy_ui_diag_update_imu(const buddy_imu_data_t *imu)
{
    if (!imu || !s_diag.imu_puck) return;
    // Ball rolling downhill in screen coordinates (sensor X = screen right, Y = screen up):
    // full deflection at a 45 degree tilt
    const float full = 9.80665f * 0.7071f;
    float nx = -imu->accel_x / full;
    float ny = imu->accel_y / full;
    if (nx > 1.0f) nx = 1.0f;
    if (nx < -1.0f) nx = -1.0f;
    if (ny > 1.0f) ny = 1.0f;
    if (ny < -1.0f) ny = -1.0f;
    lv_obj_align(s_diag.imu_puck, LV_ALIGN_CENTER, (int32_t)(nx * 64.0f), (int32_t)(ny * 64.0f));

    char buf[96];
    snprintf(buf, sizeof(buf), "P %+5.1f  R %+5.1f  %.1fC",
             imu->pitch_deg, imu->roll_deg, imu->temp_c);
    lv_label_set_text(s_diag.lbl_imu_angles, buf);

    snprintf(buf, sizeof(buf), "Acc: %+4.1f  %+4.1f  %+4.1f",
             imu->accel_x, imu->accel_y, imu->accel_z);
    lv_label_set_text(s_diag.lbl_imu_accel, buf);

    snprintf(buf, sizeof(buf), "Gyr: %+5.1f  %+5.1f  %+5.1f",
             imu->gyro_x, imu->gyro_y, imu->gyro_z);
    lv_label_set_text(s_diag.lbl_imu_gyro, buf);
}

void buddy_ui_diag_update_mic(const buddy_mic_levels_t *mic)
{
    if (!mic || !s_diag.bar_mic_l) return;
    lv_bar_set_value(s_diag.bar_mic_l, mic->left_pct, LV_ANIM_OFF);
    lv_bar_set_value(s_diag.bar_mic_r, mic->right_pct, LV_ANIM_OFF);
    lv_label_set_text_fmt(s_diag.lbl_mic_peak, "Peak %d", (int)mic->peak_raw);
}

static void format_duration(char *buf, size_t len, uint32_t secs)
{
    uint32_t h = secs / 3600;
    uint32_t m = (secs % 3600) / 60;
    if (h > 0) {
        snprintf(buf, len, "%luh %02lum", (unsigned long)h, (unsigned long)m);
    } else {
        snprintf(buf, len, "%lum", (unsigned long)m);
    }
}

void buddy_ui_diag_update_battery(void)
{
    if (!s_diag.visible || s_diag.active_sub != DIAG_SUB_BAT || !s_diag.bat_chart) return;

    buddy_batlog_summary_t sum;
    buddy_batlog_get_summary(&sum);
    if (!sum.valid || sum.gen == s_diag.bat_gen) return;
    s_diag.bat_gen = sum.gen;

    const buddy_batlog_sample_t *l = &sum.last;
    if (l->pct >= 0) {
        lv_label_set_text_fmt(s_diag.lbl_bat_pct, "%d%%", (int)l->pct);
    } else {
        lv_label_set_text(s_diag.lbl_bat_pct, "--%");
    }

    char dur[24];
    if (sum.on_battery) {
        format_duration(dur, sizeof(dur), sum.session_s);
        lv_label_set_text_fmt(s_diag.lbl_bat_state, "%s (-%d%%)", dur, sum.session_drop_pct);
        lv_obj_set_style_text_color(s_diag.lbl_bat_state, COL_TEXT, 0);
    } else if (l->flags & BUDDY_BATLOG_F_CHARGING) {
        lv_label_set_text(s_diag.lbl_bat_state, LV_SYMBOL_CHARGE " Cargando");
        lv_obj_set_style_text_color(s_diag.lbl_bat_state, COL_OK, 0);
    } else {
        lv_label_set_text(s_diag.lbl_bat_state, LV_SYMBOL_USB " USB");
        lv_obj_set_style_text_color(s_diag.lbl_bat_state, COL_MUTED, 0);
    }

    if (sum.rate_valid) {
        if (sum.remaining_h > 0) {
            format_duration(dur, sizeof(dur), (uint32_t)(sum.remaining_h * 3600.0f));
            lv_label_set_text_fmt(s_diag.lbl_bat_rate, "%.1f %%/h  " LV_SYMBOL_BULLET "  ~%s  " LV_SYMBOL_BULLET "  %u mV",
                                  (double)sum.rate_pct_h, dur, (unsigned)l->vbat_mv);
        } else {
            lv_label_set_text_fmt(s_diag.lbl_bat_rate, "%.1f %%/h  " LV_SYMBOL_BULLET "  %u mV",
                                  (double)sum.rate_pct_h, (unsigned)l->vbat_mv);
        }
    } else if (sum.on_battery) {
        lv_label_set_text_fmt(s_diag.lbl_bat_rate, "Estimando consumo (15m) " LV_SYMBOL_BULLET " %u mV", (unsigned)l->vbat_mv);
    } else {
        lv_label_set_text_fmt(s_diag.lbl_bat_rate, "VBAT %u mV  " LV_SYMBOL_BULLET "  Con USB", (unsigned)l->vbat_mv);
    }

    static int8_t pts[BAT_CHART_POINTS];
    size_t n = buddy_batlog_get_pct_series(pts, BAT_CHART_POINTS, BAT_CHART_WINDOW_S);
    lv_chart_set_all_values(s_diag.bat_chart, s_diag.bat_series, LV_CHART_POINT_NONE);
    for (size_t i = 0; i < n; i++) {
        int32_t v = pts[i] >= 0 ? pts[i] : LV_CHART_POINT_NONE;
        lv_chart_set_series_value_by_id(s_diag.bat_chart, s_diag.bat_series, (uint32_t)(BAT_CHART_POINTS - n + i), v);
    }
    lv_chart_refresh(s_diag.bat_chart);

    lv_label_set_text_fmt(s_diag.lbl_bat_foot, "%lu muestras  " LV_SYMBOL_BULLET "  osvaldo %s",
                          (unsigned long)sum.samples, sum.last_upload_ok ? "OK" : "offline");
}
