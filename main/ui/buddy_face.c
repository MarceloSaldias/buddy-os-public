#include "buddy_face.h"

#include <math.h>
#include <stddef.h>
#include <string.h>

#define FACE_PI 3.14159265f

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

static inline float bellf(float t, float mid, float w)
{
    float d = (t - mid) / w;
    return expf(-(d * d));
}

static inline void set2(float v[2], float a, float b)
{
    v[0] = a;
    v[1] = b;
}

static const char *const s_expr_names[FACE_EXPR_COUNT] = {
    "idle", "listen", "offline", "working", "question", "done", "sleep",
    "sorpresa", "molesto", "triste", "sospecha", "pensando", "contento",
    "orgulloso", "cansado", "asustado", "aburrido", "impaciente", "cargando",
};

static const char *const s_react_names[FACE_REACT_COUNT] = {
    "none", "pop", "hola", "guino", "bostezo", "risa", "suspiro", "doble",
    "caricia", "ay", "no", "mareo",
};

// Order of palettes in eye_top/eye_bot:
//   [NORMAL, WARM_WORK, ALERT, SLEEP, TIRED, CHARGE]
static const avatar_style_spec_t s_avatar_specs[AVATAR_STYLE_COUNT] = {
    [AVATAR_CLASSIC] = {
        .name = "Clásico",
        .tagline = "Porcelana cálida",
        .w_scale = 1.00f, .h_scale = 1.00f, .r_ratio = 0.34f, .gap_delta = 0.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xF4F0E6, 0xF7D9BD, 0xFFD9B0, 0x6C675D, 0xB4AC9E, 0xEEF6F1 },
        .eye_bot = { 0xD8D0BF, 0xD49D74, 0xD89362, 0x47433C, 0x857F74, 0xA9D2C0 },
        .dot_hex = 0x98C7B3,
        .ear_kind = AVATAR_EAR_NONE,
        .eye_detail = AVATAR_EYE_DETAIL_NONE,
        .mouth_kind = AVATAR_MOUTH_NONE,
    },
    [AVATAR_CAT] = {
        .name = "Gatito",
        .tagline = "Orejitas y bigote :3",
        .w_scale = 1.00f, .h_scale = 0.98f, .r_ratio = 0.44f, .gap_delta = 0.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xFFF4E8, 0xFFE2C8, 0xFFD2B4, 0x7A6A5F, 0xC4B0A2, 0xEEF7F0 },
        .eye_bot = { 0xE4CBB8, 0xD9A47D, 0xD98F6A, 0x52463E, 0x948377, 0xAED4BC },
        .dot_hex = 0xF28B9C,
        .ear_outer_hex = 0xD8B9A6, .ear_inner_hex = 0xF28B9C,
        .blush_hex = 0xF28B9C, .nose_hex = 0xF28B9C, .accent_hex = 0xE4CBB8,
        .ear_kind = AVATAR_EAR_CAT,
        .eye_detail = AVATAR_EYE_DETAIL_SPARKLE,
        .mouth_kind = AVATAR_MOUTH_CAT,
    },
    [AVATAR_MOCHI] = {
        .name = "Mochi",
        .tagline = "Kawaii y rubor",
        .w_scale = 1.06f, .h_scale = 1.04f, .r_ratio = 0.50f, .gap_delta = -2.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xFFF8F0, 0xFFE0CC, 0xFFD4C2, 0x786B63, 0xC2B2A9, 0xF0F9F4 },
        .eye_bot = { 0xF3D9C4, 0xDDA686, 0xDE8F79, 0x514842, 0x92847D, 0xB4DBCA },
        .dot_hex = 0xE88574,
        .blush_hex = 0xE88574,
        .ear_kind = AVATAR_EAR_NONE,
        .eye_detail = AVATAR_EYE_DETAIL_SPARKLE,
        .mouth_kind = AVATAR_MOUTH_NONE,
    },
    [AVATAR_CYBER] = {
        .name = "Ciber",
        .tagline = "Visor neón cian",
        .w_scale = 1.13f, .h_scale = 0.86f, .r_ratio = 0.16f, .gap_delta = 2.0f, .eye_tilt_deg = 0,
        .eye_top = { 0x7BF2FF, 0xFFB870, 0xFF7B93, 0x2B6375, 0x5A99AD, 0x7BFFCF },
        .eye_bot = { 0x24A5D6, 0xD47428, 0xC93855, 0x173A47, 0x356878, 0x28B88A },
        .dot_hex = 0x7BF2FF,
        .accent_hex = 0x7BF2FF,
        .ear_kind = AVATAR_EAR_NONE,
        .eye_detail = AVATAR_EYE_DETAIL_SCANLINES,
        .mouth_kind = AVATAR_MOUTH_NONE,
        .has_visor_glow = true,
    },
    [AVATAR_PIXEL] = {
        .name = "Pixel",
        .tagline = "8-bit fósforo",
        .w_scale = 0.98f, .h_scale = 0.96f, .r_ratio = 0.00f, .gap_delta = 2.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xA6F5B0, 0xFFE680, 0xFF9482, 0x3A6347, 0x76A880, 0xC0FFCC },
        .eye_bot = { 0x55B874, 0xCC9E2E, 0xC94F3E, 0x213B29, 0x4A7856, 0x62C982 },
        .dot_hex = 0xA6F5B0,
        .accent_hex = 0xE6FFEA,
        .ear_kind = AVATAR_EAR_NONE,
        .eye_detail = AVATAR_EYE_DETAIL_PIXEL,
        .mouth_kind = AVATAR_MOUTH_NONE,
    },
    [AVATAR_BUNNY] = {
        .name = "Conejito",
        .tagline = "Orejas largas",
        .w_scale = 0.85f, .h_scale = 1.08f, .r_ratio = 0.48f, .gap_delta = -4.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xFAF4FC, 0xFCE0EC, 0xFFD4E0, 0x726978, 0xBEB4C4, 0xF0FAF5 },
        .eye_bot = { 0xDFD2E8, 0xD9A7BC, 0xDC8EA6, 0x4C4552, 0x8F8596, 0xB3D9C8 },
        .dot_hex = 0xF4A6BE,
        .ear_outer_hex = 0xEDE4F2, .ear_inner_hex = 0xF4A6BE,
        .blush_hex = 0xF4A6BE, .nose_hex = 0xF4A6BE,
        .ear_kind = AVATAR_EAR_BUNNY,
        .eye_detail = AVATAR_EYE_DETAIL_SPARKLE,
        .mouth_kind = AVATAR_MOUTH_BUNNY,
    },
    [AVATAR_OWL] = {
        .name = "Búho",
        .tagline = "Pupila ámbar y pico",
        .w_scale = 1.12f, .h_scale = 1.06f, .r_ratio = 0.50f, .gap_delta = 2.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xFFD278, 0xFFB85C, 0xFF9666, 0x6E5528, 0xBA9A5A, 0xD8F2A8 },
        .eye_bot = { 0xD48A28, 0xC76C1E, 0xC94F2A, 0x473618, 0x856B38, 0x8BB858 },
        .dot_hex = 0xFFD278,
        .ear_outer_hex = 0x9E7548, .ear_inner_hex = 0x694A2A,
        .nose_hex = 0xF6B94E, .accent_hex = 0x16120E,
        .ear_kind = AVATAR_EAR_OWL_TUFTS,
        .eye_detail = AVATAR_EYE_DETAIL_PUPIL,
        .mouth_kind = AVATAR_MOUTH_BEAK,
    },
    [AVATAR_ALIEN] = {
        .name = "Alien",
        .tagline = "Antena y ojos lima",
        .w_scale = 1.06f, .h_scale = 0.86f, .r_ratio = 0.46f, .gap_delta = 4.0f, .eye_tilt_deg = 14,
        .eye_top = { 0xC2FF6B, 0xFFE36B, 0xFF8A75, 0x446326, 0x8BB85C, 0x7BFFB8 },
        .eye_bot = { 0x5BC438, 0xC79E22, 0xC94836, 0x263B14, 0x597D38, 0x2EB875 },
        .dot_hex = 0xC2FF6B,
        .accent_hex = 0xC2FF6B,
        .ear_kind = AVATAR_EAR_NONE,
        .eye_detail = AVATAR_EYE_DETAIL_SPARKLE,
        .mouth_kind = AVATAR_MOUTH_NONE,
        .has_antenna = true,
    },
    [AVATAR_BEAR] = {
        .name = "Osito",
        .tagline = "Orejitas y hocico miel",
        .w_scale = 0.86f, .h_scale = 0.86f, .r_ratio = 0.50f, .gap_delta = -6.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xFFEAD2, 0xFFD9B0, 0xFFC29E, 0x6E5845, 0xB89B82, 0xEEF5E4 },
        .eye_bot = { 0xD8A97C, 0xCC8D5A, 0xCC744E, 0x4A3A2D, 0x876E5A, 0xB2CF9B },
        .dot_hex = 0xD99B66,
        .ear_outer_hex = 0xC4834D, .ear_inner_hex = 0x6E4424,
        .blush_hex = 0xE09668, .snout_hex = 0xE8C8A4, .nose_hex = 0x4A2E1B,
        .ear_kind = AVATAR_EAR_BEAR,
        .eye_detail = AVATAR_EYE_DETAIL_SPARKLE,
        .mouth_kind = AVATAR_MOUTH_BEAR,
    },
    [AVATAR_GHOST] = {
        .name = "Fantasmita",
        .tagline = "Violeta etéreo",
        .w_scale = 0.84f, .h_scale = 1.16f, .r_ratio = 0.50f, .gap_delta = -4.0f, .eye_tilt_deg = 0,
        .eye_top = { 0xD6BCFF, 0xF2B8FF, 0xFF9AC2, 0x524278, 0x9C88C4, 0xB8F5FF },
        .eye_bot = { 0x8560F0, 0xB568E0, 0xD44C88, 0x33274F, 0x68588F, 0x5CC4E0 },
        .dot_hex = 0xD6BCFF,
        .blush_hex = 0xE879F9, .accent_hex = 0xC8A8FF,
        .ear_kind = AVATAR_EAR_NONE,
        .eye_detail = AVATAR_EYE_DETAIL_SPARKLE,
        .mouth_kind = AVATAR_MOUTH_NONE,
        .has_ghost_sparks = true,
    },
};

const avatar_style_spec_t *avatar_style_get_spec(avatar_style_t style)
{
    if ((unsigned)style >= AVATAR_STYLE_COUNT) {
        style = AVATAR_CLASSIC;
    }
    return &s_avatar_specs[style];
}

const char *avatar_style_name(avatar_style_t style)
{
    return avatar_style_get_spec(style)->name;
}

const char *face_expr_name(face_expr_t e)
{
    return ((unsigned)e < FACE_EXPR_COUNT) ? s_expr_names[e] : "?";
}

const char *face_react_name(face_react_t r)
{
    return ((unsigned)r < FACE_REACT_COUNT) ? s_react_names[r] : "?";
}

static void pose_neutral(face_pose_t *p)
{
    memset(p, 0, sizeof(*p));
    set2(p->sx, 1.0f, 1.0f);
    set2(p->sy, 1.0f, 1.0f);
    set2(p->open, 1.0f, 1.0f);
}

void face_target(face_expr_t e, float t, float effort, face_pose_t *p, face_palette_t *pal)
{
    pose_neutral(p);
    face_palette_t pl = FACE_PAL_NORMAL;
    float ef = effort;

    switch (e) {
    case FACE_EXPR_WORKING: {
        // Relaxed, friendly eyes behind the reading glasses (no angry brow or jitter)
        set2(p->sx, 0.92f, 0.92f);
        set2(p->sy, 0.90f, 0.90f);
        p->base_y = -24.0f;
        if (ef > 0.78f) pl = FACE_PAL_WARM_WORK;
        break;
    }
    case FACE_EXPR_QUESTION:
    case FACE_EXPR_IMPACIENTE: {
        float pulse = sinf(t * 4.5f) * 0.03f;
        set2(p->sx, 0.84f, 1.08f + pulse);
        set2(p->sy, 0.80f, 1.14f + pulse);
        set2(p->dy, 9.0f, -11.0f);
        if (e == FACE_EXPR_IMPACIENTE) {
            // Restless little hops while the question keeps waiting
            float b = -fabsf(sinf(t * 5.5f)) * 9.0f;
            set2(p->dy, 9.0f + b, -11.0f + b);
        }
        pl = FACE_PAL_ALERT;
        break;
    }
    case FACE_EXPR_DONE:
        p->smile = 1.0f;
        p->base_y = -8.0f;
        set2(p->sx, 1.09f, 1.09f);
        break;
    case FACE_EXPR_OFFLINE:
        set2(p->sx, 0.80f, 1.08f);
        set2(p->sy, 0.72f, 1.12f);
        set2(p->dy, 9.0f, -9.0f);
        pl = FACE_PAL_ALERT;
        break;
    case FACE_EXPR_LISTEN: {
        float sx = 1.12f + 0.04f * sinf(t * 5.0f);
        set2(p->sx, sx, sx);
        set2(p->sy, 0.86f, 0.86f);
        set2(p->dy, sinf(t * 4.2f) * 4.0f - 5.0f, sinf(t * 4.2f + 0.45f) * 4.0f - 5.0f);
        break;
    }
    case FACE_EXPR_SLEEP:
        set2(p->open, 0.16f, 0.16f);
        set2(p->sx, 1.10f, 1.10f);
        p->base_y = 18.0f;
        pl = FACE_PAL_SLEEP;
        break;
    case FACE_EXPR_SORPRESA:
        set2(p->sx, 1.18f, 1.18f);
        set2(p->sy, 1.30f, 1.30f);
        p->base_y = -8.0f;
        break;
    case FACE_EXPR_MOLESTO:
        set2(p->ang, 22.0f, 22.0f);
        set2(p->depth, 0.46f, 0.46f);
        set2(p->lid, 0.14f, 0.14f);
        set2(p->sx, 1.04f, 1.04f);
        p->gap = -6.0f;
        break;
    case FACE_EXPR_TRISTE:
        set2(p->ang, -22.0f, -22.0f);
        set2(p->depth, 0.50f, 0.50f);
        set2(p->sy, 0.92f, 0.92f);
        set2(p->sx, 0.96f, 0.96f);
        p->base_y = 18.0f;
        break;
    case FACE_EXPR_SOSPECHA:
        set2(p->depth, 0.40f, 0.20f);
        set2(p->lid, 0.30f, 0.10f);
        set2(p->ang, 0.0f, -4.0f);
        set2(p->sx, 1.06f, 1.02f);
        break;
    case FACE_EXPR_PENSANDO:
        set2(p->sx, 0.90f, 1.02f);
        set2(p->sy, 0.88f, 1.05f);
        set2(p->dy, 4.0f, -4.0f);
        set2(p->ang, 7.0f, 0.0f);
        set2(p->depth, 0.22f, 0.0f);
        break;
    case FACE_EXPR_CONTENTO:
        p->smile = 0.55f;
        set2(p->sx, 1.04f, 1.04f);
        break;
    case FACE_EXPR_ORGULLOSO:
        p->smile = 0.85f;
        set2(p->open, 0.72f, 0.72f);
        set2(p->sx, 1.08f, 1.08f);
        p->base_y = -10.0f;
        break;
    case FACE_EXPR_CANSADO:
        set2(p->open, 0.50f, 0.50f);
        set2(p->ang, -6.0f, -6.0f);
        set2(p->depth, 0.10f, 0.10f);
        set2(p->sx, 1.06f, 1.06f);
        p->base_y = 12.0f;
        pl = FACE_PAL_TIRED;
        break;
    case FACE_EXPR_ASUSTADO:
        set2(p->sx, 0.78f, 0.78f);
        set2(p->sy, 0.84f, 0.84f);
        p->jitter = 0.75f;
        p->base_y = -4.0f;
        break;
    case FACE_EXPR_ABURRIDO:
        set2(p->depth, 0.52f, 0.52f);
        set2(p->sx, 1.06f, 1.06f);
        p->base_y = 6.0f;
        break;
    case FACE_EXPR_CARGANDO: {
        // Sage eyes that swell gently, like a slow charge pulse (no cheek mask:
        // it would redraw ~20% of the screen for a barely visible curve)
        float g = 0.5f + 0.5f * sinf(t * 1.6f);
        set2(p->sx, 1.0f + 0.03f * g, 1.0f + 0.03f * g);
        set2(p->sy, 1.0f + 0.03f * g, 1.0f + 0.03f * g);
        pl = FACE_PAL_CHARGE;
        break;
    }
    case FACE_EXPR_IDLE:
    default:
        break;
    }

    if (pal) *pal = pl;
}

void face_apply_mood(face_expr_t e, float humor, float energy, face_pose_t *p)
{
    if (e != FACE_EXPR_IDLE && e != FACE_EXPR_ABURRIDO) return;

    float k = clampf((humor - 0.55f) / 0.45f, -1.0f, 1.0f);
    if (k > 0.0f) {
        // Perky: a touch taller and higher
        for (int i = 0; i < 2; i++) p->sy[i] *= 1.0f + 0.05f * k;
        p->base_y -= 4.0f * k;
    } else if (k < 0.0f) {
        // Glum: outer brows droop a little, face sinks
        float g = -k;
        for (int i = 0; i < 2; i++) {
            p->depth[i] = fmaxf(p->depth[i], 0.22f * g);
            if (p->ang[i] == 0.0f) p->ang[i] = -12.0f * g;
        }
        p->base_y += 5.0f * g;
    }

    if (energy < 0.4f) {
        // Heavy lids when the battery of the soul runs low
        float tired = (0.4f - energy) / 0.4f;
        for (int i = 0; i < 2; i++) p->open[i] *= 1.0f - 0.30f * tired;
        p->base_y += 4.0f * tired;
    }
}

static float blend1(float *v, float tgt, float k)
{
    *v = lerpf(*v, tgt, k);
    return fabsf(tgt - *v);
}

float face_blend(face_pose_t *cur, const face_pose_t *tgt, float k)
{
    float m = 0.0f;
    for (int i = 0; i < 2; i++) {
        m = fmaxf(m, blend1(&cur->sx[i], tgt->sx[i], k));
        m = fmaxf(m, blend1(&cur->sy[i], tgt->sy[i], k));
        m = fmaxf(m, blend1(&cur->dx[i], tgt->dx[i], k) / 40.0f);
        m = fmaxf(m, blend1(&cur->dy[i], tgt->dy[i], k) / 40.0f);
        m = fmaxf(m, blend1(&cur->open[i], tgt->open[i], k));
        m = fmaxf(m, blend1(&cur->ang[i], tgt->ang[i], k) / 40.0f);
        m = fmaxf(m, blend1(&cur->depth[i], tgt->depth[i], k));
        m = fmaxf(m, blend1(&cur->lid[i], tgt->lid[i], k));
    }
    m = fmaxf(m, blend1(&cur->smile, tgt->smile, k));
    m = fmaxf(m, blend1(&cur->base_y, tgt->base_y, k) / 40.0f);
    m = fmaxf(m, blend1(&cur->gap, tgt->gap, k) / 40.0f);
    m = fmaxf(m, blend1(&cur->jitter, tgt->jitter, k));
    return m;
}

bool face_gaze_target(face_expr_t e, float t, float effort, float *x, float *y)
{
    float gx = 0.0f, gy = 0.0f;
    switch (e) {
    case FACE_EXPR_SLEEP:
        gy = 0.22f;
        break;
    case FACE_EXPR_DONE:
    case FACE_EXPR_ORGULLOSO:
        gy = -0.14f;
        break;
    case FACE_EXPR_QUESTION: {
        // Glance eagerly between the user and the floating '?' badge
        float k = 0.5f + 0.5f * sinf(t * 1.4f);
        gx = lerpf(0.05f, 0.36f, k);
        gy = lerpf(-0.08f, -0.34f, k);
        break;
    }
    case FACE_EXPR_IMPACIENTE:
        gx = sinf(t * 0.7f) * 0.08f;
        gy = -0.04f;
        break;
    case FACE_EXPR_WORKING: {
        // Stepped reading saccades across a code line + carriage return
        float rate = 0.75f + effort * 1.15f;
        float prog = t * rate;
        int line = (int)floorf(prog);
        float frac = prog - (float)line;
        float sp = frac * 4.0f;
        float step_idx = floorf(sp);
        float ease = smoothf(sp - step_idx);
        float u = clampf((step_idx + ease * 0.35f) / 4.0f, 0.0f, 1.0f);
        gx = (frac > 0.90f) ? -0.34f : lerpf(-0.34f, 0.36f, u);
        gy = 0.34f + (float)((line % 3) - 1) * 0.03f;
        break;
    }
    case FACE_EXPR_OFFLINE:
        gx = sinf(t * 1.45f) * 0.42f;
        gy = -0.16f + cosf(t * 1.05f) * 0.08f;
        break;
    case FACE_EXPR_LISTEN:
        gx = sinf(t * 0.9f) * 0.12f;
        gy = -0.12f;
        break;
    case FACE_EXPR_TRISTE:
        gx = sinf(t * 0.4f) * 0.10f;
        gy = 0.38f;
        break;
    case FACE_EXPR_SOSPECHA:
        // Side-eye that slides left and right (eased, so it never jumps)
        gx = 0.55f * tanhf(3.0f * sinf(t * 0.9f));
        gy = 0.04f;
        break;
    case FACE_EXPR_PENSANDO:
        gx = 0.42f + sinf(t * 0.8f) * 0.05f;
        gy = -0.46f;
        break;
    case FACE_EXPR_ABURRIDO:
        gx = sinf(t * 0.33f) * 0.5f;
        gy = 0.12f + sinf(t * 0.21f) * 0.08f;
        break;
    case FACE_EXPR_ASUSTADO:
        gx = sinf(t * 2.3f) * 0.25f;
        gy = -0.1f;
        break;
    case FACE_EXPR_CANSADO:
        gx = sinf(t * 0.5f) * 0.12f;
        gy = 0.24f;
        break;
    default:
        return false;
    }
    *x = gx;
    *y = gy;
    return true;
}

// ---------------------------------------------------------------------------
// Life: random blinks and idle saccades
// ---------------------------------------------------------------------------

float face_life_rand(face_life_t *life)
{
    // xorshift32
    uint32_t x = life->rng ? life->rng : 0x9E3779B9u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    life->rng = x;
    return (float)(x >> 8) / 16777216.0f;
}

void face_life_init(face_life_t *life, uint32_t seed, float t)
{
    memset(life, 0, sizeof(*life));
    life->rng = seed ? seed : 0x9E3779B9u;
    life->blink_scale = 1.0f;
    life->next_blink = t + 1.5f + face_life_rand(life) * 2.0f;
    life->blink_at = -100.0f;
    life->blink2_at = -100.0f;
    life->sacc_next = t + 1.0f;
}

void face_life_tick(face_life_t *life, float t, face_expr_t e)
{
    if (e == FACE_EXPR_SLEEP) {
        // Keep the schedule fresh so the first blink after waking is not instant
        life->next_blink = t + 1.2f + face_life_rand(life) * 2.0f;
        return;
    }
    if (t < life->next_blink) return;

    life->blink_at = t;
    life->blink2_at = (face_life_rand(life) < 0.18f) ? t + 0.30f : -100.0f;
    float slow = (e == FACE_EXPR_CANSADO || e == FACE_EXPR_ABURRIDO) ? 1.6f : 1.0f;
    if (life->blink_scale > 0.5f) slow *= life->blink_scale;
    life->next_blink = t + (2.0f + face_life_rand(life) * 4.0f) * slow;
}

float face_life_blink(const face_life_t *life, float t)
{
    // ~0.2 s close-open, same shape as the original bell(…, 0.105)
    return fmaxf(bellf(t - life->blink_at, 0.11f, 0.06f),
                 bellf(t - life->blink2_at, 0.11f, 0.06f));
}

void face_life_idle_gaze(face_life_t *life, float t, float *x, float *y)
{
    if (t >= life->sacc_next) {
        bool big = face_life_rand(life) < 0.12f;
        float a = big ? 0.55f : 0.28f;
        life->sacc_x = (face_life_rand(life) * 2.0f - 1.0f) * a;
        life->sacc_y = (face_life_rand(life) * 2.0f - 1.0f) * a * 0.45f;
        if (face_life_rand(life) < 0.30f) {
            // Come back to look at the user
            life->sacc_x = 0.0f;
            life->sacc_y = -0.04f;
        }
        life->sacc_next = t + (big ? 1.6f : 0.7f + face_life_rand(life) * 2.6f);
    }
    *x = life->sacc_x;
    *y = life->sacc_y;
}

// ---------------------------------------------------------------------------
// Reactions
// ---------------------------------------------------------------------------

static const float s_react_dur[FACE_REACT_COUNT] = {
    [FACE_REACT_NONE] = 0.0f,
    [FACE_REACT_POP] = 0.8f,
    [FACE_REACT_HOLA] = 1.35f,
    [FACE_REACT_GUINO] = 0.75f,
    [FACE_REACT_BOSTEZO] = 2.4f,
    [FACE_REACT_RISA] = 1.4f,
    [FACE_REACT_SUSPIRO] = 1.9f,
    [FACE_REACT_DOBLE] = 0.6f,
    [FACE_REACT_CARICIA] = 2.1f,
    [FACE_REACT_AY] = 0.95f,
    [FACE_REACT_NO] = 1.2f,
    [FACE_REACT_MAREO] = 2.8f,
};

static const char *const s_react_txt[FACE_REACT_COUNT] = {
    [FACE_REACT_POP] = "oh!",
    [FACE_REACT_GUINO] = ";)",
    [FACE_REACT_BOSTEZO] = "aaahm",
    [FACE_REACT_RISA] = "jaja",
    [FACE_REACT_SUSPIRO] = "uff",
    [FACE_REACT_CARICIA] = ":)",
    [FACE_REACT_AY] = "ay!",
    [FACE_REACT_NO] = "no no",
    [FACE_REACT_MAREO] = "todo da vueltas",
};

float face_react_duration(face_react_t r)
{
    return ((unsigned)r < FACE_REACT_COUNT) ? s_react_dur[r] : 0.0f;
}

const char *face_react_text(face_react_t r)
{
    return ((unsigned)r < FACE_REACT_COUNT) ? s_react_txt[r] : NULL;
}

void face_react_cancel(face_life_t *life, face_react_t r)
{
    for (int i = 0; i < FACE_MAX_REACT; i++) {
        if (life->react[i].id == r) life->react[i].id = FACE_REACT_NONE;
    }
}

void face_react_start(face_life_t *life, face_react_t r, float t, int eye)
{
    if (r == FACE_REACT_NONE || (unsigned)r >= FACE_REACT_COUNT) return;
    face_react_cancel(life, r);

    // Free slot, or replace the oldest one
    int slot = 0;
    float oldest = 1e9f;
    for (int i = 0; i < FACE_MAX_REACT; i++) {
        if (life->react[i].id == FACE_REACT_NONE) {
            slot = i;
            break;
        }
        if (life->react[i].t0 < oldest) {
            oldest = life->react[i].t0;
            slot = i;
        }
    }
    life->react[slot].id = r;
    life->react[slot].t0 = t;
    life->react[slot].eye = (int8_t)((eye == 1) ? 1 : 0);
}

static bool react_live(const face_active_react_t *a, float t)
{
    return a->id != FACE_REACT_NONE && (t - a->t0) < s_react_dur[a->id];
}

bool face_react_active(const face_life_t *life, face_react_t r, float t)
{
    for (int i = 0; i < FACE_MAX_REACT; i++) {
        if (life->react[i].id == r && react_live(&life->react[i], t)) return true;
    }
    return false;
}

bool face_react_any(const face_life_t *life, float t)
{
    for (int i = 0; i < FACE_MAX_REACT; i++) {
        if (react_live(&life->react[i], t)) return true;
    }
    return false;
}

const char *face_react_whisper(const face_life_t *life, float t)
{
    const char *txt = NULL;
    float newest = -1e9f;
    for (int i = 0; i < FACE_MAX_REACT; i++) {
        const face_active_react_t *a = &life->react[i];
        if (!react_live(a, t) || !s_react_txt[a->id]) continue;
        if (a->t0 > newest) {
            newest = a->t0;
            txt = s_react_txt[a->id];
        }
    }
    return txt;
}

static void react_apply(const face_active_react_t *a, float u, float t, face_pose_t *p)
{
    switch (a->id) {
    case FACE_REACT_HOLA: {
        float k = smoothf(u / 0.12f) * smoothf((1.0f - u) / 0.3f);
        float b = sinf(clampf(u * 1.35f * 5.2f, 0.0f, FACE_PI)) * 10.0f * k;
        p->smile = fmaxf(p->smile, k);
        p->base_y -= b + 8.0f * k;
        for (int i = 0; i < 2; i++) p->sx[i] += 0.09f * k;
        break;
    }
    case FACE_REACT_POP: {
        float k = (u < 0.15f) ? smoothf(u / 0.15f) : 1.0f - smoothf((u - 0.15f) / 0.85f);
        for (int i = 0; i < 2; i++) {
            p->sx[i] *= 1.0f + 0.26f * k;
            p->sy[i] *= 1.0f + 0.34f * k;
            p->depth[i] *= 1.0f - k;
            p->lid[i] *= 1.0f - k;
        }
        p->base_y -= 10.0f * k;
        p->smile *= 1.0f - k;
        break;
    }
    case FACE_REACT_GUINO: {
        float w = bellf(u, 0.45f, 0.24f);
        p->open[0] *= 1.0f - 0.94f * w;
        p->dy[0] += 4.0f * w;
        p->sy[1] *= 1.0f + 0.06f * w;
        p->smile = fmaxf(p->smile, 0.25f * w);
        break;
    }
    case FACE_REACT_BOSTEZO: {
        float s = bellf(u, 0.16f, 0.1f);
        float q = smoothf((u - 0.28f) / 0.12f) * (1.0f - smoothf((u - 0.7f) / 0.14f));
        float sb = bellf(u, 0.88f, 0.05f);
        p->base_y += -8.0f * s + 6.0f * q;
        for (int i = 0; i < 2; i++) {
            p->sy[i] *= 1.0f + 0.12f * s;
            p->open[i] *= (1.0f - 0.8f * q) * (1.0f - 0.9f * sb);
            p->sx[i] *= 1.0f + 0.14f * q;
        }
        break;
    }
    case FACE_REACT_RISA: {
        float env = smoothf(u / 0.1f) * smoothf((1.0f - u) / 0.25f);
        p->smile = fmaxf(p->smile, 0.95f * env);
        p->base_y -= 6.0f * env;
        for (int i = 0; i < 2; i++) {
            p->dy[i] += sinf(t * 30.0f) * 6.0f * env;
            p->depth[i] *= 1.0f - env;
            p->lid[i] *= 1.0f - env;
        }
        break;
    }
    case FACE_REACT_SUSPIRO: {
        float k = bellf(u, 0.42f, 0.22f);
        p->base_y += 14.0f * k;
        for (int i = 0; i < 2; i++) {
            p->sy[i] *= 1.0f - 0.15f * k;
            p->sx[i] *= 1.0f + 0.05f * k;
            p->open[i] *= 1.0f - 0.3f * k;
        }
        break;
    }
    case FACE_REACT_DOBLE: {
        float b = fminf(1.0f, bellf(u, 0.2f, 0.07f) + bellf(u, 0.66f, 0.07f));
        for (int i = 0; i < 2; i++) p->open[i] *= 1.0f - 0.94f * b;
        break;
    }
    case FACE_REACT_CARICIA: {
        float env = smoothf(u / 0.15f) * smoothf((1.0f - u) / 0.25f);
        float k = bellf(u, 0.5f, 0.2f);
        p->smile = fmaxf(p->smile, 0.5f * env);
        for (int i = 0; i < 2; i++) {
            p->open[i] *= 1.0f - 0.88f * k;
            p->depth[i] *= 1.0f - env;
            p->lid[i] *= 1.0f - env;
        }
        break;
    }
    case FACE_REACT_AY: {
        int e = a->eye, o = 1 - a->eye;
        float env = smoothf(u / 0.08f) * smoothf((1.0f - u) / 0.35f);
        p->open[e] *= 1.0f - 0.94f * env;
        p->sx[o] *= 1.0f + 0.12f * env;
        p->sy[o] *= 1.0f + 0.14f * env;
        p->dy[o] -= 6.0f * env;
        break;
    }
    case FACE_REACT_NO: {
        float env = smoothf(u / 0.1f) * smoothf((1.0f - u) / 0.2f);
        float s = sinf(u * FACE_PI * 4.0f) * 16.0f * env;
        p->dx[0] += s;
        p->dx[1] += s;
        break;
    }
    case FACE_REACT_MAREO: {
        // Eyes orbit in opposite directions, slowing down as it recovers
        float env = smoothf(u / 0.08f) * smoothf((1.0f - u) / 0.3f);
        float a = u * 2.8f * (9.0f - 3.0f * u);
        p->dx[0] += cosf(a) * 16.0f * env;
        p->dy[0] += sinf(a) * 12.0f * env;
        p->dx[1] += cosf(-a + FACE_PI) * 16.0f * env;
        p->dy[1] += sinf(-a + FACE_PI) * 12.0f * env;
        p->smile *= 1.0f - env;
        for (int i = 0; i < 2; i++) {
            p->open[i] *= 1.0f - 0.22f * env;
            p->depth[i] *= 1.0f - env;
        }
        p->base_y += 4.0f * env;
        break;
    }
    default:
        break;
    }
}

void face_react_apply_all(face_life_t *life, float t, face_pose_t *p)
{
    for (int i = 0; i < FACE_MAX_REACT; i++) {
        face_active_react_t *a = &life->react[i];
        if (a->id == FACE_REACT_NONE) continue;
        if (!react_live(a, t)) {
            a->id = FACE_REACT_NONE;
            continue;
        }
        react_apply(a, (t - a->t0) / s_react_dur[a->id], t, p);
    }
}

// ---------------------------------------------------------------------------
// Geometry (same formulas as the original render_pebble())
// ---------------------------------------------------------------------------

void face_eye_geometry_styled(const face_pose_t *p, const face_frame_t *f, int i,
                              avatar_style_t style, face_eye_geom_t *g)
{
    const avatar_style_spec_t *sp = avatar_style_get_spec(style);
    float side = (i == 0) ? -1.0f : 1.0f;
    float sx = p->sx[i] * sp->w_scale * (1.0f + 0.022f * f->breath) + f->pop * 0.09f;
    float sy = p->sy[i] * sp->h_scale * (1.0f + 0.022f * f->breath) + f->pop * 0.11f;
    float open = fmaxf(0.06f, p->open[i] * (1.0f - f->blink));

    // Signature 3D parallax
    float depth_scale = 1.0f + side * f->gx * 0.16f;
    float shift_x = f->gx * 38.0f - side * fabsf(f->gx) * 9.0f;
    float shift_y = f->gy * 26.0f;

    float jx = 0.0f, jy = 0.0f;
    if (p->jitter > 0.05f) {
        jx = sinf(f->t * 43.0f) * 2.0f * p->jitter;
        jy = cosf(f->t * 37.0f) * 1.4f * p->jitter;
    }

    float w_f = FACE_BASE_W * sx * depth_scale * (1.0f + 0.10f * (1.0f - open));
    float h_f = FACE_BASE_H * sy * open * (0.94f + 0.06f * depth_scale);
    int32_t w = (int32_t)lroundf(clampf(w_f, 12.0f, 152.0f));
    int32_t h = (int32_t)lroundf(clampf(h_f, 6.0f, 156.0f));
    int32_t min_dim = (w < h) ? w : h;
    int32_t r = (sp->r_ratio <= 0.001f) ? 0 : (int32_t)lroundf((float)min_dim * sp->r_ratio);
    if (sp->r_ratio > 0.001f && h <= 16) r = h / 2;

    float cx = FACE_CENTER_X + side * (FACE_EYE_GAP + sp->gap_delta + p->gap) + shift_x + p->dx[i] + jx;
    float cy = FACE_CENTER_Y + p->base_y + shift_y + p->dy[i] + jy;
    int32_t x = (int32_t)lroundf(cx - (float)w * 0.5f);
    int32_t y = (int32_t)lroundf(cy - (float)h * 0.5f);

    memset(g, 0, sizeof(*g));
    g->x = x;
    g->y = y;
    g->w = w;
    g->h = h;
    g->r = r;

    // Black brow mask: slanted rect cutting the top of the eye (hidden while smiling)
    if (p->depth[i] > 0.02f && p->smile < 0.3f && h > 20) {
        int32_t bw = w + 26;
        int32_t bh = (int32_t)lroundf((float)h * p->depth[i]);
        if (bh < 8) bh = 8;
        g->brow = true;
        g->bw = bw;
        g->bh = bh;
        g->bx = (int32_t)lroundf(cx - (float)bw * 0.5f);
        g->by = y - 10;
        g->brot = (int32_t)lroundf(-side * p->ang[i] * 10.0f);
    }

    // Black lower lid: flat rect rising from below the eye
    if (p->lid[i] > 0.02f && h > 20) {
        int32_t lw = w + 26;
        int32_t lh = (int32_t)lroundf((float)h * p->lid[i]);
        if (lh >= 2) {
            g->lid = true;
            g->lw = lw;
            g->lh = lh + 16;
            g->lx = (int32_t)lroundf(cx - (float)lw * 0.5f);
            g->ly = y + h - lh;
        }
    }

    // Black cheek ellipse carving the smile arch
    if (p->smile > 0.05f && !f->sleeping) {
        float s_amt = p->smile * 0.92f;
        int32_t mw = (int32_t)lroundf((float)w * 1.18f);
        int32_t mh = (int32_t)lroundf((float)h * 1.16f);
        float mcy = cy + (float)h * (1.10f - 0.68f * s_amt);
        g->mask = true;
        g->mw = mw;
        g->mh = mh;
        g->mx = (int32_t)lroundf(cx - (float)mw * 0.5f);
        g->my = (int32_t)lroundf(mcy - (float)mh * 0.5f);
    }
}

void face_eye_geometry(const face_pose_t *p, const face_frame_t *f, int i, face_eye_geom_t *g)
{
    face_eye_geometry_styled(p, f, i, AVATAR_CLASSIC, g);
}
