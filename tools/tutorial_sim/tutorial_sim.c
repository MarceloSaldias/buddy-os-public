// Runs the guided tour with the real LVGL on the PC, does every gesture, and writes one
// 480x480 RGB565 picture per screen. A still drawing stands in for the avatar.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lvgl.h"
#include "buddy_msg_service.h"
#include "buddy_plugin_tutorial.h"
#include "buddy_ui_pebble.h"

static uint32_t s_ms;
static uint16_t s_fb[480 * 480];
static buddy_pebble_coach_cb_t s_coach;
static lv_point_t s_pt;
static bool s_down;
static int s_face_taps;
static FILE *s_out;

static uint32_t tick(void) { return s_ms; }
void buddy_ui_pebble_set_coach(buddy_pebble_coach_cb_t cb) { s_coach = cb; }
void buddy_ui_pebble_wake(bool greet) { (void)greet; }
void buddy_ui_anim_boost(uint32_t ms) { (void)ms; }
void buddy_msg_get_status(buddy_msg_status_t *out)
{
    memset(out, 0, sizeof(*out));
    strcpy(out->qr_url, "https://buddyos.example/u/abcdefghijklmnopqrstuvwx");
}

static void flush(lv_display_t *d, const lv_area_t *a, uint8_t *px) { (void)a; (void)px; lv_display_flush_ready(d); }
static void read_touch(lv_indev_t *i, lv_indev_data_t *data)
{
    (void)i;
    data->point = s_pt;
    data->state = s_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}
static void run(uint32_t ms) { for (uint32_t t = 0; t < ms; t += 10) { s_ms += 10; lv_timer_handler(); } }
static void shot(void) { lv_refr_now(NULL); fwrite(s_fb, sizeof(s_fb), 1, s_out); }
static void tap(int x, int y) { s_pt.x = x; s_pt.y = y; s_down = true; run(80); s_down = false; run(80); }
static void on_face(lv_event_t *e) { (void)e; s_face_taps++; }

static lv_obj_t *blob(lv_obj_t *p, int x, int y, int w, int h, int r, uint32_t c)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_radius(o, r, 0);
    lv_obj_set_style_bg_color(o, lv_color_hex(c), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_clickable(o, false);
    return o;
}

static void check(bool ok, const char *what)
{
    if (ok) return;
    fprintf(stderr, "FAIL: %s\n", what);
    exit(1);
}

int main(int argc, char **argv)
{
    s_out = fopen(argc > 1 ? argv[1] : "frames.rgb565", "wb");
    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *d = lv_display_create(480, 480);
    lv_display_set_buffers(d, s_fb, NULL, sizeof(s_fb), LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(d, flush);
    lv_indev_t *in = lv_indev_create();
    lv_indev_set_type(in, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(in, read_touch);

    lv_obj_t *scr = lv_screen_active();
    lv_obj_t *face = blob(scr, 0, 0, 480, 480, 0, 0x000000);
    lv_obj_set_clickable(face, true);
    lv_obj_add_event_cb(face, on_face, LV_EVENT_CLICKED, NULL);
    for (int s = -1; s <= 1; s += 2) {
        blob(face, 240 + s * 106 - 32, 98, 64, 68, 14, 0xE8C9A8);
        blob(face, 240 + s * 82 - 46, 182, 92, 100, 34, 0xF4F0E6);
    }
    blob(face, 230, 280, 20, 13, 7, 0xF28B9C);
    lv_obj_t *clock = lv_label_create(face);
    lv_label_set_text(clock, "21:04  85%");
    lv_obj_align(clock, LV_ALIGN_BOTTOM_MID, 0, -42);

    buddy_plugin_tutorial_start(scr);
    run(400); shot();
    tap(240, 230);
    check(s_face_taps == 1, "touches reach the avatar through the tour");
    tap(240, 435);   // Empezar
    static const buddy_pebble_coach_evt_t order[] = {
        PEBBLE_COACH_TAP, PEBBLE_COACH_PAT, PEBBLE_COACH_RUB, PEBBLE_COACH_SHAKE,
        PEBBLE_COACH_SWIPE_DOWN, PEBBLE_COACH_SWIPE_UP, PEBBLE_COACH_SWIPE_RIGHT, PEBBLE_COACH_SWIPE_LEFT,
    };
    for (size_t i = 0; i < sizeof(order) / sizeof(order[0]); i++) {
        run(420); shot();
        s_coach(order[i]);
        run(100); shot();
        if (i == 3) tap(388, 42);        // skipping while the answer is showing must not skip twice
        else run(2700);
    }
    for (int i = 0; i < 3; i++) {
        run(300); shot();
        int before = s_face_taps;
        tap(240, 200);
        check(s_face_taps == before, "a page covers the avatar");
        tap(240, 435);
    }
    run(300); shot();
    check(buddy_plugin_tutorial_is_active(), "still on the last step");
    tap(240, 435);
    run(50);
    check(!buddy_plugin_tutorial_is_active() && !s_coach, "the last button ends it");

    buddy_plugin_tutorial_start(scr);
    run(200);
    tap(92, 42);
    run(50);
    check(!buddy_plugin_tutorial_is_active(), "Salir ends it");
    buddy_plugin_tutorial_start(scr);
    run(190000);
    check(!buddy_plugin_tutorial_is_active(), "abandoned tours go away");
    fclose(s_out);
    puts("tour OK");
    return 0;
}
