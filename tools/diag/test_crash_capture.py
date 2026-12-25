"""Exercise the actual RTC/PC capture logic with simulated IDF printers and NVS."""
import json
import subprocess
import tempfile
import unittest
from pathlib import Path


class CaptureTests(unittest.TestCase):
    def test_panic_to_nvs(self):
        services = Path(__file__).resolve().parents[2] / "main/services"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for header in ("esp_attr", "esp_app_desc", "esp_system", "esp_log", "nvs",
                           "xtensa_context", "esp_err"):
                (root / (header + ".h")).touch()
            (root / "test.c").write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include <stddef.h>
#define IRAM_ATTR
#define DRAM_ATTR
#define RTC_NOINIT_ATTR
#define ESP_LOGW(...)
#define ESP_OK 0
enum { ESP_RST_PANIC=4, ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT, NVS_READWRITE, NVS_READONLY };
typedef int nvs_handle_t, esp_reset_reason_t, esp_err_t;
typedef struct { uint32_t pc, exccause; } XtExcFrame;
static int reason, writes;
static unsigned char flash[1024];
static struct { uint8_t app_elf_sha256[32]; } desc = {{0xab,0xcd}};
#define esp_app_get_description() (&desc)
int esp_reset_reason(void) { return reason; }
int nvs_open(const char *key, int mode, int *h) { *h=1; return 0; }
int nvs_set_blob(int h, const char *key, void *p, size_t n) {
    assert(n<=sizeof flash); memcpy(flash,p,n); ++writes; return 0;
}
int nvs_get_blob(int h, const char *key, void *p, size_t *n) { memcpy(p,flash,*n); return 0; }
int nvs_commit(int h) { return 0; }
void nvs_close(int h) {}
#include "buddy_crash.c"
void __real_panic_print_hex(unsigned v) {}
void __real_panic_print_backtrace(const void *frame, int core) {
    for (unsigned i=0; i<30; i++) {
        __wrap_panic_print_hex(0x42000000u + i + core*100);
        __wrap_panic_print_hex(0x3fce0000u + i);
    }
}
int main(void) {
    char buf[2048];
    buddy_crash_init(0xbeef);
    assert(!buddy_crash_json(buf,sizeof buf));
    for (unsigned i=0; i<36; i++) {
        buddy_batlog_sample_t s = {.uptime_s = i};
        buddy_crash_remember(&s);
    }
    XtExcFrame f = {0x42000001,28};
    __wrap_panic_print_backtrace(&f,0);
    __wrap_panic_print_backtrace(&f,1);
    reason = ESP_RST_PANIC;
    buddy_crash_init(0xcafe);
    assert(writes==1);
    reason = 1;
    buddy_crash_init(0x1234);
    assert(writes==1);
    size_t n=buddy_crash_json(buf,sizeof buf);
    assert(n>0 && n==strlen(buf) && n<sizeof buf);
    buf[n-1]=0;
    printf("{%s}",buf);
}
""")
            subprocess.run(["cc", "-std=c11", "-I", root, "-I", services, root / "test.c",
                            "-o", root / "test"], check=True)
            crash = json.loads(subprocess.check_output([root / "test"]))["crash"]
            self.assertEqual(crash["boot"], "0000beef")
            self.assertEqual(crash["cause"], 28)
            self.assertTrue(crash["elf"].startswith("abcd"))
            self.assertEqual(crash["trace"], list(range(0x42000000, 0x42000010)))
            self.assertEqual([r[0] for r in crash["history"]], list(range(12, 36)))
