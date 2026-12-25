#pragma once
#include <stddef.h>
#include <stdint.h>
#include "buddy_batlog.h"

void buddy_crash_init(uint32_t boot);
size_t buddy_crash_json(char *buf, size_t size);
void buddy_crash_remember(const buddy_batlog_sample_t *s);
