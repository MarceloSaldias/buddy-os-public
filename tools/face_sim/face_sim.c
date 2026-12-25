// Host harness for main/ui/buddy_face.c: runs the face model without LVGL so poses,
// reactions and the per-frame redraw area can be checked on a PC.
//
//   ./tools/face_sim/run.sh            build + print checks + write face_sheet.html
//
// Commands (face_sim <cmd>):
//   check   dirty-area / motion / blink report for every expression and reaction
//   sheet   JSON geometry of every expression and reaction key frames (for the sheet)
//   (check also prints a simulated day of the slow mood: energy / humor / affection)
#include "buddy_confetti.h"
#include "buddy_face.h"
#include "buddy_mood.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FPS 30.0f
#define DT (1.0f / FPS)
#define GRID 8
#define CELLS (480 / GRID)

typedef struct {
    face_life_t life;
    face_pose_t pose, draw;
    face_palette_t pal;
    face_expr_t expr;
    float t, gx, gy, vx, vy, effort, blink;
    bool life_on;  // random blinks + idle saccades
    float humor, energy;  // slow mood tint (face_apply_mood)
} sim_t;

typedef struct { int x, y, w, h; bool on; } box_t;
typedef struct { box_t b[8]; } frame_boxes_t;

static void sim_init(sim_t *s, face_expr_t e, float effort)
{
    memset(s, 0, sizeof(*s));
    face_life_init(&s->life, 12345u, 0.0f);
    s->expr = e;
    s->effort = effort;
    s->life_on = true;
    s->humor = 0.55f;
    s->energy = 0.8f;
    face_target(e, 0.0f, effort, &s->pose, &s->pal);
    s->draw = s->pose;
}

static void sim_step(sim_t *s)
{
    s->t += DT;
    face_pose_t tgt;
    face_target(s->expr, s->t, s->effort, &tgt, &s->pal);
    face_apply_mood(s->expr, s->humor, s->energy, &tgt);
    face_blend(&s->pose, &tgt, DT * 7.5f);
    s->draw = s->pose;
    face_react_apply_all(&s->life, s->t, &s->draw);
    if (s->life_on) {
        face_life_tick(&s->life, s->t, s->expr);
        s->blink = face_life_blink(&s->life, s->t);
    } else {
        s->blink = 0.0f;
    }
    float tx = 0, ty = 0;
    if (!face_gaze_target(s->expr, s->t, s->effort, &tx, &ty) && s->life_on) {
        face_life_idle_gaze(&s->life, s->t, &tx, &ty);
    }
    float ax = (tx - s->gx) * 115.0f - s->vx * 16.0f;
    float ay = (ty - s->gy) * 115.0f - s->vy * 16.0f;
    s->vx += ax * DT; s->vy += ay * DT;
    s->gx += s->vx * DT; s->gy += s->vy * DT;
}

static void sim_geom(const sim_t *s, face_eye_geom_t g[2], float breath)
{
    face_frame_t f = { .t = s->t, .gx = s->gx, .gy = s->gy, .breath = breath, .pop = 0.0f,
                       .blink = s->blink, .sleeping = (s->expr == FACE_EXPR_SLEEP) };
    face_eye_geometry(&s->draw, &f, 0, &g[0]);
    face_eye_geometry(&s->draw, &f, 1, &g[1]);
}

static box_t rot_box(int x, int y, int w, int h, int rot_tenths)
{
    float a = (float)rot_tenths * 0.1f * 3.14159265f / 180.0f;
    float rw = fabsf((float)w * cosf(a)) + fabsf((float)h * sinf(a));
    float rh = fabsf((float)w * sinf(a)) + fabsf((float)h * cosf(a));
    float cx = x + w * 0.5f, cy = y + h * 0.5f;
    box_t b = { (int)floorf(cx - rw * 0.5f) - 1, (int)floorf(cy - rh * 0.5f) - 1, (int)ceilf(rw) + 2, (int)ceilf(rh) + 2, true };
    return b;
}

static void boxes_of(const face_eye_geom_t g[2], frame_boxes_t *fb)
{
    memset(fb, 0, sizeof(*fb));
    for (int i = 0; i < 2; i++) {
        fb->b[i * 4 + 0] = (box_t){ g[i].x, g[i].y, g[i].w, g[i].h, true };
        if (g[i].brow) fb->b[i * 4 + 1] = rot_box(g[i].bx, g[i].by, g[i].bw, g[i].bh, g[i].brot);
        if (g[i].lid) fb->b[i * 4 + 2] = (box_t){ g[i].lx, g[i].ly, g[i].lw, g[i].lh, true };
        if (g[i].mask) fb->b[i * 4 + 3] = (box_t){ g[i].mx, g[i].my, g[i].mw, g[i].mh, true };
    }
}

static void mark(unsigned char *grid, box_t b)
{
    if (!b.on) return;
    int x0 = b.x / GRID, y0 = b.y / GRID, x1 = (b.x + b.w + GRID - 1) / GRID, y1 = (b.y + b.h + GRID - 1) / GRID;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > CELLS) x1 = CELLS;
    if (y1 > CELLS) y1 = CELLS;
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++) grid[y * CELLS + x] = 1;
}

// Fraction of the screen LVGL would redraw: old + new box of every object that changed.
static float dirty_frac(const frame_boxes_t *a, const frame_boxes_t *b)
{
    unsigned char grid[CELLS * CELLS];
    memset(grid, 0, sizeof(grid));
    for (int k = 0; k < 8; k++) {
        if (memcmp(&a->b[k], &b->b[k], sizeof(box_t)) != 0) {
            mark(grid, a->b[k]);
            mark(grid, b->b[k]);
        }
    }
    int n = 0;
    for (int i = 0; i < CELLS * CELLS; i++) n += grid[i];
    return (float)n / (float)(CELLS * CELLS);
}

typedef struct { float dirty_max, dirty_p95, move_max; } run_stats_t;

static int cmpf(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return (x > y) - (x < y);
}

// Runs n frames; tracks redraw area and largest per-frame eye-centre jump.
static run_stats_t run(sim_t *s, int n)
{
    static float hist[4096];
    run_stats_t st = {0};
    face_eye_geom_t g[2], pg[2];
    frame_boxes_t fb, pfb;
    sim_geom(s, pg, 0.0f);
    boxes_of(pg, &pfb);
    for (int f = 0; f < n && f < 4096; f++) {
        sim_step(s);
        float breath = (s->expr == FACE_EXPR_SLEEP) ? 0.0f : sinf(s->t * 1.65f);
        sim_geom(s, g, breath);
        boxes_of(g, &fb);
        float d = dirty_frac(&pfb, &fb);
        hist[f] = d;
        if (d > st.dirty_max) st.dirty_max = d;
        for (int i = 0; i < 2; i++) {
            float mx = fabsf((g[i].x + g[i].w * 0.5f) - (pg[i].x + pg[i].w * 0.5f));
            float my = fabsf((g[i].y + g[i].h * 0.5f) - (pg[i].y + pg[i].h * 0.5f));
            float m = fmaxf(mx, my);
            if (m > st.move_max) st.move_max = m;
        }
        memcpy(pg, g, sizeof(g));
        pfb = fb;
    }
    qsort(hist, (size_t)(n < 4096 ? n : 4096), sizeof(float), cmpf);
    st.dirty_p95 = hist[(int)((n < 4096 ? n : 4096) * 0.95f)];
    return st;
}

// Thread finished: working -> done face plus the confetti burst (buddy_confetti.c).
// Same 8 px grid as dirty_frac, with the old + new box of every eye part and piece that changed.
static void confetti_check(const char *label, face_expr_t e, int n, int n2)
{
    static float hist[512];
    sim_t s;
    sim_init(&s, FACE_EXPR_WORKING, 0.5f);
    for (int i = 0; i < 60; i++) sim_step(&s);
    s.expr = e;
    face_react_start(&s.life, FACE_REACT_HOLA, s.t, 0);
    confetti_t c;
    confetti_init(&c, 12345u);
    confetti_start(&c, 240.0f, 118.0f, n, n2);

    face_eye_geom_t g[2];
    frame_boxes_t fb, pfb;
    box_t cb[CONFETTI_MAX], pcb[CONFETTI_MAX];
    sim_geom(&s, g, 0.0f);
    boxes_of(g, &pfb);
    memset(pcb, 0, sizeof(pcb));
    float max = 0.0f, active_s = 0.0f;
    int frames = 0, peak_n = 0;
    for (int f = 0; f < 512; f++) {
        sim_step(&s);
        confetti_step(&c, DT);
        sim_geom(&s, g, sinf(s.t * 1.65f));
        boxes_of(g, &fb);
        unsigned char grid[CELLS * CELLS];
        memset(grid, 0, sizeof(grid));
        for (int k = 0; k < 8; k++) {
            if (memcmp(&pfb.b[k], &fb.b[k], sizeof(box_t)) != 0) { mark(grid, pfb.b[k]); mark(grid, fb.b[k]); }
        }
        int vis_n = 0;
        for (int i = 0; i < CONFETTI_MAX; i++) {
            confetti_geom_t cg;
            confetti_geom(&c, i, &cg);
            cb[i] = (box_t){ cg.x, cg.y, cg.w, cg.h, cg.vis };
            vis_n += cg.vis;
            bool same = (cb[i].on == pcb[i].on) && (!cb[i].on || memcmp(&cb[i], &pcb[i], sizeof(box_t)) == 0);
            if (!same) { mark(grid, pcb[i]); mark(grid, cb[i]); }
        }
        int cells = 0;
        for (int i = 0; i < CELLS * CELLS; i++) cells += grid[i];
        float d = (float)cells / (float)(CELLS * CELLS);
        hist[frames++] = d;
        if (d > max) max = d;
        if (vis_n > peak_n) peak_n = vis_n;
        pfb = fb;
        memcpy(pcb, cb, sizeof(cb));
        if (!confetti_active(&c)) { active_s = s.t - 2.0f; break; }
    }
    qsort(hist, (size_t)frames, sizeof(float), cmpf);
    printf("%-22s %8.1f %8.1f %9s   %d piezas, %.1f s\n", label, max * 100, hist[(int)(frames * 0.95f)] * 100, "-",
           peak_n, active_s);
}

static void cmd_check(void)
{
    printf("%-22s %8s %8s %9s\n", "escena", "max %", "p95 %", "salto px");
    for (int e = 0; e < FACE_EXPR_COUNT; e++) {
        sim_t s;
        sim_init(&s, FACE_EXPR_IDLE, 0.45f);
        for (int i = 0; i < 60; i++) sim_step(&s);
        s.expr = (face_expr_t)e;
        run_stats_t st = run(&s, 180);
        printf("idle -> %-14s %8.1f %8.1f %9.1f\n", face_expr_name((face_expr_t)e),
               st.dirty_max * 100, st.dirty_p95 * 100, st.move_max);
    }
    for (int r = 1; r < FACE_REACT_COUNT; r++) {
        sim_t s;
        sim_init(&s, FACE_EXPR_IDLE, 0.45f);
        for (int i = 0; i < 60; i++) sim_step(&s);
        face_react_start(&s.life, (face_react_t)r, s.t, 0);
        run_stats_t st = run(&s, (int)(face_react_duration((face_react_t)r) * FPS) + 10);
        printf("react %-16s %8.1f %8.1f %9.1f\n", face_react_name((face_react_t)r),
               st.dirty_max * 100, st.dirty_p95 * 100, st.move_max);
    }
    {
        sim_t s;
        sim_init(&s, FACE_EXPR_WORKING, 1.0f);
        run_stats_t st = run(&s, 300);
        printf("%-22s %8.1f %8.1f %9.1f\n", "working effort=1", st.dirty_max * 100, st.dirty_p95 * 100, st.move_max);
    }
    confetti_check("done + confetti", FACE_EXPR_DONE, 32, 0);
    confetti_check("orgulloso + confetti x2", FACE_EXPR_ORGULLOSO, 24, 24);
    confetti_check("confetti bateria baja", FACE_EXPR_DONE, 16, 0);

    // Blink rhythm over 10 simulated minutes of idle
    sim_t s;
    sim_init(&s, FACE_EXPR_IDLE, 0.3f);
    float last = -1, sum = 0, mn = 1e9, mx = 0;
    int n = 0, doubles = 0;
    for (int f = 0; f < (int)(600 * FPS); f++) {
        sim_step(&s);
        if (fabsf(s.life.blink_at - s.t) < DT * 0.5f) {
            if (last >= 0) {
                float d = s.t - last;
                sum += d; n++;
                if (d < mn) mn = d;
                if (d > mx) mx = d;
            }
            if (s.life.blink2_at > 0) doubles++;
            last = s.t;
        }
    }
    printf("\nparpadeo idle 10 min: %d parpadeos, intervalo %.1f-%.1f s (media %.1f), dobles %.0f%%\n",
           n + 1, mn, mx, sum / n, 100.0f * doubles / (n + 1));

    // Redraw cost of the mood tint on the idle face
    float tints[3][2] = { { 0.95f, 0.9f }, { 0.15f, 0.8f }, { 0.55f, 0.1f } };
    const char *tint_names[3] = { "idle animo alto", "idle animo bajo", "idle sin energia" };
    for (int k = 0; k < 3; k++) {
        sim_t ts;
        sim_init(&ts, FACE_EXPR_IDLE, 0.3f);
        ts.humor = tints[k][0];
        ts.energy = tints[k][1];
        run_stats_t st = run(&ts, 300);
        printf("%-22s %8.1f %8.1f %9.1f\n", tint_names[k], st.dirty_max * 100, st.dirty_p95 * 100, st.move_max);
    }

    // A simulated day of the slow mood: awake 08-23 (with a few events), asleep the rest
    buddy_mood_t m;
    buddy_mood_default(&m);
    printf("\nanimo, un dia: hora energia humor afecto\n");
    for (int h = 8; h < 8 + 24; h++) {
        int hh = h % 24;
        bool awake = (hh >= 8 && hh < 23) || hh == 23;  // stays up until midnight
        buddy_mood_ctx_t ctx = { .sleeping = !awake, .charging = false, .night = (hh >= 23 || hh < 7) };
        if (hh == 10) buddy_mood_event(&m, MOOD_EVT_PROUD);
        if (hh == 13) { buddy_mood_event(&m, MOOD_EVT_ERROR); buddy_mood_event(&m, MOOD_EVT_ERROR); }
        if (hh == 18) { buddy_mood_event(&m, MOOD_EVT_PAT); buddy_mood_event(&m, MOOD_EVT_GIGGLE); }
        if (hh == 20) buddy_mood_event(&m, MOOD_EVT_ANNOYED);
        if (hh % 3 == 2 || hh == 13 || hh == 18 || hh == 20)
            printf("  %02d:00   %.2f   %.2f   %.2f\n", hh, m.energy, m.humor, m.affection);
        buddy_mood_tick(&m, 3600.0f, &ctx);
    }
    buddy_mood_t off = m;
    buddy_mood_elapsed_off(&off, 3 * 86400.0f);
    printf("  apagado 3 dias -> %.2f   %.2f   %.2f\n", off.energy, off.humor, off.affection);

    // Verify all 10 avatar styles produce valid, bounded eye geometry
    printf("\nestilos de avatar (%d): ", (int)AVATAR_STYLE_COUNT);
    face_pose_t neutral;
    face_palette_t pal;
    face_target(FACE_EXPR_IDLE, 0.0f, 0.0f, &neutral, &pal);
    face_frame_t fr = { .t = 0.0f, .gx = 0.0f, .gy = 0.0f, .breath = 0.0f, .pop = 0.0f, .blink = 0.0f, .sleeping = false };
    for (int st = 0; st < AVATAR_STYLE_COUNT; st++) {
        const avatar_style_spec_t *sp = avatar_style_get_spec((avatar_style_t)st);
        face_eye_geom_t g0, g1;
        face_eye_geometry_styled(&neutral, &fr, 0, (avatar_style_t)st, &g0);
        face_eye_geometry_styled(&neutral, &fr, 1, (avatar_style_t)st, &g1);
        if (g0.w < 12 || g0.h < 12 || g0.x < 0 || g1.x + g1.w > 480) {
            fprintf(stderr, "FAIL: avatar style %d (%s) out of bounds\n", st, sp->name);
            exit(1);
        }
        printf("%s%s(%dx%d)", st ? ", " : "", sp->name, (int)g0.w, (int)g0.h);
    }
    printf("\n");
}

static void print_geom(const sim_t *s, const char *label);

static void sheet_mood(void)
{
    struct { const char *label; float humor, energy; } tints[] = {
        { "idle animo alto", 0.95f, 0.9f }, { "idle neutro", 0.55f, 0.8f },
        { "idle animo bajo", 0.15f, 0.8f }, { "idle sin energia", 0.55f, 0.1f },
    };
    printf(",\"mood\":[");
    for (int k = 0; k < 4; k++) {
        sim_t s;
        sim_init(&s, FACE_EXPR_IDLE, 0.3f);
        s.life_on = false;
        s.humor = tints[k].humor;
        s.energy = tints[k].energy;
        for (int i = 0; i < 90; i++) sim_step(&s);
        if (k) printf(",");
        print_geom(&s, tints[k].label);
    }
    printf("]");
}

static void print_geom(const sim_t *s, const char *label)
{
    face_eye_geom_t g[2];
    sim_geom(s, g, 0.0f);
    printf("{\"label\":\"%s\",\"pal\":%d,\"sleep\":%s,\"eyes\":[", label, (int)s->pal,
           s->expr == FACE_EXPR_SLEEP ? "true" : "false");
    for (int i = 0; i < 2; i++) {
        const face_eye_geom_t *e = &g[i];
        printf("%s{\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"r\":%d,"
               "\"brow\":%s,\"bx\":%d,\"by\":%d,\"bw\":%d,\"bh\":%d,\"brot\":%d,"
               "\"lid\":%s,\"lx\":%d,\"ly\":%d,\"lw\":%d,\"lh\":%d,"
               "\"mask\":%s,\"mx\":%d,\"my\":%d,\"mw\":%d,\"mh\":%d}",
               i ? "," : "", e->x, e->y, e->w, e->h, e->r,
               e->brow ? "true" : "false", e->bx, e->by, e->bw, e->bh, e->brot,
               e->lid ? "true" : "false", e->lx, e->ly, e->lw, e->lh,
               e->mask ? "true" : "false", e->mx, e->my, e->mw, e->mh);
    }
    printf("]}");
}

static void cmd_sheet(void)
{
    printf("{\"expr\":[");
    for (int e = 0; e < FACE_EXPR_COUNT; e++) {
        sim_t s;
        sim_init(&s, (face_expr_t)e, 0.85f);
        s.life_on = false;  // no blink / saccade: a clean still of the expression
        for (int i = 0; i < 90; i++) sim_step(&s);
        if (e) printf(",");
        print_geom(&s, face_expr_name((face_expr_t)e));
    }
    printf("],\"react\":[");
    bool first = true;
    for (int r = 1; r < FACE_REACT_COUNT; r++) {
        // Three key frames of every reaction, over the idle face
        for (int k = 1; k <= 3; k++) {
            sim_t s;
            sim_init(&s, FACE_EXPR_IDLE, 0.3f);
            s.life_on = false;
            for (int i = 0; i < 30; i++) sim_step(&s);
            face_react_start(&s.life, (face_react_t)r, s.t, 0);
            int frames = (int)(face_react_duration((face_react_t)r) * FPS * k / 4.0f);
            for (int i = 0; i < frames; i++) sim_step(&s);
            char lbl[32];
            snprintf(lbl, sizeof(lbl), "%s %d/4", face_react_name((face_react_t)r), k);
            if (!first) printf(",");
            first = false;
            print_geom(&s, lbl);
        }
    }
    printf("]");
    sheet_mood();
    printf("}\n");
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "sheet") == 0) {
        cmd_sheet();
    } else {
        cmd_check();
    }
    return 0;
}
