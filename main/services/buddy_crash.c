#include "buddy_crash.h"

#include <stdio.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include "xtensa_context.h"

// ESP-IDF 5.5.5 Xtensa prints the faulting core first, alternating PC and SP.
// Mirror only PCs from the existing unwind. Never walk the stack again, allocate,
// lock, log or access flash here. RTC_NOINIT survives the panic software reset.
#define CRASH_MAGIC 0x42554331U
#define CRASH_DEPTH 16
#define HISTORY 24
typedef struct {
    uint32_t up;
    uint16_t obs, free_kb;
    uint8_t mode, mood, wake, flags;
} context_t;
typedef struct {
    uint32_t magic, boot, core, cause, pc, count;
    uint32_t elf[4];
    uint32_t trace[CRASH_DEPTH];
    uint32_t samples;
    context_t context[HISTORY];
} crash_t;

static RTC_NOINIT_ATTR volatile crash_t rtc;
static DRAM_ATTR uint32_t elf_id[4], boot_id;
static DRAM_ATTR volatile bool captured, printing;
static DRAM_ATTR volatile unsigned word;
static crash_t latest;

// The regular PSRAM upload can lag by ten minutes. Keep a shadow of the
// latest 24 samples in RTC, committed by incrementing samples last.
void buddy_crash_remember(const buddy_batlog_sample_t *s)
{
    volatile context_t *c = &rtc.context[rtc.samples % HISTORY];
    c->up = s->uptime_s;
    c->obs = s->obs.flags;
    c->free_kb = s->obs.free_kb;
    c->mode = s->obs.mode;
    c->mood = s->obs.mood;
    c->wake = s->obs.wake;
    c->flags = s->flags;
    rtc.samples++;
}

void __real_panic_print_hex(unsigned value);
void __real_panic_print_backtrace(const void *frame, int core);

void IRAM_ATTR __wrap_panic_print_hex(unsigned value)
{
    if (printing && (word++ & 1U) == 0 && rtc.count < CRASH_DEPTH) {
        rtc.trace[rtc.count] = value;
        rtc.count++;
    }
    __real_panic_print_hex(value);
}

void IRAM_ATTR __wrap_panic_print_backtrace(const void *frame, int core)
{
    if (!captured && frame) {
        captured = true;
        const XtExcFrame *f = frame;
        rtc.magic = 0;
        rtc.boot = boot_id;
        rtc.core = core;
        rtc.cause = f->exccause;
        rtc.pc = f->pc;
        rtc.count = 0;
        for (unsigned i = 0; i < 4; ++i) rtc.elf[i] = elf_id[i];
        rtc.magic = CRASH_MAGIC;
        printing = true;
    }
    __real_panic_print_backtrace(frame, core);
    printing = false;
}

static bool valid(const crash_t *c)
{
    return c->magic == CRASH_MAGIC && c->core < 2 && c->count <= CRASH_DEPTH;
}

// Main task has an internal stack. Only a new panic writes NVS. Retain the
// latest crash across power cycles and deduplicate on the companion.
void buddy_crash_init(uint32_t boot)
{
    boot_id = boot;
    memcpy(elf_id, esp_app_get_description()->app_elf_sha256, sizeof(elf_id));
    esp_reset_reason_t reason = esp_reset_reason();
    bool fresh = reason == ESP_RST_PANIC || reason == ESP_RST_INT_WDT ||
                 reason == ESP_RST_TASK_WDT || reason == ESP_RST_WDT;
    latest = rtc;
    fresh = fresh && valid(&latest);
    rtc.magic = 0;
    rtc.samples = 0;
    if (!fresh) latest.magic = 0;
    nvs_handle_t h;
    if (nvs_open("buddy_diag", fresh ? NVS_READWRITE : NVS_READONLY, &h) != ESP_OK) {
        if (fresh) ESP_LOGW("crash", "Trace only in RAM");
        return;
    }
    if (fresh) {
        if (nvs_set_blob(h, "last", &latest, sizeof(latest)) != ESP_OK || nvs_commit(h) != ESP_OK)
            ESP_LOGW("crash", "Could not persist trace");
    } else {
        size_t len = sizeof(latest);
        if (nvs_get_blob(h, "last", &latest, &len) != ESP_OK || len != sizeof(latest))
            latest.magic = 0;
    }
    nvs_close(h);
}

size_t buddy_crash_json(char *buf, size_t size)
{
    if (!valid(&latest) || size < 2048) return 0;
    const unsigned char *id = (const unsigned char *)latest.elf;
    int n = snprintf(buf, size, "\"crash\":{\"boot\":\"%08lx\",\"core\":%lu,\"cause\":%lu,"
                     "\"pc\":%lu,\"elf\":\"", (unsigned long)latest.boot, (unsigned long)latest.core,
                     (unsigned long)latest.cause, (unsigned long)latest.pc);
    for (size_t i = 0; i < sizeof(latest.elf); i++) n += snprintf(buf+n, size-n, "%02x", id[i]);
    n += snprintf(buf+n, size-n, "\",\"trace\":[");
    for (unsigned i = 0; i < latest.count; ++i)
        n += snprintf(buf+n, size-n, "%s%lu", i ? "," : "", (unsigned long)latest.trace[i]);
    n += snprintf(buf+n, size-n, "],\"history\":[");
    uint32_t count = latest.samples < HISTORY ? latest.samples : HISTORY;
    for (unsigned i = 0; i < count; ++i) {
        const context_t *c = &latest.context[(latest.samples - count + i) % HISTORY];
        n += snprintf(buf+n, size-n, "%s[%lu,%u,%u,%u,%u,%u,%u]", i ? "," : "",
                      (unsigned long)c->up, c->obs, c->free_kb, c->mode, c->mood, c->wake, c->flags);
    }
    return n + snprintf(buf+n, size-n, "]},");
}
