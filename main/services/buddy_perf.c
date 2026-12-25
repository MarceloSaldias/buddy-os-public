#include "buddy_perf.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

typedef enum { NORMAL, BOOST, CONFETTI, BENCHMARK, GROUPS } frame_group_t;
typedef struct {
    uint32_t count, over_budget;
    int64_t total_us, max_us;
    int64_t window_end_us, window_us;
    uint32_t intervals;
} frame_stats_t;

static frame_stats_t s_stats[GROUPS];
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

void buddy_perf_frame(int64_t now_us, int64_t elapsed_us, uint32_t period_ms,
                      bool confetti, bool benchmark)
{
    // Only the display task (or a synchronous refresh under the same lock) writes.
    static frame_group_t last_group;
    static int64_t last_us, start_us;
    static uint32_t intervals, last_period;
    frame_group_t group = benchmark ? BENCHMARK : confetti ? CONFETTI : period_ms == 16 ? BOOST : NORMAL;
    if (group != last_group || period_ms != last_period || now_us - last_us > 500000) {
        start_us = now_us;
        intervals = 0;
    } else {
        intervals++;
    }
    last_group = group;
    last_period = period_ms;
    last_us = now_us;

    frame_stats_t *s = &s_stats[group];
    portENTER_CRITICAL(&s_lock);
    s->count++;
    s->total_us += elapsed_us;
    if (elapsed_us > s->max_us) s->max_us = elapsed_us;
    if (elapsed_us > period_ms * 1000LL) s->over_budget++;
    if (now_us - start_us >= 500000) {
        s->intervals = intervals;
        s->window_us = now_us - start_us;
        s->window_end_us = now_us;
        start_us = now_us;
        intervals = 0;
    }
    portEXIT_CRITICAL(&s_lock);
}

void buddy_perf_dump(FILE *out)
{
    static const char *names[GROUPS] = {"normal", "boost", "confetti", "benchmark"};
    for (int i = 0; i < GROUPS; i++) {
        portENTER_CRITICAL(&s_lock);
        frame_stats_t s = s_stats[i];
        portEXIT_CRITICAL(&s_lock);
        fprintf(out, "frames_%s: count=%lu total_us=%lld max_us=%lld over_budget=%lu",
                names[i], (unsigned long)s.count, (long long)s.total_us, (long long)s.max_us,
                (unsigned long)s.over_budget);
        if (s.window_us) {
            fprintf(out, " fps_x10=%lld age_ms=%lld",
                    (long long)(s.intervals * 10000000LL / s.window_us),
                    (long long)((esp_timer_get_time() - s.window_end_us) / 1000));
        }
        fputc('\n', out);
    }
}
