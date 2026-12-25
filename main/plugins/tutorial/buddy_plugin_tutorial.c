#include "buddy_plugin_tutorial.h"

#include <string.h>
#include "esp_attr.h"
#include "buddy_msg_service.h"
#include "buddy_ui_common.h"
#include "buddy_ui_pebble.h"
#include "fonts/buddy_fonts.h"

#define PANEL_Y         336      // below the avatar's mouth; hides the clock line meanwhile
#define DONE_MS         2600     // time to read what a gesture does before moving on
#define ABANDON_MS      180000   // nobody touched it for this long: put it away
#define FINGER_SIZE     46
#define COL_FINGER      lv_color_hex(0xF28B9C)

typedef enum {
    STEP_FACE,      // avatar visible, one button
    STEP_GESTURE,   // avatar visible, waits for the gesture
    STEP_PAGE,      // covers the avatar: icon or QR, text, one button
} step_kind_t;

typedef enum { ART_NONE = 0, ART_QR, ART_WIFI, ART_CHARGE } step_art_t;

typedef struct {
    step_kind_t kind;
    buddy_pebble_coach_evt_t evt;
    step_art_t art;
    const char *title;
    const char *text;
    const char *done_title;     // STEP_GESTURE: shown once it was done
    const char *done_text;
    const char *button;
} step_t;

static const step_t s_steps[] = {
    { .kind = STEP_FACE, .title = "¡Hola!", .text = "Te muestro lo que sé hacer.", .button = "Empezar" },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_TAP,
      .title = "Tócame la cara", .text = "Con un toquecito te saludo.",
      .done_title = "¡Hola, hola!", .done_text = "Con dos toques seguidos\nte guiño un ojo." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_PAT,
      .title = "Hazme cariño", .text = "Deja el dedo quieto sobre mí.",
      .done_title = "Qué rico", .done_text = "Me pone de buen humor." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_RUB,
      .title = "Hazme cosquillas", .text = "Mueve el dedo rápido\nde un lado a otro.",
      .done_title = "¡Jajaja!", .done_text = "Mi ánimo cambia\nsegún cómo me trates." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_SHAKE,
      .title = "Agítame un poquito", .text = "Con cuidado, sin soltarme.",
      .done_title = "Uy, qué mareo", .done_text = "Si me dejas boca abajo,\nme duermo." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_SWIPE_DOWN,
      .title = "Desliza hacia abajo", .text = "Así ves los mensajes\nque te llegan.",
      .done_title = "¡Eso!", .done_text = "Cuando llega uno nuevo,\nte aviso con un sonido." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_SWIPE_UP,
      .title = "Desliza hacia arriba", .text = "Así abres el menú.",
      .done_title = "¡Eso!", .done_text = "Ahí están todas\nmis funciones." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_SWIPE_RIGHT,
      .title = "Desliza a la derecha", .text = "También abre el menú.",
      .done_title = "¡Eso!", .done_text = "Es otra forma\nde llegar." },
    { .kind = STEP_GESTURE, .evt = PEBBLE_COACH_SWIPE_LEFT,
      .title = "Desliza a la izquierda", .text = "Así llegas a los ajustes.",
      .done_title = "¡Eso!", .done_text = "Brillo, volumen\ny hasta mi aspecto." },
    { .kind = STEP_PAGE, .art = ART_QR, .title = "Escribe desde tu teléfono",
      .text = "Escanéalo y guarda la página.\nEstá siempre en el menú, en QR.", .button = "Siguiente" },
    { .kind = STEP_PAGE, .art = ART_WIFI, .title = "¿Otra red Wi-Fi?",
      .text = "En el menú toca Wi-Fi y luego\nQR Setup. Escanea el código con\ntu teléfono y elige la red.", .button = "Siguiente" },
    { .kind = STEP_PAGE, .art = ART_CHARGE, .title = "Energía",
      .text = "Cárgame por USB-C. De 00 a 08 h,\nsin cable, duermo y los mensajes\nllegan en la mañana. Enchufado\ntambién me actualizo.", .button = "Siguiente" },
    { .kind = STEP_FACE, .title = "¡Listo!", .text = "Para repetirlo: menú, Cómo usarme.", .button = "Terminar" },
};
#define STEP_COUNT ((int)(sizeof(s_steps) / sizeof(s_steps[0])))

static struct {
    lv_obj_t *root;
    lv_obj_t *page;         // opaque cover of STEP_PAGE
    lv_obj_t *panel;        // text strip under the avatar
    lv_obj_t *title;
    lv_obj_t *text;
    lv_obj_t *button;
    lv_obj_t *button_lbl;
    lv_obj_t *btn_next;
    lv_obj_t *bar;
    lv_obj_t *finger;
    lv_timer_t *advance;
    lv_timer_t *watch;
    int step;
    bool done;
} s_t;

static void show_step(int step);

// ---------------- Finger hint ----------------

static void finger_x_cb(void *o, int32_t v) { lv_obj_set_x(o, v); }
static void finger_y_cb(void *o, int32_t v) { lv_obj_set_y(o, v); }
static void finger_opa_cb(void *o, int32_t v) { lv_obj_set_style_opa(o, (lv_opa_t)v, 0); }

static void finger_stop(void)
{
    lv_anim_delete(s_t.finger, NULL);
    lv_obj_set_hidden(s_t.finger, true);
}

static void finger_anim(lv_anim_exec_xcb_t cb, int32_t from, int32_t to, uint32_t ms, uint32_t back_ms, uint32_t pause_ms)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, s_t.finger);
    lv_anim_set_exec_cb(&a, cb);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, ms);
    if (back_ms) lv_anim_set_reverse_duration(&a, back_ms);
    lv_anim_set_repeat_delay(&a, pause_ms);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_set_path_cb(&a, lv_anim_path_ease_in_out);
    lv_anim_start(&a);
}

static void finger_start(buddy_pebble_coach_evt_t evt)
{
    const int32_t cx = BSP_LCD_H_RES / 2 - FINGER_SIZE / 2;
    const int32_t cy = 180;
    finger_stop();
    if (evt == PEBBLE_COACH_SHAKE) return;   // nothing to touch
    lv_obj_set_hidden(s_t.finger, false);
    lv_obj_set_pos(s_t.finger, cx, cy);
    lv_obj_set_style_opa(s_t.finger, LV_OPA_90, 0);
    switch (evt) {
    case PEBBLE_COACH_TAP:         finger_anim(finger_opa_cb, 0, LV_OPA_90, 160, 260, 800); break;
    case PEBBLE_COACH_PAT:         finger_anim(finger_opa_cb, 0, LV_OPA_90, 1300, 250, 600); break;
    case PEBBLE_COACH_RUB:         finger_anim(finger_x_cb, cx - 100, cx + 100, 260, 260, 0); break;
    case PEBBLE_COACH_SWIPE_UP:    finger_anim(finger_y_cb, 270, 100, 750, 0, 500); break;
    case PEBBLE_COACH_SWIPE_DOWN:  finger_anim(finger_y_cb, 100, 270, 750, 0, 500); break;
    case PEBBLE_COACH_SWIPE_RIGHT: finger_anim(finger_x_cb, cx - 130, cx + 130, 750, 0, 500); break;
    case PEBBLE_COACH_SWIPE_LEFT:  finger_anim(finger_x_cb, cx + 130, cx - 130, 750, 0, 500); break;
    default: break;
    }
}

// ---------------- Steps ----------------

static void cancel_advance(void)
{
    if (s_t.advance) {
        lv_timer_delete(s_t.advance);
        s_t.advance = NULL;
    }
}

static void next_step(void)
{
    if (s_t.step + 1 >= STEP_COUNT) {
        buddy_plugin_tutorial_stop();
        buddy_ui_pebble_wake(true);
        return;
    }
    show_step(s_t.step + 1);
}

static void on_advance(lv_timer_t *t)
{
    (void)t;
    cancel_advance();
    next_step();
}

static void on_next(lv_event_t *e)
{
    (void)e;
    buddy_ui_pebble_wake(false);
    next_step();
}

// Deleting the button that is being pressed has to wait until its event ends.
static void stop_async(void *arg)
{
    (void)arg;
    buddy_plugin_tutorial_stop();
}

static void on_leave(lv_event_t *e)
{
    (void)e;
    lv_async_call(stop_async, NULL);
}

static void on_button(lv_event_t *e)
{
    if (s_t.step + 1 >= STEP_COUNT) {
        buddy_ui_pebble_wake(true);
        on_leave(e);
    } else {
        on_next(e);
    }
}

static void on_coach(buddy_pebble_coach_evt_t evt)
{
    if (!s_t.root || s_t.done) return;
    const step_t *st = &s_steps[s_t.step];
    if (st->kind != STEP_GESTURE || st->evt != evt) return;
    s_t.done = true;
    finger_stop();
    lv_label_set_text(s_t.title, st->done_title);
    lv_obj_set_style_text_color(s_t.title, COL_OK, 0);
    lv_label_set_text(s_t.text, st->done_text);
    cancel_advance();
    s_t.advance = lv_timer_create(on_advance, DONE_MS, NULL);
}

static void on_watch(lv_timer_t *t)
{
    (void)t;
    if (lv_display_get_inactive_time(NULL) >= ABANDON_MS) lv_async_call(stop_async, NULL);
}

static lv_obj_t *make_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_width(l, 420);
    lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

static void build_page(const step_t *st)
{
    lv_obj_clean(s_t.page);
    lv_obj_t *title = make_label(s_t.page, UI_FONT_ES_HEADING, COL_TEXT);
    lv_label_set_text(title, st->title);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 80);

    const char *text = st->text;
    int32_t text_y = 256;
    if (st->art == ART_QR) {
        static EXT_RAM_BSS_ATTR buddy_msg_status_t mst;
        buddy_msg_get_status(&mst);
        if (mst.qr_url[0] != '\0') {
            lv_obj_t *wrap = lv_obj_create(s_t.page);
            lv_obj_set_size(wrap, 204, 204);
            lv_obj_align(wrap, LV_ALIGN_TOP_MID, 0, 122);
            lv_obj_set_style_bg_color(wrap, lv_color_white(), 0);
            lv_obj_set_style_border_width(wrap, 0, 0);
            lv_obj_set_style_radius(wrap, 14, 0);
            lv_obj_set_style_pad_all(wrap, 0, 0);
            lv_obj_set_scrollable(wrap, false);
            lv_obj_t *qr = lv_qrcode_create(wrap);
            lv_qrcode_set_size(qr, 180);
            lv_qrcode_set_dark_color(qr, lv_color_black());
            lv_qrcode_set_light_color(qr, lv_color_white());
            lv_qrcode_update(qr, mst.qr_url, strlen(mst.qr_url));
            lv_obj_center(qr);
            text_y = 334;
        } else {
            text = "Cuando tenga Wi-Fi, en el menú\ntoca QR y escanea el código\ncon tu teléfono.";
        }
    }
    if (text_y != 334) {
        lv_obj_t *disc = lv_obj_create(s_t.page);
        lv_obj_set_size(disc, 100, 100);
        lv_obj_align(disc, LV_ALIGN_TOP_MID, 0, 134);
        lv_obj_set_style_bg_color(disc, COL_SURFACE_HI, 0);
        lv_obj_set_style_border_width(disc, 0, 0);
        lv_obj_set_style_radius(disc, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_scrollable(disc, false);
        lv_obj_t *icon = lv_label_create(disc);
        lv_label_set_text(icon, st->art == ART_WIFI ? LV_SYMBOL_WIFI
                              : st->art == ART_CHARGE ? LV_SYMBOL_CHARGE : LV_SYMBOL_ENVELOPE);
        lv_obj_set_style_text_font(icon, UI_FONT_HERO, 0);
        lv_obj_set_style_text_color(icon, COL_OK, 0);
        lv_obj_center(icon);
    }
    lv_obj_t *body = make_label(s_t.page, UI_FONT_ES_BODY, COL_ACCENT_SOFT);
    lv_label_set_text(body, text);
    lv_obj_align(body, LV_ALIGN_TOP_MID, 0, text_y);
}

static void show_step(int step)
{
    cancel_advance();
    s_t.step = step;
    s_t.done = false;
    const step_t *st = &s_steps[step];
    const bool page = (st->kind == STEP_PAGE);

    buddy_ui_anim_boost(200);
    lv_bar_set_value(s_t.bar, step + 1, LV_ANIM_ON);
    lv_obj_set_hidden(s_t.page, !page);
    lv_obj_set_hidden(s_t.panel, page);
    lv_obj_set_hidden(s_t.btn_next, st->button != NULL);
    lv_obj_set_hidden(s_t.button, st->button == NULL);
    if (st->button) lv_label_set_text(s_t.button_lbl, st->button);
    if (page) {
        build_page(st);
    } else {
        lv_obj_clean(s_t.page);
        lv_label_set_text(s_t.title, st->title);
        lv_obj_set_style_text_color(s_t.title, COL_TEXT, 0);
        lv_label_set_text(s_t.text, st->text);
    }
    if (st->kind == STEP_GESTURE) finger_start(st->evt);
    else finger_stop();
}

// ---------------- Lifecycle ----------------

static lv_obj_t *make_btn(lv_obj_t *parent, const char *text, lv_color_t bg, lv_color_t fg, lv_event_cb_t cb)
{
    lv_obj_t *b = buddy_ui_create_action_btn(parent, text, bg, fg, cb, NULL);
    lv_obj_set_style_text_font(lv_obj_get_child(b, 0), UI_FONT_ES_BODY, 0);
    lv_obj_set_style_radius(b, 30, 0);
    lv_obj_set_style_pad_all(b, 0, 0);
    return b;
}

static lv_obj_t *make_cover(lv_obj_t *parent, int32_t y, int32_t h)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, BSP_LCD_H_RES, h);
    lv_obj_set_pos(o, 0, y);
    lv_obj_set_style_bg_color(o, COL_BG, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_scrollable(o, false);
    lv_obj_set_clickable(o, false);   // touches go through to the avatar
    return o;
}

void buddy_plugin_tutorial_start(lv_obj_t *screen)
{
    if (s_t.root || !screen) return;
    memset(&s_t, 0, sizeof(s_t));

    s_t.root = make_cover(screen, 0, BSP_LCD_V_RES);
    lv_obj_set_style_bg_opa(s_t.root, LV_OPA_TRANSP, 0);

    s_t.finger = lv_obj_create(s_t.root);
    lv_obj_remove_style_all(s_t.finger);
    lv_obj_set_size(s_t.finger, FINGER_SIZE, FINGER_SIZE);
    lv_obj_set_style_radius(s_t.finger, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_t.finger, COL_FINGER, 0);
    lv_obj_set_style_bg_opa(s_t.finger, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_t.finger, lv_color_white(), 0);
    lv_obj_set_style_border_width(s_t.finger, 3, 0);
    lv_obj_set_clickable(s_t.finger, false);

    s_t.panel = make_cover(s_t.root, PANEL_Y, BSP_LCD_V_RES - PANEL_Y);
    s_t.title = make_label(s_t.panel, UI_FONT_ES_HEADING, COL_TEXT);
    lv_obj_align(s_t.title, LV_ALIGN_TOP_MID, 0, 0);
    s_t.text = make_label(s_t.panel, UI_FONT_ES_BODY, COL_ACCENT_SOFT);
    lv_obj_align(s_t.text, LV_ALIGN_TOP_MID, 0, 36);

    s_t.page = make_cover(s_t.root, 0, BSP_LCD_V_RES);
    lv_obj_set_clickable(s_t.page, true);

    // Top strip: leave / progress / skip this step
    lv_obj_t *top = make_cover(s_t.root, 0, 74);
    lv_obj_t *btn_exit = make_btn(top, "Salir", COL_SURFACE_HI, COL_MUTED, on_leave);
    lv_obj_set_size(btn_exit, 104, 60);
    lv_obj_set_pos(btn_exit, 40, 12);
    s_t.btn_next = make_btn(top, "Saltar", COL_SURFACE_HI, COL_TEXT, on_next);
    lv_obj_set_size(s_t.btn_next, 104, 60);
    lv_obj_set_pos(s_t.btn_next, BSP_LCD_H_RES - 40 - 104, 12);
    s_t.bar = lv_bar_create(top);
    lv_obj_set_size(s_t.bar, 120, 8);
    lv_obj_align(s_t.bar, LV_ALIGN_TOP_MID, 0, 38);
    lv_bar_set_range(s_t.bar, 0, STEP_COUNT);
    lv_obj_set_style_bg_color(s_t.bar, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_t.bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_t.bar, COL_OK, LV_PART_INDICATOR);
    lv_obj_set_clickable(s_t.bar, false);

    s_t.button = make_btn(s_t.root, "", COL_ACCENT, COL_BG, on_button);
    s_t.button_lbl = lv_obj_get_child(s_t.button, 0);
    lv_obj_set_size(s_t.button, 220, 60);
    lv_obj_align(s_t.button, LV_ALIGN_BOTTOM_MID, 0, -10);

    s_t.watch = lv_timer_create(on_watch, 5000, NULL);
    buddy_ui_pebble_set_coach(on_coach);
    show_step(0);
}

void buddy_plugin_tutorial_stop(void)
{
    if (!s_t.root) return;
    buddy_ui_pebble_set_coach(NULL);
    cancel_advance();
    lv_timer_delete(s_t.watch);
    lv_anim_delete(s_t.finger, NULL);
    lv_obj_delete(s_t.root);
    memset(&s_t, 0, sizeof(s_t));
}

bool buddy_plugin_tutorial_is_active(void)
{
    return s_t.root != NULL;
}
