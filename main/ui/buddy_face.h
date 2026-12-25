#pragma once

// Pure-C face model for the Pebble companion (no LVGL / ESP-IDF dependencies so it
// can be compiled and tested on the host, see tools/face_sim/).
//
// Three layers feed one face_pose_t that the renderer turns into LVGL objects:
//   1. Expression (face_expr_t): a target pose, blended smoothly over time.
//   2. Reactions (face_react_t): short clips (< 2.5 s) layered on top of the pose.
//   3. Life (face_life_t): random blinks and idle saccades so the face never loops.

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACE_CENTER_X   240.0f
#define FACE_CENTER_Y   232.0f
#define FACE_EYE_GAP    82.0f
#define FACE_BASE_W     92.0f
#define FACE_BASE_H     100.0f
#define FACE_MAX_REACT  3

typedef enum {
    FACE_EXPR_IDLE = 0,
    FACE_EXPR_LISTEN,      // connecting to Wi-Fi
    FACE_EXPR_OFFLINE,     // no Wi-Fi / Tailscale login needed
    FACE_EXPR_WORKING,
    FACE_EXPR_QUESTION,
    FACE_EXPR_DONE,
    FACE_EXPR_SLEEP,
    FACE_EXPR_SORPRESA,
    FACE_EXPR_MOLESTO,
    FACE_EXPR_TRISTE,
    FACE_EXPR_SOSPECHA,
    FACE_EXPR_PENSANDO,
    FACE_EXPR_CONTENTO,
    FACE_EXPR_ORGULLOSO,
    FACE_EXPR_CANSADO,
    FACE_EXPR_ASUSTADO,
    FACE_EXPR_ABURRIDO,
    FACE_EXPR_IMPACIENTE,
    FACE_EXPR_CARGANDO,
    FACE_EXPR_COUNT,
} face_expr_t;

typedef enum {
    FACE_PAL_NORMAL = 0,
    FACE_PAL_WARM_WORK,
    FACE_PAL_ALERT,
    FACE_PAL_SLEEP,
    FACE_PAL_TIRED,
    FACE_PAL_CHARGE,
    FACE_PAL_COUNT,
} face_palette_t;

typedef enum {
    FACE_REACT_NONE = 0,
    FACE_REACT_POP,       // surprised "oh!" before an event
    FACE_REACT_HOLA,      // happy bounce (tap, thread done)
    FACE_REACT_GUINO,     // wink (double tap)
    FACE_REACT_BOSTEZO,   // yawn before sleeping
    FACE_REACT_RISA,      // giggle (rubbing the screen)
    FACE_REACT_SUSPIRO,   // sigh (idle micro-behaviour)
    FACE_REACT_DOBLE,     // double blink
    FACE_REACT_CARICIA,   // eyes close happily (long press)
    FACE_REACT_AY,        // poked eye closes (tap on an eye)
    FACE_REACT_NO,        // head shake (too many taps)
    FACE_REACT_MAREO,     // dizzy: eyes orbit in opposite ways (device shaken)
    FACE_REACT_COUNT,
} face_react_t;

typedef struct {
    float sx[2], sy[2];   // eye scale
    float dx[2], dy[2];   // per-eye offset (px)
    float open[2];        // eyelid openness 0..1
    float ang[2];         // brow slant (degrees, + = angry / inward)
    float depth[2];       // brow mask height as a fraction of the eye height
    float lid[2];         // lower-lid mask height as a fraction of the eye height
    float smile;          // cheek mask amount 0..1
    float base_y;         // whole-face vertical offset (px)
    float gap;            // extra half-distance between eyes (px)
    float jitter;         // high-frequency tremble 0..1
} face_pose_t;

typedef struct {
    face_react_t id;
    float t0;
    int8_t eye;
} face_active_react_t;

typedef struct {
    uint32_t rng;
    float blink_scale;    // >1 = slower blinks (tired); set by the caller from mood energy
    float next_blink;
    float blink_at;
    float blink2_at;
    float sacc_x, sacc_y;
    float sacc_next;
    face_active_react_t react[FACE_MAX_REACT];
} face_life_t;

// Integer geometry for one eye and its black masks, in screen pixels.
typedef struct {
    int32_t x, y, w, h, r;             // eye rounded rect
    bool brow;                         // brow mask visible
    int32_t bx, by, bw, bh, brot;      // brot in LVGL tenths of a degree
    bool lid;                          // lower-lid mask visible
    int32_t lx, ly, lw, lh;
    bool mask;                         // smile cheek mask visible
    int32_t mx, my, mw, mh;
} face_eye_geom_t;

// Frame-wide inputs for geometry that are not part of the pose.
typedef struct {
    float t;
    float gx, gy;    // gaze (-1..1), drives the parallax
    float breath;    // -1..1
    float pop;       // 0..1 tap squash
    float blink;     // 0..1
    bool sleeping;   // hide the smile mask while asleep
} face_frame_t;

typedef enum {
    AVATAR_CLASSIC = 0,  // Porcelana cálida original
    AVATAR_CAT,          // Gatito: orejitas, destellos, naricita :3 y mejillas
    AVATAR_MOCHI,        // Mochi kawaii: ojos circulares, doble brillo y rubor
    AVATAR_CYBER,        // Ciber neón: visor cian geométrico con scanlines
    AVATAR_PIXEL,        // Pixel 8-bit: cuadrados r=0 verde fósforo
    AVATAR_BUNNY,        // Conejito: orejas largas verticales + ojos altos
    AVATAR_OWL,          // Búho: ojos ámbar redondos con pupila móvil y pico
    AVATAR_ALIEN,        // Alien: antena luminosa + ojos lima inclinados
    AVATAR_BEAR,         // Osito: orejitas redondas + hocico miel y naricita
    AVATAR_GHOST,        // Fantasmita: violeta etéreo con chispitas flotantes
    AVATAR_STYLE_COUNT,
} avatar_style_t;

typedef enum {
    AVATAR_EAR_NONE = 0,
    AVATAR_EAR_CAT,
    AVATAR_EAR_BUNNY,
    AVATAR_EAR_BEAR,
    AVATAR_EAR_OWL_TUFTS,
} avatar_ear_kind_t;

typedef enum {
    AVATAR_EYE_DETAIL_NONE = 0,
    AVATAR_EYE_DETAIL_SPARKLE,   // Double white catchlights
    AVATAR_EYE_DETAIL_PIXEL,     // Square 8-bit catchlights
    AVATAR_EYE_DETAIL_SCANLINES, // Subtle dark visor scanlines
    AVATAR_EYE_DETAIL_PUPIL,     // Dark moving pupil + tiny catchlight (Owl)
} avatar_eye_detail_t;

typedef enum {
    AVATAR_MOUTH_NONE = 0,
    AVATAR_MOUTH_CAT,            // Pink oval nose + :3 smile
    AVATAR_MOUTH_BUNNY,          // Tiny pink triangle/oval nose
    AVATAR_MOUTH_BEAK,           // Golden diamond beak (Owl)
    AVATAR_MOUTH_BEAR,           // Cream snout oval + dark brown nose
} avatar_mouth_kind_t;

typedef struct {
    const char *name;            // Spanish display name (Latin-1 safe)
    const char *tagline;         // Short subtitle for picker UI
    float w_scale;               // Base eye width multiplier
    float h_scale;               // Base eye height multiplier
    float r_ratio;               // Corner radius fraction of min(w,h) (0 = square)
    float gap_delta;             // Extra half-gap between eyes (px)
    int16_t eye_tilt_deg;        // Inward eye tilt in degrees (e.g., Alien = 14)
    uint32_t eye_top[FACE_PAL_COUNT];
    uint32_t eye_bot[FACE_PAL_COUNT];
    uint32_t dot_hex;            // Accent/idle status dot color
    uint32_t ear_outer_hex;
    uint32_t ear_inner_hex;
    uint32_t blush_hex;          // 0 = no blush
    uint32_t nose_hex;
    uint32_t snout_hex;
    uint32_t accent_hex;         // Antenna bulb / ghost sparks / visor border glow
    avatar_ear_kind_t ear_kind;
    avatar_eye_detail_t eye_detail;
    avatar_mouth_kind_t mouth_kind;
    bool has_antenna;
    bool has_ghost_sparks;
    bool has_visor_glow;
} avatar_style_spec_t;

const avatar_style_spec_t *avatar_style_get_spec(avatar_style_t style);
const char *avatar_style_name(avatar_style_t style);

const char *face_expr_name(face_expr_t e);
const char *face_react_name(face_react_t r);

// Target pose & palette for an expression at time t (effort 0..1 for WORKING).
void face_target(face_expr_t e, float t, float effort, face_pose_t *out, face_palette_t *pal);

// Tints the calm faces (idle / bored) with the slow mood: humor 0..1 (0.55 neutral)
// lifts or droops the eyes, low energy makes the lids heavy. Other expressions untouched.
void face_apply_mood(face_expr_t e, float humor, float energy, face_pose_t *p);

// Moves cur towards tgt by k (0..1). Returns the largest absolute delta left.
float face_blend(face_pose_t *cur, const face_pose_t *tgt, float k);

// Gaze target for an expression. Returns false when the expression has no gaze of its
// own (idle): the caller should use face_life_idle_gaze().
bool face_gaze_target(face_expr_t e, float t, float effort, float *x, float *y);

void face_life_init(face_life_t *life, uint32_t seed, float t);
float face_life_rand(face_life_t *life);  // 0..1
// Schedules random blinks (2-6 s apart, 18% double). Slower when tired/bored.
void face_life_tick(face_life_t *life, float t, face_expr_t e);
float face_life_blink(const face_life_t *life, float t);
void face_life_idle_gaze(face_life_t *life, float t, float *x, float *y);

float face_react_duration(face_react_t r);
const char *face_react_text(face_react_t r);  // ASCII whisper text, or NULL
void face_react_start(face_life_t *life, face_react_t r, float t, int eye);
void face_react_cancel(face_life_t *life, face_react_t r);
bool face_react_active(const face_life_t *life, face_react_t r, float t);
bool face_react_any(const face_life_t *life, float t);
// Drops expired reactions and layers the active ones on top of p.
void face_react_apply_all(face_life_t *life, float t, face_pose_t *p);
// Text of the newest active reaction that has one, or NULL.
const char *face_react_whisper(const face_life_t *life, float t);

void face_eye_geometry(const face_pose_t *p, const face_frame_t *f, int i, face_eye_geom_t *g);
void face_eye_geometry_styled(const face_pose_t *p, const face_frame_t *f, int i,
                              avatar_style_t style, face_eye_geom_t *g);

#ifdef __cplusplus
}
#endif
