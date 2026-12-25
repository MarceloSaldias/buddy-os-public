#include "buddy_plugin_messages.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "buddy_audio.h"
#include "buddy_mjpeg.h"
#include "buddy_msg_sound.h"
#include "buddy_ui_common.h"
#include "buddy_wifi.h"
#include "fonts/buddy_fonts.h"

typedef struct {
    lv_obj_t *root;
    lv_obj_t *msg_page;
    lv_obj_t *qr_page;

    // Message viewer top bar
    lv_obj_t *lbl_title;
    lv_obj_t *lbl_idx;

    // Middle stage
    lv_obj_t *media_box;
    lv_obj_t *media_img;
    lv_obj_t *lbl_media_state;
    lv_obj_t *lbl_sound;
    lv_obj_t *text_card;
    lv_obj_t *lbl_text_big;
    lv_obj_t *lbl_caption;
    lv_obj_t *lbl_meta;
    lv_obj_t *btn_prev;
    lv_obj_t *btn_next;

    // Empty / setup state
    lv_obj_t *empty_box;
    lv_obj_t *lbl_empty;
    lv_obj_t *lbl_empty_sub;
    lv_obj_t *btn_empty_qr;

    // QR sub-page
    lv_obj_t *qr_wrap;
    lv_obj_t *qr_code;
    lv_obj_t *lbl_qr_sub;
    lv_obj_t *lbl_qr_hint;

    buddy_messages_exit_cb_t on_exit;
    buddy_mjpeg_player_t *player;
    lv_timer_t *play_timer;

    bool active;
    bool showing_qr;
    bool qr_direct;
    uint32_t last_list_gen;
    uint32_t loaded_media_id;
    uint32_t cur_msg_id;
    int cur_idx;
    char last_qr_url[BUDDY_MSG_URL_MAX];

    buddy_msg_item_t items[BUDDY_MSG_MAX_ITEMS];
    size_t item_count;
} msg_ui_t;

static EXT_RAM_BSS_ATTR msg_ui_t s_m;

static void stop_playback_timer(void)
{
    if (s_m.play_timer) {
        lv_timer_delete(s_m.play_timer);
        s_m.play_timer = NULL;
    }
}

static void on_mjpeg_timer(lv_timer_t *t)
{
    (void)t;
    if (!s_m.active || s_m.showing_qr || !s_m.player || !buddy_mjpeg_is_loaded(s_m.player)) {
        return;
    }
    // While the sound plays it sets the pace; afterwards the clip keeps looping in silence.
    const int32_t ms = buddy_msg_sound_pos_ms();
    bool changed;
    if (ms >= 0) {
        uint32_t idx = (uint32_t)ms * buddy_mjpeg_fps_x10(s_m.player) / 10000U;
        const uint32_t last = buddy_mjpeg_frame_count(s_m.player) - 1U;
        changed = buddy_mjpeg_show(s_m.player, (uint16_t)(idx > last ? last : idx));
    } else {
        changed = buddy_mjpeg_step(s_m.player);
    }
    if (changed && s_m.media_img) {
        lv_obj_invalidate(s_m.media_img);
    }
    if (s_m.lbl_sound && !lv_obj_is_hidden(s_m.lbl_sound)) {
        buddy_ui_set_text_if_changed(s_m.lbl_sound, ms >= 0 ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_PLAY);
    }
}

static bool play_sound(void)
{
    uint32_t samples = 0;
    const uint8_t *snd = buddy_mjpeg_sound(s_m.player, &samples);
    return snd && buddy_msg_sound_play(snd, samples);
}

static void start_playback_timer(void)
{
    if (!s_m.play_timer && buddy_mjpeg_is_animated(s_m.player) && !s_m.showing_qr) {
        s_m.play_timer = lv_timer_create(on_mjpeg_timer, buddy_mjpeg_frame_period_ms(s_m.player), NULL);
    }
}

static void on_media_clicked(lv_event_t *e)
{
    (void)e;
    if (!s_m.player || s_m.showing_qr) return;
    if (buddy_msg_sound_pos_ms() >= 0) buddy_msg_sound_stop();
    else play_sound();
}

static void unload_media(void)
{
    stop_playback_timer();
    buddy_msg_sound_stop();
    if (s_m.lbl_sound) lv_obj_set_hidden(s_m.lbl_sound, true);
    if (s_m.media_img) {
        lv_obj_set_hidden(s_m.media_img, true);
        lv_image_set_src(s_m.media_img, NULL);
    }
    if (s_m.player) {
        buddy_mjpeg_unload(s_m.player);
    }
    s_m.loaded_media_id = 0;
}

static void format_age(int64_t created_at, char *out, size_t out_sz)
{
    time_t now = 0;
    time(&now);
    if (created_at <= 0 || now < 1700000000) {
        out[0] = '\0';
        return;
    }
    int64_t diff = (int64_t)now - created_at;
    if (diff < 60) {
        snprintf(out, out_sz, "ahora");
    } else if (diff < 3600) {
        snprintf(out, out_sz, "hace %d min", (int)(diff / 60));
    } else if (diff < 86400) {
        snprintf(out, out_sz, "hace %d h", (int)(diff / 3600));
    } else {
        snprintf(out, out_sz, "hace %d d", (int)(diff / 86400));
    }
}

static void render_current_message(void)
{
    if (!s_m.active) return;

    if (s_m.item_count == 0) {
        unload_media();
        lv_obj_set_hidden(s_m.media_box, true);
        lv_obj_set_hidden(s_m.text_card, true);
        lv_obj_set_hidden(s_m.lbl_caption, true);
        lv_obj_set_hidden(s_m.lbl_meta, true);
        lv_obj_set_hidden(s_m.btn_prev, true);
        lv_obj_set_hidden(s_m.btn_next, true);
        lv_obj_set_hidden(s_m.empty_box, false);

        buddy_msg_status_t st = {0};
        buddy_msg_get_status(&st);
        buddy_ui_set_text_if_changed(s_m.lbl_title, "Mensajes");
        buddy_ui_set_text_if_changed(s_m.lbl_idx, "");
        // Only offer the QR once the relay has confirmed that there really is nothing.
        const bool nothing = st.configured && st.list_ready && st.latest_id == 0;
        lv_obj_set_hidden(s_m.btn_empty_qr, !nothing);

        if (!st.configured) {
            buddy_wifi_status_t wst = {0};
            buddy_wifi_get_status(&wst);
            buddy_ui_set_text_if_changed(s_m.lbl_empty, "Falta configurar token");
            char sub[96];
            if (wst.state == BUDDY_WIFI_CONNECTED && wst.ip[0] != '\0') {
                snprintf(sub, sizeof(sub), "Abre http://%s/ en tu red", wst.ip);
            } else {
                snprintf(sub, sizeof(sub), "Conecta Wi-Fi primero");
            }
            buddy_ui_set_text_if_changed(s_m.lbl_empty_sub, sub);
        } else if (!nothing && (st.reachable || st.last_error[0] == '\0')) {
            buddy_ui_set_text_if_changed(s_m.lbl_empty, "Buscando mensajes...");
            buddy_ui_set_text_if_changed(s_m.lbl_empty_sub, "Un momento");
        } else if (!st.reachable) {
            buddy_ui_set_text_if_changed(s_m.lbl_empty, "Conectando...");
            buddy_ui_set_text_if_changed(s_m.lbl_empty_sub, st.last_error[0] ? st.last_error : st.base_url);
        } else {
            buddy_ui_set_text_if_changed(s_m.lbl_empty, "Sin mensajes aún");
            buddy_ui_set_text_if_changed(s_m.lbl_empty_sub, "Toca QR para enviar el primero");
        }
        return;
    }

    if (s_m.cur_idx < 0) s_m.cur_idx = 0;
    if ((size_t)s_m.cur_idx >= s_m.item_count) s_m.cur_idx = (int)s_m.item_count - 1;

    const buddy_msg_item_t *m = &s_m.items[s_m.cur_idx];
    s_m.cur_msg_id = m->id;

    // Mark seen automatically once viewed on screen
    if (!m->seen && !s_m.showing_qr) {
        s_m.items[s_m.cur_idx].seen = true;
        buddy_msg_mark_seen(m->id);
    }

    lv_obj_set_hidden(s_m.empty_box, true);

    // Header title + counter
    buddy_ui_set_text_if_changed(s_m.lbl_title, m->from[0] ? m->from : "Mensaje");
    char idx_buf[24];
    if (s_m.item_count > 1) {
        snprintf(idx_buf, sizeof(idx_buf), "%d/%u", s_m.cur_idx + 1, (unsigned)s_m.item_count);
    } else {
        idx_buf[0] = '\0';
    }
    buddy_ui_set_text_if_changed(s_m.lbl_idx, idx_buf);

    // Prev / Next edge chevrons (newer = index 0 = left, older = right)
    lv_obj_set_hidden(s_m.btn_prev, s_m.cur_idx <= 0);
    lv_obj_set_hidden(s_m.btn_next, (size_t)(s_m.cur_idx + 1) >= s_m.item_count);

    bool has_text = (m->text[0] != '\0');
    char age[32];
    format_age(m->created_at, age, sizeof(age));

    if (m->has_media) {
        lv_obj_set_hidden(s_m.text_card, true);
        lv_obj_set_hidden(s_m.media_box, false);

        // The frame hugs the picture, so it is always drawn 1:1 (scaling video costs frames)
        const int32_t box_sz = ((m->media_w > 240) ? 288 : 240) + 4;
        const int32_t top = has_text ? (box_sz > 244 ? 74 : 92) : (box_sz > 244 ? 98 : 116);
        lv_obj_set_size(s_m.media_box, box_sz, box_sz);
        lv_obj_align(s_m.media_box, LV_ALIGN_TOP_MID, 0, top);

        lv_obj_set_hidden(s_m.lbl_caption, !has_text);
        if (has_text) {
            buddy_ui_set_text_if_changed(s_m.lbl_caption, m->text);
            lv_obj_align(s_m.lbl_caption, LV_ALIGN_TOP_MID, 0, top + box_sz + 8);
        }
        lv_obj_set_hidden(s_m.lbl_meta, age[0] == '\0');
        if (age[0] != '\0') {
            buddy_ui_set_text_if_changed(s_m.lbl_meta, age);
            lv_obj_align(s_m.lbl_meta, LV_ALIGN_TOP_MID, 0, top + box_sz + (has_text ? 76 : 12));
        }

        // Load or request media
        size_t len = 0;
        uint8_t *bmj = NULL;
        if (s_m.loaded_media_id == m->id) {
            start_playback_timer();   // back from the QR page
        } else if ((bmj = buddy_msg_media_dup(m->id, &len)) != NULL) {
            unload_media();
            if (!s_m.player) {
                s_m.player = buddy_mjpeg_create();
            }
            s_m.loaded_media_id = m->id;
            if (buddy_mjpeg_load(s_m.player, bmj, len) == ESP_OK) {
                const lv_image_dsc_t *dsc = buddy_mjpeg_get_img_dsc(s_m.player);
                lv_image_set_src(s_m.media_img, dsc);
                lv_obj_center(s_m.media_img);
                lv_obj_set_hidden(s_m.media_img, false);
                lv_obj_set_hidden(s_m.lbl_media_state, true);

                // Sound once on opening (unless audio alerts are off), then on tap
                if (buddy_mjpeg_sound(s_m.player, NULL)) {
                    lv_label_set_text(s_m.lbl_sound, LV_SYMBOL_PLAY);
                    lv_obj_set_hidden(s_m.lbl_sound, false);
                    if (!s_m.showing_qr && buddy_audio_get_alerts_enabled()) play_sound();
                }
                start_playback_timer();
            } else {
                lv_obj_set_hidden(s_m.media_img, true);
                lv_obj_set_hidden(s_m.lbl_media_state, false);
                buddy_ui_set_text_if_changed(s_m.lbl_media_state, "Error al abrir media");
            }
        } else {
            unload_media();
            lv_obj_set_hidden(s_m.lbl_media_state, false);
            buddy_ui_set_text_if_changed(s_m.lbl_media_state,
                                         strcmp(m->kind, "photo") == 0 ? "Cargando foto..." :
                                         strcmp(m->kind, "gif") == 0 ? "Cargando GIF..." : "Cargando video...");
            buddy_msg_request_media(m->id);
        }
    } else {
        // Text-only message
        unload_media();
        lv_obj_set_hidden(s_m.media_box, true);
        lv_obj_set_hidden(s_m.lbl_caption, true);
        lv_obj_set_hidden(s_m.text_card, false);
        buddy_ui_set_text_if_changed(s_m.lbl_text_big, m->text);
        lv_obj_set_style_text_font(s_m.lbl_text_big,
                                   strlen(m->text) <= 72 ? UI_FONT_ES_TITLE : UI_FONT_ES_BODY, 0);
        lv_obj_set_hidden(s_m.lbl_meta, age[0] == '\0');
        if (age[0] != '\0') {
            buddy_ui_set_text_if_changed(s_m.lbl_meta, age);
            lv_obj_align(s_m.lbl_meta, LV_ALIGN_TOP_MID, 0, 388);
        }
    }
}

static void render_qr_page(const buddy_msg_status_t *st)
{
    const char *url = (st && st->qr_url[0] != '\0') ? st->qr_url : "";
    if (url[0] != '\0') {
        if (strcmp(url, s_m.last_qr_url) != 0) {
            strncpy(s_m.last_qr_url, url, sizeof(s_m.last_qr_url) - 1);
            s_m.last_qr_url[sizeof(s_m.last_qr_url) - 1] = '\0';
            lv_qrcode_update(s_m.qr_code, url, strlen(url));
        }
        lv_obj_set_hidden(s_m.qr_wrap, false);
        buddy_ui_set_text_if_changed(s_m.lbl_qr_sub, "Escanea con tu celular");
        char hint[80];
        if (st->partner_name[0] != '\0') {
            snprintf(hint, sizeof(hint), "Envía fotos, GIFs y textos a %s", st->partner_name);
        } else {
            snprintf(hint, sizeof(hint), "Envía fotos, GIFs y videos");
        }
        buddy_ui_set_text_if_changed(s_m.lbl_qr_hint, hint);
    } else {
        lv_obj_set_hidden(s_m.qr_wrap, true);
        if (st && !st->configured) {
            buddy_wifi_status_t wst = {0};
            buddy_wifi_get_status(&wst);
            buddy_ui_set_text_if_changed(s_m.lbl_qr_sub, "Falta token del servidor");
            char hint[96];
            if (wst.state == BUDDY_WIFI_CONNECTED && wst.ip[0] != '\0') {
                snprintf(hint, sizeof(hint), "Configura en http://%s/", wst.ip);
            } else {
                snprintf(hint, sizeof(hint), "Conecta Wi-Fi primero");
            }
            buddy_ui_set_text_if_changed(s_m.lbl_qr_hint, hint);
        } else {
            buddy_ui_set_text_if_changed(s_m.lbl_qr_sub, "Obteniendo link privado...");
            buddy_ui_set_text_if_changed(s_m.lbl_qr_hint, "Espera unos segundos con Wi-Fi");
        }
    }
}

static void show_subpage(bool qr, bool animated)
{
    s_m.showing_qr = qr;
    if (qr) {
        stop_playback_timer();
        buddy_msg_sound_stop();
        buddy_msg_status_t st = {0};
        buddy_msg_get_status(&st);
        render_qr_page(&st);
    } else {
        render_current_message();
    }

    if (animated) {
        buddy_ui_slide_pages(qr ? s_m.msg_page : s_m.qr_page,
                             qr ? s_m.qr_page : s_m.msg_page, qr);
    } else {
        lv_obj_set_hidden(s_m.msg_page, qr);
        lv_obj_set_hidden(s_m.qr_page, !qr);
    }
}

// ---------------- Events ----------------

static void on_msg_back(lv_event_t *e)
{
    (void)e;
    if (s_m.on_exit) s_m.on_exit();
}

static void on_qr_back(lv_event_t *e)
{
    (void)e;
    if (s_m.qr_direct) {
        if (s_m.on_exit) s_m.on_exit();
    } else {
        show_subpage(false, true);
    }
}

static void on_open_qr(lv_event_t *e)
{
    (void)e;
    s_m.qr_direct = false;
    show_subpage(true, true);
}

static void on_step_msg(lv_event_t *e)
{
    int delta = (int)(intptr_t)lv_event_get_user_data(e);
    int next = s_m.cur_idx + delta;
    if (next < 0 || (size_t)next >= s_m.item_count) return;
    s_m.cur_idx = next;
    render_current_message();
}

static void on_msg_gesture(lv_event_t *e)
{
    (void)e;
    if (s_m.showing_qr || s_m.item_count <= 1) return;
    lv_indev_t *indev = lv_indev_active();
    if (!indev) return;
    lv_dir_t dir = lv_indev_get_gesture_dir(indev);
    lv_indev_wait_release(indev);   // a swipe over the video is not a tap on it
    if (dir == LV_DIR_LEFT && (size_t)(s_m.cur_idx + 1) < s_m.item_count) {
        s_m.cur_idx++;
        render_current_message();
    } else if (dir == LV_DIR_RIGHT && s_m.cur_idx > 0) {
        s_m.cur_idx--;
        render_current_message();
    }
}

// ---------------- Build / Lifecycle ----------------

static lv_obj_t *make_edge_chevron(lv_obj_t *parent, const char *sym, bool right, int delta)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_size(btn, 56, 86);
    lv_obj_align(btn, right ? LV_ALIGN_RIGHT_MID : LV_ALIGN_LEFT_MID, right ? -8 : 8, -16);
    lv_obj_set_style_bg_color(btn, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_80, 0);
    lv_obj_set_style_bg_color(btn, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 22, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    lv_obj_add_event_cb(btn, on_step_msg, LV_EVENT_CLICKED, (void *)(intptr_t)delta);

    lv_obj_t *l = lv_label_create(btn);
    lv_label_set_text(l, sym);
    lv_obj_set_style_text_color(l, COL_TEXT, 0);
    lv_obj_set_style_text_font(l, UI_FONT_TITLE, 0);
    lv_obj_center(l);
    return btn;
}

void buddy_plugin_messages_build(lv_obj_t *page, buddy_messages_exit_cb_t on_exit)
{
    memset(&s_m, 0, sizeof(s_m));
    s_m.root = page;
    s_m.on_exit = on_exit;

    lv_obj_set_size(page, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(page, COL_BG, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_set_scrollable(page, false);

    // ---- Sub-page 1: Message Viewer ----
    s_m.msg_page = lv_obj_create(page);
    lv_obj_set_size(s_m.msg_page, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(s_m.msg_page, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_m.msg_page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_m.msg_page, 0, 0);
    lv_obj_set_style_pad_all(s_m.msg_page, 0, 0);
    lv_obj_set_scrollable(s_m.msg_page, false);
    lv_obj_add_event_cb(s_m.msg_page, on_msg_gesture, LV_EVENT_GESTURE, NULL);

    // Curved-safe top bar
    lv_obj_t *bar = lv_obj_create(s_m.msg_page);
    lv_obj_set_size(bar, BSP_LCD_H_RES - 2 * UI_TOPBAR_INSET_H, UI_TOPBAR_H);
    lv_obj_align(bar, LV_ALIGN_TOP_MID, 0, UI_TOPBAR_Y);
    lv_obj_set_style_bg_opa(bar, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(bar, 0, 0);
    lv_obj_set_style_pad_all(bar, 0, 0);
    lv_obj_set_scrollable(bar, false);

    lv_obj_t *btn_bk = lv_button_create(bar);
    lv_obj_set_size(btn_bk, 68, 50);
    lv_obj_align(btn_bk, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_bk, COL_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(btn_bk, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn_bk, COL_BORDER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn_bk, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn_bk, 1, 0);
    lv_obj_set_style_shadow_width(btn_bk, 0, 0);
    lv_obj_set_style_radius(btn_bk, 25, 0);
    lv_obj_add_event_cb(btn_bk, on_msg_back, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lbk = lv_label_create(btn_bk);
    lv_label_set_text(lbk, LV_SYMBOL_LEFT);
    lv_obj_set_style_text_color(lbk, COL_TEXT, 0);
    lv_obj_set_style_text_font(lbk, UI_FONT_TITLE, 0);
    lv_obj_center(lbk);

    s_m.lbl_title = lv_label_create(bar);
    lv_label_set_text(s_m.lbl_title, "Mensajes");
    lv_obj_set_style_text_color(s_m.lbl_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_m.lbl_title, UI_FONT_ES_TITLE, 0);
    lv_obj_align(s_m.lbl_title, LV_ALIGN_LEFT_MID, 80, -8);

    s_m.lbl_idx = lv_label_create(bar);
    lv_label_set_text(s_m.lbl_idx, "");
    lv_obj_set_style_text_color(s_m.lbl_idx, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_m.lbl_idx, UI_FONT_ES_SMALL, 0);
    lv_obj_align(s_m.lbl_idx, LV_ALIGN_LEFT_MID, 80, 16);

    lv_obj_t *btn_qr = lv_button_create(bar);
    lv_obj_set_size(btn_qr, 68, 50);
    lv_obj_align(btn_qr, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_set_style_bg_color(btn_qr, COL_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(btn_qr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn_qr, COL_BORDER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn_qr, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn_qr, 1, 0);
    lv_obj_set_style_shadow_width(btn_qr, 0, 0);
    lv_obj_set_style_radius(btn_qr, 25, 0);
    lv_obj_add_event_cb(btn_qr, on_open_qr, LV_EVENT_CLICKED, NULL);
    lv_obj_t *lqr = lv_label_create(btn_qr);
    lv_label_set_text(lqr, "QR");
    lv_obj_set_style_text_color(lqr, COL_WARN, 0);
    lv_obj_set_style_text_font(lqr, UI_FONT_SMALL, 0);
    lv_obj_center(lqr);

    // Media frame container
    s_m.media_box = lv_obj_create(s_m.msg_page);
    lv_obj_set_size(s_m.media_box, 244, 244);
    lv_obj_align(s_m.media_box, LV_ALIGN_TOP_MID, 0, 76);
    lv_obj_set_style_bg_color(s_m.media_box, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(s_m.media_box, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_m.media_box, COL_BORDER, 0);
    lv_obj_set_style_border_width(s_m.media_box, 2, 0);
    lv_obj_set_style_radius(s_m.media_box, 22, 0);
    lv_obj_set_style_pad_all(s_m.media_box, 0, 0);
    lv_obj_set_style_clip_corner(s_m.media_box, true, 0);
    lv_obj_set_scrollable(s_m.media_box, false);
    lv_obj_set_hidden(s_m.media_box, true);
    lv_obj_add_event_cb(s_m.media_box, on_media_clicked, LV_EVENT_CLICKED, NULL);

    s_m.media_img = lv_image_create(s_m.media_box);
    lv_obj_center(s_m.media_img);
    lv_obj_set_hidden(s_m.media_img, true);

    s_m.lbl_media_state = lv_label_create(s_m.media_box);
    lv_label_set_text(s_m.lbl_media_state, "Cargando...");
    lv_obj_set_style_text_color(s_m.lbl_media_state, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_m.lbl_media_state, UI_FONT_ES_SMALL, 0);
    lv_obj_center(s_m.lbl_media_state);

    s_m.lbl_sound = lv_label_create(s_m.media_box);
    lv_label_set_text(s_m.lbl_sound, LV_SYMBOL_PLAY);
    lv_obj_set_style_text_color(s_m.lbl_sound, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_m.lbl_sound, UI_FONT_SMALL, 0);
    lv_obj_set_style_bg_color(s_m.lbl_sound, COL_BG, 0);
    lv_obj_set_style_bg_opa(s_m.lbl_sound, LV_OPA_60, 0);
    lv_obj_set_style_radius(s_m.lbl_sound, 16, 0);
    lv_obj_set_style_pad_hor(s_m.lbl_sound, 10, 0);
    lv_obj_set_style_pad_ver(s_m.lbl_sound, 6, 0);
    lv_obj_align(s_m.lbl_sound, LV_ALIGN_BOTTOM_RIGHT, -10, -10);
    lv_obj_set_hidden(s_m.lbl_sound, true);

    // Caption below media
    s_m.lbl_caption = lv_label_create(s_m.msg_page);
    lv_obj_set_width(s_m.lbl_caption, 384);
    lv_label_set_long_mode(s_m.lbl_caption, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_max_height(s_m.lbl_caption, 64, 0);
    lv_obj_set_style_text_align(s_m.lbl_caption, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_m.lbl_caption, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_m.lbl_caption, UI_FONT_ES_SMALL, 0);
    lv_obj_align(s_m.lbl_caption, LV_ALIGN_TOP_MID, 0, 326);
    lv_obj_set_hidden(s_m.lbl_caption, true);

    // Text-only card
    s_m.text_card = buddy_ui_create_card(s_m.msg_page, 344, 280);
    lv_obj_align(s_m.text_card, LV_ALIGN_TOP_MID, 0, 94);
    lv_obj_set_style_pad_all(s_m.text_card, 20, 0);
    lv_obj_set_scrollable(s_m.text_card, true);
    lv_obj_set_scroll_dir(s_m.text_card, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(s_m.text_card, LV_SCROLLBAR_MODE_OFF);
    lv_obj_set_hidden(s_m.text_card, true);

    s_m.lbl_text_big = lv_label_create(s_m.text_card);
    lv_obj_set_width(s_m.lbl_text_big, LV_PCT(100));
    lv_label_set_long_mode(s_m.lbl_text_big, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_m.lbl_text_big, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_m.lbl_text_big, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_m.lbl_text_big, UI_FONT_ES_TITLE, 0);
    lv_obj_center(s_m.lbl_text_big);

    // Subtle age meta line
    s_m.lbl_meta = lv_label_create(s_m.msg_page);
    lv_label_set_text(s_m.lbl_meta, "");
    lv_obj_set_style_text_color(s_m.lbl_meta, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_m.lbl_meta, UI_FONT_ES_SMALL, 0);
    lv_obj_set_hidden(s_m.lbl_meta, true);

    // Empty state card
    s_m.empty_box = buddy_ui_create_card(s_m.msg_page, 360, 210);
    lv_obj_align(s_m.empty_box, LV_ALIGN_CENTER, 0, 10);
    lv_obj_set_flex_flow(s_m.empty_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(s_m.empty_box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(s_m.empty_box, 12, 0);

    s_m.lbl_empty = lv_label_create(s_m.empty_box);
    lv_label_set_text(s_m.lbl_empty, "Sin mensajes aún");
    lv_obj_set_style_text_color(s_m.lbl_empty, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_m.lbl_empty, UI_FONT_ES_TITLE, 0);
    lv_obj_set_style_text_align(s_m.lbl_empty, LV_TEXT_ALIGN_CENTER, 0);

    s_m.lbl_empty_sub = lv_label_create(s_m.empty_box);
    lv_obj_set_width(s_m.lbl_empty_sub, LV_PCT(100));
    lv_label_set_long_mode(s_m.lbl_empty_sub, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_m.lbl_empty_sub, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_m.lbl_empty_sub, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_m.lbl_empty_sub, UI_FONT_ES_SMALL, 0);
    lv_label_set_text(s_m.lbl_empty_sub, "Toca QR para enviar el primero");

    s_m.btn_empty_qr = buddy_ui_create_action_btn(s_m.empty_box, "Abrir QR",
                                                        COL_ACCENT, COL_BG, on_open_qr, NULL);
    lv_obj_set_size(s_m.btn_empty_qr, 180, 56);

    // Edge prev / next buttons
    s_m.btn_prev = make_edge_chevron(s_m.msg_page, LV_SYMBOL_LEFT, false, -1);
    s_m.btn_next = make_edge_chevron(s_m.msg_page, LV_SYMBOL_RIGHT, true, +1);
    lv_obj_set_hidden(s_m.btn_prev, true);
    lv_obj_set_hidden(s_m.btn_next, true);

    // ---- Sub-page 2: Magic-Link QR Code ----
    s_m.qr_page = lv_obj_create(page);
    lv_obj_set_hidden(s_m.qr_page, true);
    lv_obj_t *qbar = NULL;
    lv_obj_t *qbody = buddy_ui_create_page_shell(s_m.qr_page, "Enviar mensaje", on_qr_back, NULL, &qbar);
    lv_obj_set_flex_align(qbody, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(qbody, 12, 0);
    lv_obj_set_scrollable(qbody, false);

    s_m.qr_wrap = lv_obj_create(qbody);
    lv_obj_set_size(s_m.qr_wrap, 248, 248);
    lv_obj_set_style_bg_color(s_m.qr_wrap, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_bg_opa(s_m.qr_wrap, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_m.qr_wrap, 0, 0);
    lv_obj_set_style_radius(s_m.qr_wrap, 20, 0);
    lv_obj_set_style_pad_all(s_m.qr_wrap, 12, 0);
    lv_obj_set_scrollable(s_m.qr_wrap, false);

    s_m.qr_code = lv_qrcode_create(s_m.qr_wrap);
    lv_qrcode_set_size(s_m.qr_code, 224);
    lv_qrcode_set_dark_color(s_m.qr_code, lv_color_hex(0x000000));
    lv_qrcode_set_light_color(s_m.qr_code, lv_color_hex(0xFFFFFF));
    lv_obj_center(s_m.qr_code);

    s_m.lbl_qr_sub = lv_label_create(qbody);
    lv_label_set_text(s_m.lbl_qr_sub, "Escanea con tu celular");
    lv_obj_set_style_text_color(s_m.lbl_qr_sub, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_m.lbl_qr_sub, UI_FONT_ES_BODY, 0);
    lv_obj_set_style_text_align(s_m.lbl_qr_sub, LV_TEXT_ALIGN_CENTER, 0);

    s_m.lbl_qr_hint = lv_label_create(qbody);
    lv_obj_set_width(s_m.lbl_qr_hint, 380);
    lv_label_set_long_mode(s_m.lbl_qr_hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_align(s_m.lbl_qr_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_m.lbl_qr_hint, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_m.lbl_qr_hint, UI_FONT_ES_SMALL, 0);
    lv_label_set_text(s_m.lbl_qr_hint, "Envía fotos, GIFs y videos");
}

void buddy_plugin_messages_enter(bool start_qr)
{
    s_m.active = true;
    s_m.qr_direct = start_qr;
    s_m.cur_idx = 0;
    s_m.loaded_media_id = 0;
    s_m.cur_msg_id = 0;
    s_m.item_count = buddy_msg_get_list(s_m.items, BUDDY_MSG_MAX_ITEMS);
    buddy_msg_status_t st = {0};
    buddy_msg_get_status(&st);
    s_m.last_list_gen = st.list_gen;
    buddy_msg_set_viewing(true);
    if (!st.list_ready) buddy_msg_request_refresh();
    show_subpage(start_qr, false);
}

void buddy_plugin_messages_leave(void)
{
    s_m.active = false;
    buddy_msg_set_viewing(false);
    unload_media();
    if (s_m.player) {
        buddy_mjpeg_destroy(s_m.player);
        s_m.player = NULL;
    }
}

void buddy_plugin_messages_update(const buddy_msg_status_t *st)
{
    if (!s_m.active || !st) return;

    if (s_m.showing_qr) {
        render_qr_page(st);
        return;
    }

    if (st->list_gen != s_m.last_list_gen) {
        s_m.last_list_gen = st->list_gen;
        uint32_t prev_id = s_m.cur_msg_id;
        s_m.item_count = buddy_msg_get_list(s_m.items, BUDDY_MSG_MAX_ITEMS);
        // Preserve currently viewed message if still present
        if (prev_id != 0) {
            for (size_t i = 0; i < s_m.item_count; i++) {
                if (s_m.items[i].id == prev_id) {
                    s_m.cur_idx = (int)i;
                    break;
                }
            }
        }
        render_current_message();
    } else if (s_m.item_count > 0 && s_m.items[s_m.cur_idx].has_media &&
               s_m.loaded_media_id != s_m.items[s_m.cur_idx].id) {
        render_current_message();
    } else if (s_m.item_count == 0) {
        render_current_message();   // keep the connecting / searching state up to date
    }
}

bool buddy_plugin_messages_prevent_auto_return(void)
{
    if (!s_m.active) return false;
    if (s_m.showing_qr) return true;
    return s_m.player && buddy_mjpeg_is_animated(s_m.player);
}
