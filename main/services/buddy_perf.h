#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

// Only completed LVGL refreshes which submitted pixels. No polling timer.
void buddy_perf_frame(int64_t now_us, int64_t elapsed_us, uint32_t period_ms,
                      bool confetti, bool benchmark);
void buddy_perf_dump(FILE *out);
