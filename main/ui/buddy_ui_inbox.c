#include "buddy_ui_inbox.h"

#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "buddy_audio.h"
#include "buddy_osvaldo.h"
#include "buddy_ui_common.h"

#define INBOX_ROW_H       86
#define INBOX_GLYPH_W     38
#define ANSWER_BTN_MIN_H  64
#define SENT_RETURN_MS    1600
#define VOICE_RATE        16000
#define VOICE_MAX_S       30
#define VOICE_MIN_SAMPLES (VOICE_RATE * 3 / 10)   // < 0.3 s is a mis-tap
#define VOICE_MIC_SIZE    132
#define VOICE_TICK_MS     150

static struct {
    // Shared inbox snapshot (PSRAM)
    buddy_osvaldo_inbox_t *data;
    int64_t data_us;
    uint32_t last_t3_gen;
    uint32_t last_notify_gen;
    bool t3_visible;
    bool notify_visible;

    // T3 Code screen
    lv_obj_t *t3_main_page;
    lv_obj_t *t3_title;              // "PENDIENTES  n"
    lv_obj_t *t3_active_lbl;         // "● n activos"
    lv_obj_t *t3_list;
    lv_obj_t *t3_new_btn;
    lv_obj_t *t3_age_lbls[BUDDY_OSVALDO_INBOX_MAX];
    size_t t3_item_idx[BUDDY_OSVALDO_INBOX_MAX];
    size_t t3_item_count;

    // T3 Thread detail page
    lv_obj_t *detail_page;
    lv_obj_t *d_kind;
    lv_obj_t *d_title;
    lv_obj_t *d_meta;
    lv_obj_t *d_text;
    lv_obj_t *d_hint;
    lv_obj_t *d_answer;              // question/approval answering area (rebuilt per state/step)
    lv_obj_t *opt_btns[BUDDY_OSVALDO_REQ_MAX_OPT];
    lv_obj_t *next_btn;
    lv_obj_t *d_dictate;             // "Dictar mensaje" (finished / failed threads)
    buddy_osvaldo_inbox_item_t detail;
    int64_t detail_us;
    bool detail_open;

    // Answering
    buddy_osvaldo_request_t *req;    // PSRAM copy of the request shown
    uint32_t req_gen;
    bool req_active;                 // detail is a question/approval the server can serve
    uint8_t step;                    // current question
    uint8_t picks[BUDDY_OSVALDO_REQ_MAX_Q];

    // New thread: project picker (PSRAM status copy) -> voice page
    lv_obj_t *proj_page;
    lv_obj_t *proj_list;
    buddy_osvaldo_status_t *proj_snap;
    int8_t new_idx;                  // project of the new thread in proj_snap
    bool v_new;                      // voice page is dictating a new thread

    // Voice (dictation) page
    lv_obj_t *voice_page;
    lv_obj_t *v_target;
    lv_obj_t *v_title;
    lv_obj_t *v_status;
    lv_obj_t *v_mic;
    lv_obj_t *v_mic_lbl;
    lv_obj_t *v_level;
    lv_obj_t *v_text_card;
    lv_obj_t *v_text;
    lv_obj_t *v_actions;
    lv_obj_t *v_send;
    lv_timer_t *v_timer;
    int16_t *v_pcm;                  // PSRAM, VOICE_MAX_S of 16 kHz mono
    bool v_open;
    bool v_answer;                   // dictation answers the pending question
    bool v_recording;
    bool v_too_short;
    char v_req_key[16];
    uint32_t v_gen;
    buddy_osvaldo_voice_t v_state;

    // Avisos (buddy-notify) screen
    lv_obj_t *n_main_page;
    lv_obj_t *n_clear_btn;
    lv_obj_t *n_list;
    lv_obj_t *n_age_lbls[BUDDY_OSVALDO_INBOX_MAX];
    size_t n_item_idx[BUDDY_OSVALDO_INBOX_MAX];
    size_t n_item_count;
    char n_keys[BUDDY_OSVALDO_INBOX_MAX][16];

    // Avisos detail page
    lv_obj_t *n_detail_page;
    lv_obj_t *nd_kind;
    lv_obj_t *nd_title;
    lv_obj_t *nd_meta;
    lv_obj_t *nd_text;
    lv_obj_t *nd_dismiss;
    buddy_osvaldo_inbox_item_t n_detail;
    int64_t n_detail_us;
    bool n_detail_open;
} s_ib = {
    .last_t3_gen = UINT32_MAX,
    .last_notify_gen = UINT32_MAX,
    .req_gen = UINT32_MAX,
};

typedef struct {
    const char *glyph;
    const char *name;
    uint32_t color;
} kind_style_t;

static kind_style_t kind_style(buddy_osvaldo_inbox_kind_t k)
{
    switch (k) {
    case BUDDY_INBOX_QUESTION: return (kind_style_t){ "?",                "PREGUNTA",   0xE09668 };
    case BUDDY_INBOX_APPROVAL: return (kind_style_t){ LV_SYMBOL_WARNING,  "APROBACION", 0xE09668 };
    case BUDDY_INBOX_AUTH:     return (kind_style_t){ LV_SYMBOL_KEYBOARD, "LOGIN",      0xE09668 };
    case BUDDY_INBOX_ERROR:    return (kind_style_t){ LV_SYMBOL_CLOSE,    "FALLO",      0xE88574 };
    case BUDDY_INBOX_DONE:
    default:                   return (kind_style_t){ LV_SYMBOL_OK,       "TERMINADO",  0x98C7B3 };
    }
}

static kind_style_t notify_style(buddy_osvaldo_notify_level_t level)
{
    if (level == BUDDY_NOTIFY_OK) {
        return (kind_style_t){ LV_SYMBOL_BELL, "AVISO OK", 0x98C7B3 };
    }
    if (level == BUDDY_NOTIFY_ERROR) {
        return (kind_style_t){ LV_SYMBOL_BELL, "ALERTA", 0xE88574 };
    }
    return (kind_style_t){ LV_SYMBOL_BELL, "AVISO", 0xD8D0BF };
}

static void format_age(char *buf, size_t len, uint32_t age_s)
{
    if (age_s < 60) {
        snprintf(buf, len, "recien");
    } else if (age_s < 3600) {
        snprintf(buf, len, "hace %lu min", (unsigned long)(age_s / 60));
    } else if (age_s < 86400) {
        snprintf(buf, len, "hace %lu h", (unsigned long)(age_s / 3600));
    } else {
        snprintf(buf, len, "hace %lu d", (unsigned long)(age_s / 86400));
    }
}

static uint32_t live_age(uint32_t age_s, int64_t since_us)
{
    int64_t elapsed = (esp_timer_get_time() - since_us) / 1000000LL;
    return age_s + (uint32_t)(elapsed > 0 ? elapsed : 0);
}

static void format_meta(char *buf, size_t len, const buddy_osvaldo_inbox_item_t *it, int64_t since_us)
{
    char age[24];
    format_age(age, sizeof(age), live_age(it->age_s, since_us));
    if (it->project[0]) {
        snprintf(buf, len, "%s  " LV_SYMBOL_BULLET "  %s", it->project, age);
    } else {
        snprintf(buf, len, "%s", age);
    }
}

static void ensure_data_alloc(void)
{
    if (!s_ib.data) {
        s_ib.data = heap_caps_calloc(1, sizeof(*s_ib.data), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
}

static bool pull_inbox_snapshot(void)
{
    ensure_data_alloc();
    if (!s_ib.data) return false;
    static buddy_osvaldo_inbox_t *snap = NULL;
    if (!snap) {
        snap = heap_caps_calloc(1, sizeof(*snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!snap) return false;
    }
    buddy_osvaldo_get_inbox(snap);
    if (snap->gen != s_ib.data->gen || snap->state != s_ib.data->state) {
        *s_ib.data = *snap;
        s_ib.data_us = esp_timer_get_time();
        return true;
    }
    return false;
}

// ---------------- T3 Thread Detail Page ----------------

static void fill_detail(void)
{
    const buddy_osvaldo_inbox_item_t *it = &s_ib.detail;
    kind_style_t ks = kind_style(it->kind);
    buddy_ui_set_text_if_changed(s_ib.d_kind, ks.name);
    lv_obj_set_style_text_color(s_ib.d_kind, lv_color_hex(ks.color), 0);
    buddy_ui_set_text_if_changed(s_ib.d_title, it->title[0] ? it->title : "Thread");

    char meta[64];
    format_meta(meta, sizeof(meta), it, s_ib.detail_us);
    buddy_ui_set_text_if_changed(s_ib.d_meta, meta);

    buddy_ui_set_text_if_changed(s_ib.d_text, it->text[0] ? it->text : "Sin mensajes del agente.");

    bool needs_answer = (it->kind == BUDDY_INBOX_QUESTION || it->kind == BUDDY_INBOX_APPROVAL ||
                         it->kind == BUDDY_INBOX_AUTH);
    bool answering_here = s_ib.req_active && s_ib.req &&
                          (s_ib.req->state == BUDDY_REQ_READY || s_ib.req->state == BUDDY_REQ_SENDING ||
                           s_ib.req->state == BUDDY_REQ_SENT);
    buddy_ui_set_text_if_changed(s_ib.d_hint, answering_here ? "" :
                                 needs_answer ? "Responde en T3 Code" : "Revisalo en T3 Code");
    if (s_ib.d_dictate) {
        bool can_dictate = !needs_answer && it->key[0] != '\0';
        if (lv_obj_is_hidden(s_ib.d_dictate) == can_dictate) lv_obj_set_hidden(s_ib.d_dictate, !can_dictate);
    }
}

// ---------------- Answering (questions / approvals) ----------------

static void rebuild_answer(void);
static void on_voice_answer(lv_event_t *e);

static void rebuild_answer_async(void *scroll)
{
    if (!s_ib.detail_open) return;
    rebuild_answer();
    if (scroll && s_ib.d_answer) {
        lv_obj_update_layout(s_ib.d_answer);
        lv_obj_scroll_to_view(s_ib.d_answer, LV_ANIM_ON);
    }
}

static void answer_note(const char *text, lv_color_t color, const lv_font_t *font)
{
    lv_obj_t *lbl = lv_label_create(s_ib.d_answer);
    lv_label_set_text(lbl, text);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_set_style_text_font(lbl, font, 0);
}

static lv_obj_t *answer_btn(lv_obj_t *parent, const char *text, lv_color_t bg, lv_color_t fg,
                            lv_event_cb_t cb, void *user_data)
{
    lv_obj_t *btn = buddy_ui_create_action_btn(parent, text, bg, fg, cb, user_data);
    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_set_height(btn, ANSWER_BTN_MIN_H);
    lv_obj_set_style_opa(btn, LV_OPA_40, LV_STATE_DISABLED);
    return btn;
}

static void on_retry(lv_event_t *e)
{
    (void)e;
    s_ib.step = 0;
    memset(s_ib.picks, 0, sizeof(s_ib.picks));
    buddy_osvaldo_request_load(s_ib.detail.key);
}

static void show_sending(void)
{
    s_ib.req->state = BUDDY_REQ_SENDING;
    lv_async_call(rebuild_answer_async, NULL);
}

static void on_decide(lv_event_t *e)
{
    bool accept = (bool)(uintptr_t)lv_event_get_user_data(e);
    if (buddy_osvaldo_request_decide(accept)) show_sending();
}

static void refresh_option_states(void)
{
    const buddy_osvaldo_req_question_t *q = &s_ib.req->questions[s_ib.step];
    for (uint8_t i = 0; i < q->option_count && i < BUDDY_OSVALDO_REQ_MAX_OPT; i++) {
        if (!s_ib.opt_btns[i]) continue;
        lv_obj_set_state(s_ib.opt_btns[i], LV_STATE_CHECKED, (s_ib.picks[s_ib.step] >> i) & 1u);
    }
    if (s_ib.next_btn) {
        lv_obj_set_state(s_ib.next_btn, LV_STATE_DISABLED, s_ib.picks[s_ib.step] == 0);
    }
}

static void on_option(lv_event_t *e)
{
    uint8_t idx = (uint8_t)(uintptr_t)lv_event_get_user_data(e);
    if (!s_ib.req || s_ib.step >= s_ib.req->question_count) return;
    const buddy_osvaldo_req_question_t *q = &s_ib.req->questions[s_ib.step];
    if (q->multi) {
        s_ib.picks[s_ib.step] ^= (uint8_t)(1u << idx);
    } else {
        s_ib.picks[s_ib.step] = (uint8_t)(1u << idx);
    }
    refresh_option_states();
}

static void on_next(lv_event_t *e)
{
    (void)e;
    if (!s_ib.req || s_ib.picks[s_ib.step] == 0) return;
    if (s_ib.step + 1 < s_ib.req->question_count) {
        s_ib.step++;
        lv_async_call(rebuild_answer_async, (void *)1);
    } else if (buddy_osvaldo_request_answer(s_ib.picks, s_ib.req->question_count)) {
        show_sending();
    }
}

static void sent_return_cb(lv_timer_t *t)
{
    (void)t;
    if (s_ib.detail_open && s_ib.req && s_ib.req->state == BUDDY_REQ_SENT) {
        s_ib.detail_open = false;
        s_ib.req_active = false;
        buddy_osvaldo_request_clear();
        buddy_ui_slide_pages(s_ib.detail_page, s_ib.t3_main_page, false);
    }
}

static lv_obj_t *option_btn(lv_obj_t *parent, const buddy_osvaldo_req_option_t *opt, uint8_t idx)
{
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_width(btn, LV_PCT(100));
    lv_obj_set_height(btn, LV_SIZE_CONTENT);
    lv_obj_set_style_min_height(btn, ANSWER_BTN_MIN_H, 0);
    lv_obj_set_style_bg_color(btn, COL_SURFACE, 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(btn, COL_SURFACE_HI, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(btn, COL_BORDER, 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_bg_color(btn, COL_SURFACE_HI, LV_STATE_CHECKED);
    lv_obj_set_style_border_color(btn, COL_ACCENT, LV_STATE_CHECKED);
    lv_obj_set_style_border_width(btn, 3, LV_STATE_CHECKED);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_radius(btn, 20, 0);
    lv_obj_set_style_pad_hor(btn, 18, 0);
    lv_obj_set_style_pad_ver(btn, 12, 0);
    lv_obj_set_flex_flow(btn, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(btn, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_pad_row(btn, 2, 0);
    lv_obj_add_event_cb(btn, on_option, LV_EVENT_CLICKED, (void *)(uintptr_t)idx);

    lv_obj_t *lbl = lv_label_create(btn);
    lv_label_set_text(lbl, opt->label[0] ? opt->label : "-");
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_color(lbl, COL_TEXT, 0);
    lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);

    if (opt->desc[0]) {
        lv_obj_t *d = lv_label_create(btn);
        lv_label_set_text(d, opt->desc);
        lv_label_set_long_mode(d, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(d, LV_PCT(100));
        lv_obj_set_style_text_color(d, COL_MUTED, 0);
        lv_obj_set_style_text_font(d, UI_FONT_SMALL, 0);
    }
    return btn;
}

static void build_question_step(void)
{
    const buddy_osvaldo_request_t *r = s_ib.req;
    const buddy_osvaldo_req_question_t *q = &r->questions[s_ib.step];

    lv_obj_t *cap = lv_label_create(s_ib.d_answer);
    if (r->question_count > 1) {
        lv_label_set_text_fmt(cap, "%u/%u  %s", (unsigned)(s_ib.step + 1), (unsigned)r->question_count, q->header);
    } else {
        lv_label_set_text(cap, q->header[0] ? q->header : "Pregunta");
    }
    lv_label_set_long_mode(cap, LV_LABEL_LONG_DOT);
    lv_obj_set_width(cap, LV_PCT(100));
    lv_obj_set_style_text_color(cap, COL_WARN, 0);
    lv_obj_set_style_text_font(cap, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_letter_space(cap, 1, 0);

    lv_obj_t *qt = lv_label_create(s_ib.d_answer);
    lv_label_set_text(qt, q->question);
    lv_label_set_long_mode(qt, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(qt, LV_PCT(100));
    lv_obj_set_style_text_color(qt, COL_TEXT, 0);
    lv_obj_set_style_text_font(qt, UI_FONT_BODY, 0);
    lv_obj_set_style_text_line_space(qt, 4, 0);

    if (q->multi) {
        lv_obj_t *mh = lv_label_create(s_ib.d_answer);
        lv_label_set_text(mh, "Elige una o mas");
        lv_obj_set_style_text_color(mh, COL_MUTED, 0);
        lv_obj_set_style_text_font(mh, UI_FONT_SMALL, 0);
    }

    if (r->options) {
        for (uint8_t i = 0; i < q->option_count && i < BUDDY_OSVALDO_REQ_MAX_OPT; i++) {
            s_ib.opt_btns[i] = option_btn(s_ib.d_answer, &q->options[i], i);
        }
        bool last = (s_ib.step + 1 >= r->question_count);
        s_ib.next_btn = answer_btn(s_ib.d_answer, last ? "Enviar" : "Siguiente", COL_ACCENT, COL_BG, on_next, NULL);
        refresh_option_states();
    }
    if (r->voice) {
        answer_btn(s_ib.d_answer, LV_SYMBOL_AUDIO "  Responder por voz", COL_SURFACE_HI, COL_TEXT,
                   on_voice_answer, NULL);
    }
}

static void build_approval(void)
{
    const buddy_osvaldo_request_t *r = s_ib.req;
    if (r->prompt[0]) {
        lv_obj_t *card = buddy_ui_create_card(s_ib.d_answer, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_t *pt = lv_label_create(card);
        lv_label_set_text(pt, r->prompt);
        lv_label_set_long_mode(pt, LV_LABEL_LONG_WRAP);
        lv_obj_set_width(pt, LV_PCT(100));
        lv_obj_set_style_text_color(pt, COL_ACCENT_SOFT, 0);
        lv_obj_set_style_text_font(pt, UI_FONT_SMALL, 0);
    }
    lv_obj_t *row = lv_obj_create(s_ib.d_answer);
    lv_obj_set_size(row, LV_PCT(100), ANSWER_BTN_MIN_H);
    lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(row, 0, 0);
    lv_obj_set_style_pad_all(row, 0, 0);
    lv_obj_set_style_pad_column(row, 12, 0);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_scrollable(row, false);

    lv_obj_t *no = buddy_ui_create_action_btn(row, "Rechazar", COL_SURFACE_HI, COL_ERR, on_decide, (void *)(uintptr_t)0);
    lv_obj_set_flex_grow(no, 1);
    lv_obj_set_height(no, LV_PCT(100));
    lv_obj_t *yes = buddy_ui_create_action_btn(row, "Aprobar", COL_OK, COL_BG, on_decide, (void *)(uintptr_t)1);
    lv_obj_set_flex_grow(yes, 1);
    lv_obj_set_height(yes, LV_PCT(100));
}

static void rebuild_answer(void)
{
    if (!s_ib.d_answer) return;
    lv_obj_clean(s_ib.d_answer);
    memset(s_ib.opt_btns, 0, sizeof(s_ib.opt_btns));
    s_ib.next_btn = NULL;

    const buddy_osvaldo_request_t *r = s_ib.req;
    if (!s_ib.req_active || !r) {
        lv_obj_set_hidden(s_ib.d_answer, true);
        return;
    }
    lv_obj_set_hidden(s_ib.d_answer, false);

    switch (r->state) {
    case BUDDY_REQ_READY:
        if (r->approval) {
            build_approval();
        } else if (s_ib.step < r->question_count) {
            build_question_step();
        }
        break;
    case BUDDY_REQ_SENDING:
        answer_note("Enviando...", COL_MUTED, UI_FONT_BODY);
        break;
    case BUDDY_REQ_SENT:
        answer_note(LV_SYMBOL_OK "  Respondido", COL_OK, UI_FONT_TITLE);
        lv_timer_set_repeat_count(lv_timer_create(sent_return_cb, SENT_RETURN_MS, NULL), 1);
        break;
    case BUDDY_REQ_GONE:
        answer_note("Ya no esta pendiente", COL_MUTED, UI_FONT_BODY);
        break;
    case BUDDY_REQ_STALE:
        answer_note("La pregunta cambio", COL_WARN, UI_FONT_BODY);
        answer_btn(s_ib.d_answer, "Recargar", COL_SURFACE_HI, COL_TEXT, on_retry, NULL);
        break;
    case BUDDY_REQ_ERROR:
        answer_note(r->error[0] ? r->error : "No se pudo enviar", COL_ERR, UI_FONT_BODY);
        answer_btn(s_ib.d_answer, "Reintentar", COL_SURFACE_HI, COL_TEXT, on_retry, NULL);
        break;
    case BUDDY_REQ_UNANSWERABLE:
    case BUDDY_REQ_IDLE:
        lv_obj_set_hidden(s_ib.d_answer, true);
        break;
    case BUDDY_REQ_LOADING:
    default:
        answer_note("Cargando pregunta...", COL_MUTED, UI_FONT_BODY);
        break;
    }
}

static void sync_request(void)
{
    if (!s_ib.req_active || !s_ib.req) return;
    static buddy_osvaldo_request_t *snap = NULL;
    if (!snap) {
        snap = heap_caps_calloc(1, sizeof(*snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!snap) return;
    }
    buddy_osvaldo_get_request(snap);
    if (snap->gen == s_ib.req_gen) return;
    s_ib.req_gen = snap->gen;
    bool new_request = (strcmp(snap->req_key, s_ib.req->req_key) != 0);
    *s_ib.req = *snap;
    if (new_request) {
        s_ib.step = 0;
        memset(s_ib.picks, 0, sizeof(s_ib.picks));
    }
    rebuild_answer();
}

static void start_request(void)
{
    const buddy_osvaldo_inbox_item_t *it = &s_ib.detail;
    s_ib.req_active = s_ib.req && it->key[0] &&
                      (it->kind == BUDDY_INBOX_QUESTION || it->kind == BUDDY_INBOX_APPROVAL);
    s_ib.step = 0;
    memset(s_ib.picks, 0, sizeof(s_ib.picks));
    if (s_ib.req_active) {
        memset(s_ib.req, 0, sizeof(*s_ib.req));
        s_ib.req->state = BUDDY_REQ_LOADING;
        s_ib.req_gen = UINT32_MAX;
        buddy_osvaldo_request_load(it->key);
    } else {
        buddy_osvaldo_request_clear();
    }
    rebuild_answer();
}

// ---------------- Voice (dictation) page ----------------

static void voice_set_hidden(lv_obj_t *o, bool hidden)
{
    if (o && lv_obj_is_hidden(o) != hidden) lv_obj_set_hidden(o, hidden);
}

static void voice_refresh(void)
{
    const buddy_osvaldo_voice_t *v = &s_ib.v_state;
    bool review = !s_ib.v_recording && v->state == BUDDY_VOICE_REVIEW;
    bool busy = !s_ib.v_recording && (v->state == BUDDY_VOICE_TRANSCRIBING || v->state == BUDDY_VOICE_SENDING ||
                                      v->state == BUDDY_VOICE_SENT);
    char status[64];
    lv_color_t status_col = COL_MUTED;

    if (s_ib.v_recording) {
        uint32_t secs = (uint32_t)(buddy_audio_record_samples() / VOICE_RATE);
        snprintf(status, sizeof(status), "Escuchando  %lu:%02lu / 0:%02d", (unsigned long)(secs / 60),
                 (unsigned long)(secs % 60), VOICE_MAX_S);
        status_col = COL_TEXT;
        lv_bar_set_value(s_ib.v_level, buddy_audio_record_level(), LV_ANIM_OFF);
    } else if (s_ib.v_too_short) {
        snprintf(status, sizeof(status), "Muy corto. Toca y habla");
    } else {
        switch (v->state) {
        case BUDDY_VOICE_TRANSCRIBING: snprintf(status, sizeof(status), "Transcribiendo..."); break;
        case BUDDY_VOICE_REVIEW:       snprintf(status, sizeof(status), "Revisa antes de enviar"); break;
        case BUDDY_VOICE_EMPTY:        snprintf(status, sizeof(status), "No se entendio. Repite"); status_col = COL_WARN; break;
        case BUDDY_VOICE_SENDING:
            snprintf(status, sizeof(status), "%s", s_ib.v_new ? "Creando thread..." : "Enviando...");
            break;
        case BUDDY_VOICE_SENT:
            snprintf(status, sizeof(status), LV_SYMBOL_OK "  %s", s_ib.v_new ? "Thread iniciado" : "Enviado");
            status_col = COL_OK;
            break;
        case BUDDY_VOICE_ERROR:
            snprintf(status, sizeof(status), "%s", v->error[0] ? v->error : "No se pudo");
            status_col = COL_ERR;
            break;
        case BUDDY_VOICE_IDLE:
        default:                       snprintf(status, sizeof(status), "Toca para hablar"); break;
        }
    }
    buddy_ui_set_text_if_changed(s_ib.v_status, status);
    lv_obj_set_style_text_color(s_ib.v_status, status_col, 0);

    voice_set_hidden(s_ib.v_mic, busy || review);
    buddy_ui_set_text_if_changed(s_ib.v_mic_lbl, s_ib.v_recording ? LV_SYMBOL_STOP : LV_SYMBOL_AUDIO);
    lv_obj_set_style_bg_color(s_ib.v_mic, s_ib.v_recording ? COL_ERR : COL_SURFACE_HI, 0);
    voice_set_hidden(s_ib.v_level, !s_ib.v_recording);

    voice_set_hidden(s_ib.v_text_card, !(review || v->state == BUDDY_VOICE_SENDING || v->state == BUDDY_VOICE_SENT) ||
                                           s_ib.v_recording);
    if (review || v->state == BUDDY_VOICE_SENDING) buddy_ui_set_text_if_changed(s_ib.v_text, v->text);
    voice_set_hidden(s_ib.v_actions, !review);
}

static void voice_stop_all(void)
{
    if (s_ib.v_recording || buddy_audio_is_recording()) buddy_audio_record_stop();
    s_ib.v_recording = false;
    s_ib.v_open = false;
    buddy_osvaldo_voice_clear();
    if (s_ib.v_timer) {
        lv_timer_delete(s_ib.v_timer);
        s_ib.v_timer = NULL;
    }
}

static void voice_return_to_list(void)
{
    voice_stop_all();
    s_ib.detail_open = false;
    s_ib.req_active = false;
    buddy_osvaldo_request_clear();
    buddy_ui_slide_pages(s_ib.voice_page, s_ib.t3_main_page, false);
}

static void voice_sent_return_cb(lv_timer_t *t)
{
    (void)t;
    if (s_ib.v_open && s_ib.v_state.state == BUDDY_VOICE_SENT) voice_return_to_list();
}

static void voice_tick_cb(lv_timer_t *t)
{
    (void)t;
    if (!s_ib.v_open) return;
    if (s_ib.v_recording && !buddy_audio_is_recording()) {
        s_ib.v_recording = false;
        size_t samples = buddy_audio_record_samples();
        if (samples < VOICE_MIN_SAMPLES) {
            s_ib.v_too_short = true;
        } else {
            buddy_osvaldo_voice_transcribe(s_ib.v_new ? BUDDY_OSVALDO_VOICE_NEW_KEY : s_ib.detail.key,
                                           s_ib.v_pcm, samples);
        }
    }
    static buddy_osvaldo_voice_t *snap = NULL;
    if (!snap) snap = heap_caps_calloc(1, sizeof(*snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap) {
        buddy_osvaldo_get_voice(snap);
        if (snap->gen != s_ib.v_gen) {
            bool now_sent = (snap->state == BUDDY_VOICE_SENT && s_ib.v_state.state != BUDDY_VOICE_SENT);
            s_ib.v_gen = snap->gen;
            s_ib.v_state = *snap;
            if (now_sent) {
                lv_timer_set_repeat_count(lv_timer_create(voice_sent_return_cb, SENT_RETURN_MS, NULL), 1);
            }
        }
    }
    voice_refresh();
}

static void voice_start_recording(void)
{
    if (!s_ib.v_pcm) {
        s_ib.v_pcm = heap_caps_malloc((size_t)VOICE_RATE * VOICE_MAX_S * sizeof(int16_t),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    buddy_osvaldo_voice_clear();
    memset(&s_ib.v_state, 0, sizeof(s_ib.v_state));
    s_ib.v_too_short = false;
    if (!s_ib.v_pcm ||
        buddy_audio_record_start(s_ib.v_pcm, (size_t)VOICE_RATE * VOICE_MAX_S) != ESP_OK) {
        s_ib.v_state.state = BUDDY_VOICE_ERROR;
        snprintf(s_ib.v_state.error, sizeof(s_ib.v_state.error), "Microfono no disponible");
        voice_refresh();
        return;
    }
    s_ib.v_recording = true;
    voice_refresh();
}

static void on_voice_mic(lv_event_t *e)
{
    (void)e;
    if (s_ib.v_recording) {
        buddy_audio_record_stop();
    } else {
        voice_start_recording();
    }
}

static const buddy_osvaldo_project_t *new_project(void)
{
    if (!s_ib.proj_snap || s_ib.new_idx < 0 || (size_t)s_ib.new_idx >= s_ib.proj_snap->project_count) return NULL;
    return &s_ib.proj_snap->projects[s_ib.new_idx];
}

static void on_voice_send(lv_event_t *e)
{
    (void)e;
    if (s_ib.v_new) {
        const buddy_osvaldo_project_t *p = new_project();
        if (p) buddy_osvaldo_voice_send_new(p->id);
    } else {
        buddy_osvaldo_voice_send(s_ib.v_answer, s_ib.v_req_key);
    }
}

static void on_voice_back(lv_event_t *e)
{
    (void)e;
    voice_stop_all();
    buddy_ui_slide_pages(s_ib.voice_page, s_ib.v_new ? s_ib.proj_page : s_ib.detail_page, false);
}

static void voice_reset(void)
{
    buddy_osvaldo_voice_clear();
    memset(&s_ib.v_state, 0, sizeof(s_ib.v_state));
    s_ib.v_gen = UINT32_MAX;
    s_ib.v_recording = false;
    s_ib.v_too_short = false;
    s_ib.v_open = true;
    if (!s_ib.v_timer) s_ib.v_timer = lv_timer_create(voice_tick_cb, VOICE_TICK_MS, NULL);
    voice_refresh();
}

static void voice_open(bool as_answer)
{
    if (!s_ib.voice_page || !s_ib.detail.key[0]) return;
    s_ib.v_new = false;
    s_ib.v_answer = as_answer;
    snprintf(s_ib.v_req_key, sizeof(s_ib.v_req_key), "%s", (as_answer && s_ib.req) ? s_ib.req->req_key : "");
    buddy_ui_set_text_if_changed(s_ib.v_target, as_answer ? "RESPUESTA PARA" : "MENSAJE PARA");
    buddy_ui_set_text_if_changed(s_ib.v_title, s_ib.detail.title[0] ? s_ib.detail.title : "Thread");
    voice_reset();
    buddy_ui_slide_pages(s_ib.detail_page, s_ib.voice_page, true);
}

static void voice_open_new(void)
{
    const buddy_osvaldo_project_t *p = new_project();
    if (!s_ib.voice_page || !p) return;
    s_ib.v_new = true;
    s_ib.v_answer = false;
    s_ib.v_req_key[0] = '\0';
    buddy_ui_set_text_if_changed(s_ib.v_target, "THREAD NUEVO EN");
    buddy_ui_set_text_if_changed(s_ib.v_title, p->title[0] ? p->title : "Proyecto");
    voice_reset();
    buddy_ui_slide_pages(s_ib.proj_page, s_ib.voice_page, true);
}

static void on_voice_answer(lv_event_t *e)
{
    (void)e;
    voice_open(true);
}

static void on_dictate(lv_event_t *e)
{
    (void)e;
    voice_open(false);
}

static void build_voice_page(lv_obj_t *parent)
{
    s_ib.voice_page = lv_obj_create(parent);
    lv_obj_t *body = buddy_ui_create_page_shell(s_ib.voice_page, "Dictar", on_voice_back, NULL, NULL);
    lv_obj_set_hidden(s_ib.voice_page, true);
    lv_obj_set_flex_align(body, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    s_ib.v_target = lv_label_create(body);
    lv_obj_set_style_text_color(s_ib.v_target, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ib.v_target, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_letter_space(s_ib.v_target, 1, 0);

    s_ib.v_title = lv_label_create(body);
    lv_label_set_long_mode(s_ib.v_title, LV_LABEL_LONG_DOT);
    lv_obj_set_width(s_ib.v_title, LV_PCT(100));
    lv_obj_set_style_text_align(s_ib.v_title, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_ib.v_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ib.v_title, UI_FONT_BODY, 0);

    s_ib.v_mic = lv_button_create(body);
    lv_obj_set_size(s_ib.v_mic, VOICE_MIC_SIZE, VOICE_MIC_SIZE);
    lv_obj_set_style_radius(s_ib.v_mic, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_ib.v_mic, COL_SURFACE_HI, 0);
    lv_obj_set_style_bg_opa(s_ib.v_mic, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ib.v_mic, COL_BORDER, LV_STATE_PRESSED);
    lv_obj_set_style_border_color(s_ib.v_mic, COL_ACCENT, 0);
    lv_obj_set_style_border_width(s_ib.v_mic, 2, 0);
    lv_obj_set_style_shadow_width(s_ib.v_mic, 0, 0);
    lv_obj_set_style_margin_top(s_ib.v_mic, 10, 0);
    lv_obj_add_event_cb(s_ib.v_mic, on_voice_mic, LV_EVENT_CLICKED, NULL);
    s_ib.v_mic_lbl = lv_label_create(s_ib.v_mic);
    lv_label_set_text(s_ib.v_mic_lbl, LV_SYMBOL_AUDIO);
    lv_obj_set_style_text_color(s_ib.v_mic_lbl, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ib.v_mic_lbl, UI_FONT_HERO, 0);
    lv_obj_center(s_ib.v_mic_lbl);

    s_ib.v_level = lv_bar_create(body);
    lv_obj_set_size(s_ib.v_level, 220, 10);
    lv_bar_set_range(s_ib.v_level, 0, 100);
    lv_obj_set_style_bg_color(s_ib.v_level, COL_SURFACE_HI, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ib.v_level, COL_OK, LV_PART_INDICATOR);
    lv_obj_set_hidden(s_ib.v_level, true);

    s_ib.v_status = lv_label_create(body);
    lv_label_set_long_mode(s_ib.v_status, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ib.v_status, LV_PCT(100));
    lv_obj_set_style_text_align(s_ib.v_status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_ib.v_status, UI_FONT_BODY, 0);

    s_ib.v_text_card = buddy_ui_create_card(body, LV_PCT(100), LV_SIZE_CONTENT);
    s_ib.v_text = lv_label_create(s_ib.v_text_card);
    lv_label_set_long_mode(s_ib.v_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ib.v_text, LV_PCT(100));
    lv_obj_set_style_text_color(s_ib.v_text, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ib.v_text, UI_FONT_BODY, 0);
    lv_obj_set_style_text_line_space(s_ib.v_text, 4, 0);
    lv_obj_set_hidden(s_ib.v_text_card, true);

    s_ib.v_actions = lv_obj_create(body);
    lv_obj_set_size(s_ib.v_actions, LV_PCT(100), ANSWER_BTN_MIN_H);
    lv_obj_set_style_bg_opa(s_ib.v_actions, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ib.v_actions, 0, 0);
    lv_obj_set_style_pad_all(s_ib.v_actions, 0, 0);
    lv_obj_set_style_pad_column(s_ib.v_actions, 12, 0);
    lv_obj_set_flex_flow(s_ib.v_actions, LV_FLEX_FLOW_ROW);
    lv_obj_set_scrollable(s_ib.v_actions, false);
    lv_obj_t *again = buddy_ui_create_action_btn(s_ib.v_actions, "Repetir", COL_SURFACE_HI, COL_TEXT, on_voice_mic, NULL);
    lv_obj_set_flex_grow(again, 1);
    lv_obj_set_height(again, LV_PCT(100));
    s_ib.v_send = buddy_ui_create_action_btn(s_ib.v_actions, "Enviar", COL_OK, COL_BG, on_voice_send, NULL);
    lv_obj_set_flex_grow(s_ib.v_send, 1);
    lv_obj_set_height(s_ib.v_send, LV_PCT(100));
    lv_obj_set_hidden(s_ib.v_actions, true);
}

static void on_detail_back(lv_event_t *e)
{
    (void)e;
    s_ib.detail_open = false;
    s_ib.req_active = false;
    buddy_osvaldo_request_clear();
    buddy_ui_slide_pages(s_ib.detail_page, s_ib.t3_main_page, false);
}

static void on_t3_row_clicked(lv_event_t *e)
{
    size_t row_idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (!s_ib.data || row_idx >= s_ib.t3_item_count) return;
    size_t idx = s_ib.t3_item_idx[row_idx];
    if (idx >= s_ib.data->item_count) return;
    s_ib.detail = s_ib.data->items[idx];
    s_ib.detail_us = s_ib.data_us;
    s_ib.detail_open = true;
    start_request();
    fill_detail();
    buddy_ui_slide_pages(s_ib.t3_main_page, s_ib.detail_page, true);
}

// ---------------- New thread: project picker ----------------

static void on_proj_back(lv_event_t *e)
{
    (void)e;
    buddy_ui_slide_pages(s_ib.proj_page, s_ib.t3_main_page, false);
}

static void on_proj_clicked(lv_event_t *e)
{
    s_ib.new_idx = (int8_t)(intptr_t)lv_event_get_user_data(e);
    voice_open_new();
}

static void add_proj_note(const char *text)
{
    lv_obj_t *lbl = lv_label_create(s_ib.proj_list);
    lv_label_set_text(lbl, text);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(lbl, COL_MUTED, 0);
    lv_obj_set_style_text_font(lbl, UI_FONT_BODY, 0);
}

static void rebuild_projects(void)
{
    lv_obj_clean(s_ib.proj_list);
    const buddy_osvaldo_status_t *st = s_ib.proj_snap;
    if (!st->reachable) {
        add_proj_note("Sin conexion con osvaldo");
        return;
    }
    if (st->project_count == 0) {
        add_proj_note("Sin proyectos en T3");
        return;
    }
    for (size_t i = 0; i < st->project_count && i < BUDDY_OSVALDO_MAX_PROJECTS; i++) {
        lv_obj_t *row = lv_button_create(s_ib.proj_list);
        lv_obj_set_size(row, LV_PCT(100), ANSWER_BTN_MIN_H + 8);
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, COL_SURFACE_HI, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_pad_hor(row, 20, 0);
        lv_obj_add_event_cb(row, on_proj_clicked, LV_EVENT_CLICKED, (void *)(intptr_t)i);

        lv_obj_t *t = lv_label_create(row);
        lv_label_set_text(t, st->projects[i].title[0] ? st->projects[i].title : "Proyecto");
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_width(t, UI_CONTENT_W - 2 * 20 - 30);
        lv_obj_set_style_text_color(t, COL_TEXT, 0);
        lv_obj_set_style_text_font(t, UI_FONT_BODY, 0);
        lv_obj_align(t, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *chev = lv_label_create(row);
        lv_label_set_text(chev, LV_SYMBOL_RIGHT);
        lv_obj_set_style_text_color(chev, COL_MUTED, 0);
        lv_obj_set_style_text_font(chev, UI_FONT_SMALL, 0);
        lv_obj_align(chev, LV_ALIGN_RIGHT_MID, 0, 0);
    }
}

static void open_new_thread_picker(bool slide)
{
    if (!s_ib.proj_page || !s_ib.proj_snap) return;
    buddy_osvaldo_get_status(s_ib.proj_snap);
    s_ib.new_idx = -1;
    rebuild_projects();
    lv_obj_t *body = (lv_obj_get_child_count(s_ib.proj_page) >= 2) ? lv_obj_get_child(s_ib.proj_page, 1) : NULL;
    if (body) lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
    if (slide) {
        buddy_ui_slide_pages(s_ib.t3_main_page, s_ib.proj_page, true);
    } else {
        lv_obj_set_hidden(s_ib.t3_main_page, true);
        if (s_ib.detail_page) lv_obj_set_hidden(s_ib.detail_page, true);
        if (s_ib.voice_page) lv_obj_set_hidden(s_ib.voice_page, true);
        lv_obj_set_pos(s_ib.proj_page, 0, 0);
        lv_obj_set_hidden(s_ib.proj_page, false);
        lv_obj_move_foreground(s_ib.proj_page);
    }
}

static void on_new_thread(lv_event_t *e)
{
    (void)e;
    open_new_thread_picker(true);
}

static void build_project_page(lv_obj_t *parent)
{
    if (!s_ib.proj_snap) {
        s_ib.proj_snap = heap_caps_calloc(1, sizeof(*s_ib.proj_snap), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_ib.proj_page = lv_obj_create(parent);
    lv_obj_t *body = buddy_ui_create_page_shell(s_ib.proj_page, "Nuevo thread", on_proj_back, NULL, NULL);
    lv_obj_set_hidden(s_ib.proj_page, true);

    lv_obj_t *cap = lv_label_create(body);
    lv_label_set_text(cap, "ELIGE EL PROYECTO");
    lv_obj_set_style_text_color(cap, COL_MUTED, 0);
    lv_obj_set_style_text_font(cap, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_letter_space(cap, 1, 0);
    lv_obj_set_style_pad_left(cap, 8, 0);

    s_ib.proj_list = lv_obj_create(body);
    lv_obj_set_size(s_ib.proj_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ib.proj_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ib.proj_list, 0, 0);
    lv_obj_set_style_pad_all(s_ib.proj_list, 0, 0);
    lv_obj_set_flex_flow(s_ib.proj_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ib.proj_list, 10, 0);
    lv_obj_set_scrollable(s_ib.proj_list, false);

    lv_obj_t *hint = lv_label_create(body);
    lv_label_set_text(hint, "Corre en un worktree nuevo desde la rama principal");
    lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(hint, LV_PCT(100));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint, COL_DIM, 0);
    lv_obj_set_style_text_font(hint, UI_FONT_SMALL, 0);
}

// ---------------- T3 List ----------------

static void add_list_note(lv_obj_t *list, const char *text, lv_color_t color)
{
    lv_obj_t *lbl = lv_label_create(list);
    lv_label_set_text(lbl, text);
    lv_label_set_long_mode(lbl, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(lbl, LV_PCT(100));
    lv_obj_set_style_text_color(lbl, color, 0);
    lv_obj_set_style_text_font(lbl, UI_FONT_SMALL, 0);
    lv_obj_set_style_pad_left(lbl, 8, 0);
}

static void rebuild_t3_list(void)
{
    const buddy_osvaldo_inbox_t *d = s_ib.data;
    lv_obj_clean(s_ib.t3_list);
    memset(s_ib.t3_age_lbls, 0, sizeof(s_ib.t3_age_lbls));
    s_ib.t3_item_count = 0;

    for (size_t i = 0; i < d->item_count && i < BUDDY_OSVALDO_INBOX_MAX; i++) {
        if (d->items[i].kind != BUDDY_INBOX_NOTIFY) {
            s_ib.t3_item_idx[s_ib.t3_item_count++] = i;
        }
    }

    char hdr[32];
    if (d->state == BUDDY_INBOX_STATE_OK) {
        snprintf(hdr, sizeof(hdr), "PENDIENTES  %u", (unsigned)s_ib.t3_item_count);
    } else {
        snprintf(hdr, sizeof(hdr), "PENDIENTES");
    }
    buddy_ui_set_text_if_changed(s_ib.t3_title, hdr);

    if (s_ib.t3_item_count == 0) {
        switch (d->state) {
        case BUDDY_INBOX_STATE_OK:
            add_list_note(s_ib.t3_list, "Nada pendiente en T3", COL_MUTED);
            break;
        case BUDDY_INBOX_STATE_UNSUPPORTED:
            add_list_note(s_ib.t3_list, "Actualiza el servidor en osvaldo", COL_WARN);
            break;
        case BUDDY_INBOX_STATE_ERROR:
            add_list_note(s_ib.t3_list, "Sin conexion con osvaldo", COL_MUTED);
            break;
        default:
            add_list_note(s_ib.t3_list, "Cargando...", COL_MUTED);
            break;
        }
        return;
    }

    for (size_t r = 0; r < s_ib.t3_item_count; r++) {
        const buddy_osvaldo_inbox_item_t *it = &d->items[s_ib.t3_item_idx[r]];
        kind_style_t ks = kind_style(it->kind);
        bool urgent = (it->kind != BUDDY_INBOX_DONE);

        lv_obj_t *row = lv_button_create(s_ib.t3_list);
        lv_obj_set_size(row, LV_PCT(100), INBOX_ROW_H);
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, COL_SURFACE_HI, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, urgent ? lv_color_hex(ks.color) : COL_BORDER, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_pad_hor(row, 16, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_add_event_cb(row, on_t3_row_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)r);

        lv_obj_t *glyph = lv_label_create(row);
        lv_label_set_text(glyph, ks.glyph);
        lv_obj_set_width(glyph, INBOX_GLYPH_W);
        lv_obj_set_style_text_align(glyph, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(glyph, lv_color_hex(ks.color), 0);
        lv_obj_set_style_text_font(glyph, UI_FONT_TITLE, 0);
        lv_obj_align(glyph, LV_ALIGN_LEFT_MID, 0, 0);

        lv_obj_t *t = lv_label_create(row);
        lv_label_set_text(t, it->title[0] ? it->title : "Thread");
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_width(t, UI_CONTENT_W - 2 * 16 - INBOX_GLYPH_W - 12);
        lv_obj_set_style_text_color(t, COL_TEXT, 0);
        lv_obj_set_style_text_font(t, UI_FONT_BODY, 0);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, INBOX_GLYPH_W + 12, 14);

        lv_obj_t *m = lv_label_create(row);
        char meta[64];
        format_meta(meta, sizeof(meta), it, s_ib.data_us);
        lv_label_set_text(m, meta);
        lv_label_set_long_mode(m, LV_LABEL_LONG_DOT);
        lv_obj_set_width(m, UI_CONTENT_W - 2 * 16 - INBOX_GLYPH_W - 12);
        lv_obj_set_style_text_color(m, COL_MUTED, 0);
        lv_obj_set_style_text_font(m, UI_FONT_SMALL, 0);
        lv_obj_align(m, LV_ALIGN_TOP_LEFT, INBOX_GLYPH_W + 12, 46);
        s_ib.t3_age_lbls[r] = m;
    }

    if (d->count > d->item_count) {
        char more[40];
        snprintf(more, sizeof(more), "y %u mas en T3", (unsigned)(d->count - d->item_count));
        add_list_note(s_ib.t3_list, more, COL_DIM);
    }
}

void buddy_ui_t3_build(lv_obj_t *page, lv_event_cb_t back_cb, lv_event_cb_t scope_cb)
{
    ensure_data_alloc();
    lv_obj_set_size(page, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(page, COL_BG, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_set_scrollable(page, false);

    s_ib.t3_main_page = lv_obj_create(page);
    lv_obj_t *bar = NULL;
    lv_obj_t *body = buddy_ui_create_page_shell(s_ib.t3_main_page, "T3 Code", back_cb, NULL, &bar);

    // Topbar quick buttons: "+ Voz" (new thread) and gear (project filter)
    if (bar) {
        if (scope_cb) {
            lv_obj_t *btn_scope = lv_button_create(bar);
            lv_obj_set_size(btn_scope, 52, 48);
            lv_obj_align(btn_scope, LV_ALIGN_RIGHT_MID, 0, 0);
            lv_obj_set_style_bg_color(btn_scope, COL_SURFACE_HI, 0);
            lv_obj_set_style_bg_opa(btn_scope, LV_OPA_COVER, 0);
            lv_obj_set_style_bg_color(btn_scope, COL_BORDER, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(btn_scope, COL_BORDER, 0);
            lv_obj_set_style_border_width(btn_scope, 1, 0);
            lv_obj_set_style_shadow_width(btn_scope, 0, 0);
            lv_obj_set_style_radius(btn_scope, 24, 0);
            lv_obj_add_event_cb(btn_scope, scope_cb, LV_EVENT_CLICKED, NULL);
            lv_obj_t *gl = lv_label_create(btn_scope);
            lv_label_set_text(gl, LV_SYMBOL_SETTINGS);
            lv_obj_set_style_text_color(gl, COL_TEXT, 0);
            lv_obj_set_style_text_font(gl, UI_FONT_BODY, 0);
            lv_obj_center(gl);
        }

        lv_obj_t *btn_plus = lv_button_create(bar);
        lv_obj_set_size(btn_plus, 54, 48);
        lv_obj_align(btn_plus, LV_ALIGN_RIGHT_MID, scope_cb ? -60 : 0, 0);
        lv_obj_set_style_bg_color(btn_plus, COL_ACCENT, 0);
        lv_obj_set_style_bg_opa(btn_plus, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(btn_plus, COL_ACCENT_SOFT, LV_STATE_PRESSED);
        lv_obj_set_style_border_width(btn_plus, 0, 0);
        lv_obj_set_style_shadow_width(btn_plus, 0, 0);
        lv_obj_set_style_radius(btn_plus, 24, 0);
        lv_obj_add_event_cb(btn_plus, on_new_thread, LV_EVENT_CLICKED, NULL);
        lv_obj_t *pl = lv_label_create(btn_plus);
        lv_label_set_text(pl, LV_SYMBOL_PLUS);
        lv_obj_set_style_text_color(pl, COL_BG, 0);
        lv_obj_set_style_text_font(pl, UI_FONT_TITLE, 0);
        lv_obj_center(pl);
    }

    // Header row: "PENDIENTES n" + "● m activos"
    lv_obj_t *hdr = lv_obj_create(body);
    lv_obj_set_size(hdr, LV_PCT(100), 26);
    lv_obj_set_style_bg_opa(hdr, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(hdr, 0, 0);
    lv_obj_set_style_pad_hor(hdr, 8, 0);
    lv_obj_set_style_pad_ver(hdr, 0, 0);
    lv_obj_set_scrollable(hdr, false);

    s_ib.t3_title = lv_label_create(hdr);
    lv_label_set_text(s_ib.t3_title, "PENDIENTES");
    lv_obj_set_style_text_color(s_ib.t3_title, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ib.t3_title, UI_FONT_CAPTION, 0);
    lv_obj_align(s_ib.t3_title, LV_ALIGN_LEFT_MID, 0, 0);

    s_ib.t3_active_lbl = lv_label_create(hdr);
    lv_label_set_text(s_ib.t3_active_lbl, "");
    lv_obj_set_style_text_color(s_ib.t3_active_lbl, COL_OK, 0);
    lv_obj_set_style_text_font(s_ib.t3_active_lbl, UI_FONT_CAPTION, 0);
    lv_obj_align(s_ib.t3_active_lbl, LV_ALIGN_RIGHT_MID, 0, 0);

    s_ib.t3_list = lv_obj_create(body);
    lv_obj_set_size(s_ib.t3_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ib.t3_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ib.t3_list, 0, 0);
    lv_obj_set_style_pad_all(s_ib.t3_list, 0, 0);
    lv_obj_set_flex_flow(s_ib.t3_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ib.t3_list, 10, 0);
    lv_obj_set_scrollable(s_ib.t3_list, false);
    add_list_note(s_ib.t3_list, "Cargando...", COL_MUTED);

    s_ib.t3_new_btn = answer_btn(body, LV_SYMBOL_AUDIO "  Nuevo thread por voz", COL_SURFACE_HI, COL_TEXT,
                                 on_new_thread, NULL);

    // Detail sibling page
    s_ib.detail_page = lv_obj_create(page);
    lv_obj_t *dbody = buddy_ui_create_page_shell(s_ib.detail_page, "Thread", on_detail_back, NULL, NULL);
    lv_obj_set_hidden(s_ib.detail_page, true);

    lv_obj_t *card = buddy_ui_create_card(dbody, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 8, 0);

    s_ib.d_kind = lv_label_create(card);
    lv_obj_set_style_text_font(s_ib.d_kind, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_letter_space(s_ib.d_kind, 1, 0);

    s_ib.d_title = lv_label_create(card);
    lv_label_set_long_mode(s_ib.d_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ib.d_title, LV_PCT(100));
    lv_obj_set_style_text_color(s_ib.d_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ib.d_title, UI_FONT_TITLE, 0);

    s_ib.d_meta = lv_label_create(card);
    lv_obj_set_style_text_color(s_ib.d_meta, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ib.d_meta, UI_FONT_SMALL, 0);

    if (!s_ib.req) {
        s_ib.req = heap_caps_calloc(1, sizeof(*s_ib.req), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    s_ib.d_answer = lv_obj_create(dbody);
    lv_obj_set_size(s_ib.d_answer, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ib.d_answer, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ib.d_answer, 0, 0);
    lv_obj_set_style_pad_all(s_ib.d_answer, 0, 0);
    lv_obj_set_style_pad_top(s_ib.d_answer, 4, 0);
    lv_obj_set_flex_flow(s_ib.d_answer, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ib.d_answer, 10, 0);
    lv_obj_set_scrollable(s_ib.d_answer, false);
    lv_obj_set_hidden(s_ib.d_answer, true);

    lv_obj_t *msg = buddy_ui_create_card(dbody, LV_PCT(100), LV_SIZE_CONTENT);
    s_ib.d_text = lv_label_create(msg);
    lv_label_set_long_mode(s_ib.d_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ib.d_text, LV_PCT(100));
    lv_obj_set_style_text_color(s_ib.d_text, COL_ACCENT_SOFT, 0);
    lv_obj_set_style_text_font(s_ib.d_text, UI_FONT_BODY, 0);
    lv_obj_set_style_text_line_space(s_ib.d_text, 4, 0);

    s_ib.d_dictate = answer_btn(dbody, LV_SYMBOL_AUDIO "  Dictar mensaje", COL_SURFACE_HI, COL_TEXT, on_dictate, NULL);
    lv_obj_set_hidden(s_ib.d_dictate, true);

    s_ib.d_hint = lv_label_create(dbody);
    lv_obj_set_width(s_ib.d_hint, LV_PCT(100));
    lv_obj_set_style_text_align(s_ib.d_hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_ib.d_hint, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ib.d_hint, UI_FONT_SMALL, 0);

    build_voice_page(page);
    build_project_page(page);
}

lv_obj_t *buddy_ui_t3_get_main_page(void)
{
    return s_ib.t3_main_page;
}

void buddy_ui_t3_open_new_thread(void)
{
    open_new_thread_picker(false);
}

bool buddy_ui_t3_is_voice_open(void)
{
    return s_ib.v_open || buddy_audio_is_recording();
}

// ---------------- Avisos (buddy-notify) Screen ----------------

static void fill_notify_detail(void)
{
    const buddy_osvaldo_inbox_item_t *it = &s_ib.n_detail;
    kind_style_t ks = notify_style(it->level);
    buddy_ui_set_text_if_changed(s_ib.nd_kind, ks.name);
    lv_obj_set_style_text_color(s_ib.nd_kind, lv_color_hex(ks.color), 0);
    buddy_ui_set_text_if_changed(s_ib.nd_title, it->title[0] ? it->title : "Aviso");

    char meta[64];
    format_meta(meta, sizeof(meta), it, s_ib.n_detail_us);
    buddy_ui_set_text_if_changed(s_ib.nd_meta, meta);
    buddy_ui_set_text_if_changed(s_ib.nd_text, it->text[0] ? it->text : "Sin detalle adicional.");
}

static void on_notify_detail_back(lv_event_t *e)
{
    (void)e;
    s_ib.n_detail_open = false;
    buddy_ui_slide_pages(s_ib.n_detail_page, s_ib.n_main_page, false);
}

static void on_notify_row_clicked(lv_event_t *e)
{
    size_t row_idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (!s_ib.data || row_idx >= s_ib.n_item_count) return;
    size_t idx = s_ib.n_item_idx[row_idx];
    if (idx >= s_ib.data->item_count) return;
    s_ib.n_detail = s_ib.data->items[idx];
    s_ib.n_detail_us = s_ib.data_us;
    s_ib.n_detail_open = true;
    fill_notify_detail();
    buddy_ui_slide_pages(s_ib.n_main_page, s_ib.n_detail_page, true);
}

static void on_notify_row_dismiss(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target_obj(e);
    size_t row_idx = (size_t)(uintptr_t)lv_event_get_user_data(e);
    if (row_idx >= s_ib.n_item_count || s_ib.n_keys[row_idx][0] == '\0') return;
    if (btn) {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
        lv_obj_set_style_opa(btn, LV_OPA_40, 0);
    }
    buddy_osvaldo_notify_dismiss(s_ib.n_keys[row_idx]);
}

static void on_notify_detail_dismiss(lv_event_t *e)
{
    (void)e;
    if (s_ib.n_detail.key[0]) {
        buddy_osvaldo_notify_dismiss(s_ib.n_detail.key);
    }
    on_notify_detail_back(NULL);
}

static void on_notify_clear_all(lv_event_t *e)
{
    lv_obj_t *btn = lv_event_get_target_obj(e);
    if (btn) {
        lv_obj_add_state(btn, LV_STATE_DISABLED);
        lv_obj_set_style_opa(btn, LV_OPA_40, 0);
    }
    buddy_osvaldo_notify_dismiss_all();
}

static void rebuild_notify_list(void)
{
    const buddy_osvaldo_inbox_t *d = s_ib.data;
    lv_obj_clean(s_ib.n_list);
    memset(s_ib.n_age_lbls, 0, sizeof(s_ib.n_age_lbls));
    memset(s_ib.n_keys, 0, sizeof(s_ib.n_keys));
    s_ib.n_item_count = 0;

    for (size_t i = 0; i < d->item_count && i < BUDDY_OSVALDO_INBOX_MAX; i++) {
        if (d->items[i].kind == BUDDY_INBOX_NOTIFY) {
            s_ib.n_item_idx[s_ib.n_item_count] = i;
            strlcpy(s_ib.n_keys[s_ib.n_item_count], d->items[i].key, sizeof(s_ib.n_keys[0]));
            s_ib.n_item_count++;
        }
    }

    if (s_ib.n_clear_btn) {
        bool has_notes = (s_ib.n_item_count > 0);
        lv_obj_set_hidden(s_ib.n_clear_btn, !has_notes);
        lv_obj_remove_state(s_ib.n_clear_btn, LV_STATE_DISABLED);
        lv_obj_set_style_opa(s_ib.n_clear_btn, LV_OPA_COVER, 0);
    }

    if (s_ib.n_item_count == 0) {
        switch (d->state) {
        case BUDDY_INBOX_STATE_OK:
            add_list_note(s_ib.n_list, "Sin avisos pendientes", COL_MUTED);
            add_list_note(s_ib.n_list, "Envia avisos con buddy-notify desde osvaldo", COL_DIM);
            break;
        case BUDDY_INBOX_STATE_UNSUPPORTED:
            add_list_note(s_ib.n_list, "Actualiza el servidor en osvaldo", COL_WARN);
            break;
        case BUDDY_INBOX_STATE_ERROR:
            add_list_note(s_ib.n_list, "Sin conexion con osvaldo", COL_MUTED);
            break;
        default:
            add_list_note(s_ib.n_list, "Cargando...", COL_MUTED);
            break;
        }
        return;
    }

    for (size_t r = 0; r < s_ib.n_item_count; r++) {
        const buddy_osvaldo_inbox_item_t *it = &d->items[s_ib.n_item_idx[r]];
        kind_style_t ks = notify_style(it->level);

        // Row wrapper holding tappable content card + 1-tap X dismiss button
        lv_obj_t *wrap = lv_obj_create(s_ib.n_list);
        lv_obj_set_size(wrap, LV_PCT(100), INBOX_ROW_H);
        lv_obj_set_style_bg_opa(wrap, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(wrap, 0, 0);
        lv_obj_set_style_pad_all(wrap, 0, 0);
        lv_obj_set_flex_flow(wrap, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(wrap, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(wrap, 8, 0);
        lv_obj_set_scrollable(wrap, false);

        lv_obj_t *row = lv_button_create(wrap);
        lv_obj_set_flex_grow(row, 1);
        lv_obj_set_height(row, LV_PCT(100));
        lv_obj_set_style_bg_color(row, COL_SURFACE, 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, COL_SURFACE_HI, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(row, lv_color_hex(ks.color), 0);
        lv_obj_set_style_border_width(row, 1, 0);
        lv_obj_set_style_shadow_width(row, 0, 0);
        lv_obj_set_style_radius(row, 22, 0);
        lv_obj_set_style_pad_hor(row, 14, 0);
        lv_obj_set_style_pad_ver(row, 0, 0);
        lv_obj_add_event_cb(row, on_notify_row_clicked, LV_EVENT_CLICKED, (void *)(uintptr_t)r);

        lv_obj_t *glyph = lv_label_create(row);
        lv_label_set_text(glyph, ks.glyph);
        lv_obj_set_width(glyph, 32);
        lv_obj_set_style_text_align(glyph, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_style_text_color(glyph, lv_color_hex(ks.color), 0);
        lv_obj_set_style_text_font(glyph, UI_FONT_TITLE, 0);
        lv_obj_align(glyph, LV_ALIGN_LEFT_MID, 0, 0);

        int32_t text_w = UI_CONTENT_W - 64 - 8 - 28 - 32 - 10;
        lv_obj_t *t = lv_label_create(row);
        lv_label_set_text(t, it->title[0] ? it->title : "Aviso");
        lv_label_set_long_mode(t, LV_LABEL_LONG_DOT);
        lv_obj_set_width(t, text_w);
        lv_obj_set_style_text_color(t, COL_TEXT, 0);
        lv_obj_set_style_text_font(t, UI_FONT_BODY, 0);
        lv_obj_align(t, LV_ALIGN_TOP_LEFT, 40, 14);

        lv_obj_t *m = lv_label_create(row);
        char meta[64];
        format_meta(meta, sizeof(meta), it, s_ib.data_us);
        lv_label_set_text(m, meta);
        lv_label_set_long_mode(m, LV_LABEL_LONG_DOT);
        lv_obj_set_width(m, text_w);
        lv_obj_set_style_text_color(m, COL_MUTED, 0);
        lv_obj_set_style_text_font(m, UI_FONT_SMALL, 0);
        lv_obj_align(m, LV_ALIGN_TOP_LEFT, 40, 46);
        s_ib.n_age_lbls[r] = m;

        // Direct 1-tap dismiss button (64x86 px — huge watch-grade target)
        lv_obj_t *xbtn = lv_button_create(wrap);
        lv_obj_set_size(xbtn, 64, INBOX_ROW_H);
        lv_obj_set_style_bg_color(xbtn, COL_SURFACE_HI, 0);
        lv_obj_set_style_bg_opa(xbtn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(xbtn, COL_ERR, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(xbtn, COL_BORDER, 0);
        lv_obj_set_style_border_width(xbtn, 1, 0);
        lv_obj_set_style_shadow_width(xbtn, 0, 0);
        lv_obj_set_style_radius(xbtn, 22, 0);
        lv_obj_add_event_cb(xbtn, on_notify_row_dismiss, LV_EVENT_CLICKED, (void *)(uintptr_t)r);

        lv_obj_t *xl = lv_label_create(xbtn);
        lv_label_set_text(xl, LV_SYMBOL_CLOSE);
        lv_obj_set_style_text_color(xl, COL_ACCENT_SOFT, 0);
        lv_obj_set_style_text_font(xl, UI_FONT_TITLE, 0);
        lv_obj_center(xl);
    }
}

void buddy_ui_notify_build(lv_obj_t *page, lv_event_cb_t back_cb)
{
    ensure_data_alloc();
    lv_obj_set_size(page, BSP_LCD_H_RES, BSP_LCD_V_RES);
    lv_obj_set_style_bg_color(page, COL_BG, 0);
    lv_obj_set_style_bg_opa(page, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(page, 0, 0);
    lv_obj_set_style_pad_all(page, 0, 0);
    lv_obj_set_scrollable(page, false);

    s_ib.n_main_page = lv_obj_create(page);
    lv_obj_t *bar = NULL;
    lv_obj_t *body = buddy_ui_create_page_shell(s_ib.n_main_page, "Avisos", back_cb, NULL, &bar);

    if (bar) {
        s_ib.n_clear_btn = lv_button_create(bar);
        lv_obj_set_size(s_ib.n_clear_btn, 102, 46);
        lv_obj_align(s_ib.n_clear_btn, LV_ALIGN_RIGHT_MID, 0, 0);
        lv_obj_set_style_bg_color(s_ib.n_clear_btn, COL_SURFACE_HI, 0);
        lv_obj_set_style_bg_opa(s_ib.n_clear_btn, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(s_ib.n_clear_btn, COL_BORDER, LV_STATE_PRESSED);
        lv_obj_set_style_border_color(s_ib.n_clear_btn, COL_BORDER, 0);
        lv_obj_set_style_border_width(s_ib.n_clear_btn, 1, 0);
        lv_obj_set_style_shadow_width(s_ib.n_clear_btn, 0, 0);
        lv_obj_set_style_radius(s_ib.n_clear_btn, 23, 0);
        lv_obj_add_event_cb(s_ib.n_clear_btn, on_notify_clear_all, LV_EVENT_CLICKED, NULL);
        lv_obj_set_hidden(s_ib.n_clear_btn, true);

        lv_obj_t *cl = lv_label_create(s_ib.n_clear_btn);
        lv_label_set_text(cl, "Limpiar");
        lv_obj_set_style_text_color(cl, COL_ACCENT_SOFT, 0);
        lv_obj_set_style_text_font(cl, UI_FONT_SMALL, 0);
        lv_obj_center(cl);
    }

    s_ib.n_list = lv_obj_create(body);
    lv_obj_set_size(s_ib.n_list, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_bg_opa(s_ib.n_list, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(s_ib.n_list, 0, 0);
    lv_obj_set_style_pad_all(s_ib.n_list, 0, 0);
    lv_obj_set_flex_flow(s_ib.n_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_ib.n_list, 10, 0);
    lv_obj_set_scrollable(s_ib.n_list, false);
    add_list_note(s_ib.n_list, "Cargando...", COL_MUTED);

    // Detail sibling page for long notification text
    s_ib.n_detail_page = lv_obj_create(page);
    lv_obj_t *dbody = buddy_ui_create_page_shell(s_ib.n_detail_page, "Aviso", on_notify_detail_back, NULL, NULL);
    lv_obj_set_hidden(s_ib.n_detail_page, true);

    lv_obj_t *card = buddy_ui_create_card(dbody, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(card, 8, 0);

    s_ib.nd_kind = lv_label_create(card);
    lv_obj_set_style_text_font(s_ib.nd_kind, UI_FONT_CAPTION, 0);
    lv_obj_set_style_text_letter_space(s_ib.nd_kind, 1, 0);

    s_ib.nd_title = lv_label_create(card);
    lv_label_set_long_mode(s_ib.nd_title, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ib.nd_title, LV_PCT(100));
    lv_obj_set_style_text_color(s_ib.nd_title, COL_TEXT, 0);
    lv_obj_set_style_text_font(s_ib.nd_title, UI_FONT_TITLE, 0);

    s_ib.nd_meta = lv_label_create(card);
    lv_obj_set_style_text_color(s_ib.nd_meta, COL_MUTED, 0);
    lv_obj_set_style_text_font(s_ib.nd_meta, UI_FONT_SMALL, 0);

    lv_obj_t *msg = buddy_ui_create_card(dbody, LV_PCT(100), LV_SIZE_CONTENT);
    s_ib.nd_text = lv_label_create(msg);
    lv_label_set_long_mode(s_ib.nd_text, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(s_ib.nd_text, LV_PCT(100));
    lv_obj_set_style_text_color(s_ib.nd_text, COL_ACCENT_SOFT, 0);
    lv_obj_set_style_text_font(s_ib.nd_text, UI_FONT_BODY, 0);
    lv_obj_set_style_text_line_space(s_ib.nd_text, 4, 0);

    s_ib.nd_dismiss = answer_btn(dbody, LV_SYMBOL_TRASH "  Descartar", COL_SURFACE_HI, COL_TEXT,
                                 on_notify_detail_dismiss, NULL);
}

// ---------------- Lifecycle & Updates ----------------

void buddy_ui_t3_set_visible(bool visible)
{
    s_ib.t3_visible = visible;
    buddy_osvaldo_set_inbox_wanted(s_ib.t3_visible || s_ib.notify_visible);
    if (!visible && s_ib.detail_open) {
        s_ib.req_active = false;
        buddy_osvaldo_request_clear();
    }
    if (!visible && s_ib.v_open) voice_stop_all();
    if (visible && s_ib.t3_main_page) {
        s_ib.detail_open = false;
        s_ib.req_active = false;
        buddy_osvaldo_request_clear();
        if (s_ib.v_open) voice_stop_all();
        if (s_ib.voice_page) lv_obj_set_hidden(s_ib.voice_page, true);
        if (s_ib.proj_page) lv_obj_set_hidden(s_ib.proj_page, true);
        if (s_ib.detail_page) lv_obj_set_hidden(s_ib.detail_page, true);
        lv_obj_set_pos(s_ib.t3_main_page, 0, 0);
        lv_obj_set_hidden(s_ib.t3_main_page, false);
        lv_obj_t *body = (lv_obj_get_child_count(s_ib.t3_main_page) >= 2) ? lv_obj_get_child(s_ib.t3_main_page, 1) : NULL;
        if (body) lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
        s_ib.last_t3_gen = UINT32_MAX;
    }
}

void buddy_ui_notify_set_visible(bool visible)
{
    s_ib.notify_visible = visible;
    buddy_osvaldo_set_inbox_wanted(s_ib.t3_visible || s_ib.notify_visible);
    if (visible && s_ib.n_main_page) {
        s_ib.n_detail_open = false;
        if (s_ib.n_detail_page) lv_obj_set_hidden(s_ib.n_detail_page, true);
        lv_obj_set_pos(s_ib.n_main_page, 0, 0);
        lv_obj_set_hidden(s_ib.n_main_page, false);
        lv_obj_t *body = (lv_obj_get_child_count(s_ib.n_main_page) >= 2) ? lv_obj_get_child(s_ib.n_main_page, 1) : NULL;
        if (body) lv_obj_scroll_to_y(body, 0, LV_ANIM_OFF);
        s_ib.last_notify_gen = UINT32_MAX;
    }
}

void buddy_ui_t3_update(const buddy_osvaldo_status_t *osv)
{
    if (!s_ib.t3_visible || !s_ib.t3_list) return;
    pull_inbox_snapshot();
    if (!s_ib.data) return;

    if (s_ib.t3_active_lbl) {
        char act[28] = "";
        if (osv && osv->reachable && osv->running > 0) {
            snprintf(act, sizeof(act), LV_SYMBOL_BULLET " %u activo%s",
                     (unsigned)osv->running, osv->running == 1 ? "" : "s");
        }
        buddy_ui_set_text_if_changed(s_ib.t3_active_lbl, act);
    }

    if (s_ib.data->gen != s_ib.last_t3_gen) {
        s_ib.last_t3_gen = s_ib.data->gen;
        rebuild_t3_list();

        if (s_ib.detail_open) {
            for (size_t i = 0; i < s_ib.data->item_count; i++) {
                if (strcmp(s_ib.data->items[i].id, s_ib.detail.id) == 0) {
                    s_ib.detail = s_ib.data->items[i];
                    s_ib.detail_us = s_ib.data_us;
                    break;
                }
            }
        }
    } else {
        for (size_t r = 0; r < s_ib.t3_item_count && r < BUDDY_OSVALDO_INBOX_MAX; r++) {
            if (!s_ib.t3_age_lbls[r]) continue;
            size_t idx = s_ib.t3_item_idx[r];
            if (idx >= s_ib.data->item_count) continue;
            char meta[64];
            format_meta(meta, sizeof(meta), &s_ib.data->items[idx], s_ib.data_us);
            buddy_ui_set_text_if_changed(s_ib.t3_age_lbls[r], meta);
        }
    }

    if (s_ib.detail_open) {
        sync_request();
        fill_detail();
    }
}

void buddy_ui_notify_update(void)
{
    if (!s_ib.notify_visible || !s_ib.n_list) return;
    pull_inbox_snapshot();
    if (!s_ib.data) return;

    if (s_ib.data->gen != s_ib.last_notify_gen) {
        s_ib.last_notify_gen = s_ib.data->gen;
        rebuild_notify_list();
    } else {
        for (size_t r = 0; r < s_ib.n_item_count && r < BUDDY_OSVALDO_INBOX_MAX; r++) {
            if (!s_ib.n_age_lbls[r]) continue;
            size_t idx = s_ib.n_item_idx[r];
            if (idx >= s_ib.data->item_count) continue;
            char meta[64];
            format_meta(meta, sizeof(meta), &s_ib.data->items[idx], s_ib.data_us);
            buddy_ui_set_text_if_changed(s_ib.n_age_lbls[r], meta);
        }
    }

    if (s_ib.n_detail_open) {
        fill_notify_detail();
    }
}
