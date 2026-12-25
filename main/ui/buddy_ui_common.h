#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "lvgl.h"
#include "bsp/display.h"

#ifdef __cplusplus
extern "C" {
#endif

// Pebble AMOLED true-black warm palette (low-APL, porcelain & stone)
#define COL_BG          lv_color_hex(0x000000)
#define COL_SURFACE     lv_color_hex(0x141311)
#define COL_SURFACE_HI  lv_color_hex(0x211F1B)
#define COL_BORDER      lv_color_hex(0x2E2B25)
#define COL_ACCENT      lv_color_hex(0xF4F0E6)
#define COL_ACCENT_SOFT lv_color_hex(0xD8D0BF)
#define COL_OK          lv_color_hex(0x98C7B3)
#define COL_WARN        lv_color_hex(0xE09668)
#define COL_ERR         lv_color_hex(0xE88574)
#define COL_TEXT        lv_color_hex(0xF4F0E6)
#define COL_MUTED       lv_color_hex(0x8E897F)
#define COL_DIM         lv_color_hex(0x585650)

// Watch-grade typography scale for 2.16" 480x480 AMOLED (314 PPI, ~12.4 px/mm)
#define UI_FONT_CAPTION (&lv_font_montserrat_16)
#define UI_FONT_SMALL   (&lv_font_montserrat_18)
#define UI_FONT_BODY    (&lv_font_montserrat_22)
#define UI_FONT_TITLE   (&lv_font_montserrat_24)
#define UI_FONT_HEADING (&lv_font_montserrat_28)
#define UI_FONT_BIG     (&lv_font_montserrat_32)
#define UI_FONT_HERO    (&lv_font_montserrat_40)

// Waveshare 2.16" 480x480 AMOLED safe-area metrics (~R=72 px rounded corners)
#define UI_TOPBAR_Y       14
#define UI_TOPBAR_H       56
#define UI_TOPBAR_INSET_H 46
#define UI_CONTENT_Y      (UI_TOPBAR_Y + UI_TOPBAR_H + 6) // 76 px
#define UI_CONTENT_H      (BSP_LCD_V_RES - UI_CONTENT_Y)  // 404 px (scrollable with bottom safe pad)
#define UI_CONTENT_PAD_H  22
#define UI_CONTENT_PAD_B  44
#define UI_CONTENT_W      (BSP_LCD_H_RES - 2 * UI_CONTENT_PAD_H) // 436 px

static inline lv_obj_t *buddy_ui_create_card(lv_obj_t *parent, int32_t w, int32_t h)
{
    lv_obj_t *card = lv_obj_create(parent);
    lv_obj_set_size(card, w, h);
    lv_obj_set_style_bg_color(card, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_radius(card, 22, 0);
    lv_obj_set_style_pad_all(card, 16, 0);
    lv_obj_set_scrollable(card, false);
    return card;
}

static inline lv_obj_t *buddy_ui_create_seg_btn(lv_obj_t *parent, const char *text,
                                                  lv_event_cb_t cb, uintptr_t idx,
                                                  const lv_font_t *font)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_flex_grow(btn, 1);
    lv_obj_set_height(btn, LV_PCT(100));
    lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_outline_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 18, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_set_style_text_color(btn, COL_MUTED, 0);
    lv_obj_set_style_text_font(btn, font ? font : UI_FONT_SMALL, 0);

    lv_obj_set_style_bg_color(btn, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_PRESSED);

    lv_obj_set_style_bg_color(btn, COL_ACCENT, LV_STATE_CHECKED);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, LV_STATE_CHECKED);
    lv_obj_set_style_text_color(btn, COL_BG, LV_STATE_CHECKED);

    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, (void *)idx);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_center(lbl);
    return btn;
}

static inline lv_obj_t *buddy_ui_create_action_btn(lv_obj_t *parent, const char *text,
                                                     lv_color_t bg, lv_color_t fg,
                                                     lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_style_bg_color(btn, bg, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, COL_BORDER, LV_STATE_PRESSED);
    lv_obj_set_style_border_width(btn, 0, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 20, 0);
    lv_obj_set_style_pad_hor(btn, 18, 0);
    lv_obj_set_style_pad_ver(btn, 12, 0);
    lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, user_data);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, text);
    lv_obj_set_style_text_color(lbl, fg, 0);
    lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);
    lv_obj_center(lbl);
    return btn;
}

static inline lv_obj_t *buddy_ui_create_big_switch(lv_obj_t *parent, bool checked,
                                                     lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *sw = lv_switch_create(parent);
    lv_obj_set_size(sw, 78, 42);
    lv_obj_set_style_bg_color(sw, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(sw, COL_OK, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_set_style_bg_color(sw, COL_TEXT, LV_PART_KNOB);
    lv_obj_set_style_pad_all(sw, -4, LV_PART_KNOB);
    lv_obj_set_state(sw, LV_STATE_CHECKED, checked);
    if (cb) {
        lv_obj_add_event_cb(sw, cb, LV_EVENT_VALUE_CHANGED, user_data);
    }
    return sw;
}

// Temporarily raises LVGL refresh to ~60 Hz (16 ms) during UI transitions & scrolling,
// then automatically restores power-friendly 30 Hz (33 ms) once motion settles.
void buddy_ui_anim_boost(uint32_t duration_ms);

static inline void buddy_ui_scroll_boost_cb(lv_event_t *e)
{
    (void)e;
    buddy_ui_anim_boost(180);
}

// Creates a full-screen module page with a curved-safe top bar (big Back pill + title)
// and a scrollable vertical body below. Returns the scrollable body container.
static inline lv_obj_t *buddy_ui_create_page_shell(lv_obj_t *page, const char *title,
                                                     lv_event_cb_t back_cb, void *back_ud,
                                                     lv_obj_t **out_topbar)
{
    lv_obj_set_size(page, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(page, COL_BG, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_set_scrollable(page, false);

    lv_obj_t *bar = lv_obj_create(page);
    lv_obj_set_size(bar, BSP_LCD_H_RES - 2 * UI_TOPBAR_INSET_H, UI_TOPBAR_H);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, UI_TOPBAR_Y);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_scrollable(bar, false);

    lv_obj_t *btn_back = lv_button_create(bar);
    lv_obj_set_size(btn_back, 68, 50);
    lv_obj_align(btn_back, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_back, COL_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(btn_back, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn_back, COL_BORDER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn_back, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn_back, 1, 0);
    lv_obj_set_style_shadow_width(btn_back, 0, 0);
    lv_obj_set_style_radius(btn_back, 25, 0);
    lv_obj_set_style_pad_all(btn_back, 0, 0);
    if (back_cb) {
        lv_obj_add_event_cb(btn_back, back_cb, LV_EVENT_CLICKED, back_ud);
    }

    lv_obj_t *lbl_bk = lv_label_create(btn_back);
    lv_label_set_text(lbl_bk, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_color(lbl_bk, COL_TEXT, 0);
    lv_obj_set_style_text_font(lbl_bk, UI_FONT_TITLE, 0);
    lv_obj_center(lbl_bk);

    lv_obj_t *lbl_title = lv_label_create(bar);
    lv_label_set_text(lbl_title, title);
    lv_obj_set_style_text_color(lbl_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(lbl_title, UI_FONT_HEADING, 0);
    lv_obj_align(lbl_title, LV_ALIGN_LEFT_MID, 82, 0);

    if (out_topbar) {
        *out_topbar = bar;
    }

    lv_obj_t *body = lv_obj_create(page);
    lv_obj_set_size(body, BSP_LCD_H_RES, UI_CONTENT_H);
    lv_obj_set_pos(body, 0, UI_CONTENT_Y);
    lv_obj_set_style_bg_opa(body, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(body, 0, 0);
    lv_obj_set_style_pad_left(body, UI_CONTENT_PAD_H, 0);
    lv_obj_set_style_pad_right(body, UI_CONTENT_PAD_H, 0);
    lv_obj_set_style_pad_top(body, 6, 0);
    lv_obj_set_style_pad_bottom(body, UI_CONTENT_PAD_B, 0);
    lv_obj_set_flex_flow(body, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(body, 14, 0);
    lv_obj_set_scroll_dir(body, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(body, LV_SCROLLBAR_MODE_OFF);
    lv_obj_add_event_cb(body, buddy_ui_scroll_boost_cb, LV_EVENT_SCROLL, NULL);
    return body;
}

// Avoids invalidating (and redrawing) LVGL labels whose text did not change.
static inline void buddy_ui_set_text_if_changed(lv_obj_t *lbl, const char *text)
{
    if (!lbl || !text) return;
    const char *cur = lv_label_get_text(lbl);
    if (!cur || strcmp(cur, text) != 0) {
        lv_label_set_text(lbl, text);
    }
}

// Wakes the UI telemetry task immediately (e.g., on screen change or wake from sleep).
void buddy_ui_notify_telemetry(void);

// Syncs user-selected brightness across Device & Diag controls.
void buddy_ui_set_user_brightness(int percent);

// Shared tear-free page transition (CO5300 0x51 hardware dip-to-black fade).
void buddy_ui_slide_pages(lv_obj_t *from_page, lv_obj_t *to_page, bool forward);

// Tear-free modal show/hide (CO5300 0x51 hardware dip-to-black fade).
void buddy_ui_modal_show(lv_obj_t *modal);
void buddy_ui_modal_hide(lv_obj_t *modal);

#ifdef __cplusplus
}
#endif
