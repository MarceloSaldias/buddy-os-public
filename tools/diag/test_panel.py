"""Run the board's transition code with an instrumented LVGL worker and panel."""
import subprocess
import tempfile
import unittest
from pathlib import Path

MAIN = Path(__file__).resolve().parents[2] / "main"


class PanelTests(unittest.TestCase):
    def test_boot_keeps_display_lock(self):
        source = (MAIN / "ui/buddy_ui.c").read_text()
        start = source.index("esp_err_t buddy_ui_start(void)")
        frame = source.index("lv_refr_now(NULL);", start)
        brightness = source.index("buddy_board_set_brightness(s_ui.user_brightness)", frame)
        self.assertLess(brightness, source.index("buddy_display_unlock();", frame))

    def test_transitions_and_failures(self):
        source = (MAIN / "board/buddy_board.c").read_text()
        # Only the transition functions need to run on the host. All panel
        # commands assert exclusive access, including the failure paths.
        transitions = source[source.index("static buddy_panel_stats_t s_panel_stats;"):
                             source.index("bool buddy_display_lock(")]
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "test.c").write_text(r"""
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
typedef int esp_err_t, lv_obj_t, portMUX_TYPE;
typedef struct { uint32_t sleeps, wakes, errors; } buddy_panel_stats_t;
enum { ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_STATE, IO_ERROR, BSP_LCD_TOUCH_INT, GPIO_INTR_NEGEDGE };
#define ESP_LOGI(...)
#define ESP_LOGW(...)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define xSemaphoreTake(a,b) ((void)0)
#define xSemaphoreGive(a) ((void)0)
#define pdMS_TO_TICKS(ms) (ms)
static int s_board_lock=1, s_panel=1;
static struct { int brightness_pct; } s_caps = { 80 };
static bool s_display_sleeping, s_display_waking;
static bool paused, locked, timeout, fail_pause, fail_bright, fail_sleep;
static unsigned commands, stage;
static void set_light_sleep_locked(bool on) { assert(!on); }
static void gpio_set_intr_type(int a, int b) {}
static void gpio_intr_enable(int a) {}
static int esp_lv_adapter_pause(int ms) {
    assert(!locked && !paused);
    if (fail_pause) return ESP_ERR_TIMEOUT;
    paused=true;
    return ESP_OK;
}
static int esp_lv_adapter_resume(void) {
    assert(paused);
    if (s_display_waking) assert(locked && stage==5);
    paused=false;
    return ESP_OK;
}
static bool buddy_display_lock(int ms) {
    assert(paused && !locked);
    return locked=!timeout;
}
static void buddy_display_unlock(void) { assert(locked); locked=false; }
static void command(void) { assert(locked && paused); ++commands; }
static int esp_lcd_panel_disp_on_off(int panel, bool on) {
    command();
    if (on && s_display_waking) assert(stage==2);
    return ESP_OK;
}
static int esp_lcd_panel_disp_sleep(int panel, bool sleep) {
    command();
    if (!sleep) stage=1;
    return (sleep && fail_sleep) ? IO_ERROR : ESP_OK;
}
static int write_panel_brightness_raw(uint8_t raw) {
    command();
    if (!raw) { assert(stage==1); stage=2; }
    else {
        assert(stage==4 && raw==204);
        if (fail_bright) return IO_ERROR;
        stage=5;
    }
    return ESP_OK;
}
static lv_obj_t *lv_screen_active(void) { assert(locked); return &s_panel; }
static void lv_obj_invalidate(lv_obj_t *scr) { assert(locked && stage==2); }
static void lv_refr_now(void *display) { command(); assert(stage==2); stage=3; }
static void vTaskDelay(int ms) {
    assert(locked && paused);
    if (ms==20) { assert(stage==3); stage=4; }
}
""" + transitions + r"""
int main(void) {
    fail_pause=true;
    assert(buddy_board_set_display_sleep(true)==ESP_ERR_TIMEOUT);
    assert(!commands && !paused && !locked);
    fail_pause=false;
    timeout=true;
    assert(buddy_board_set_display_sleep(true)==ESP_ERR_TIMEOUT);
    assert(!commands && !paused && !locked);
    timeout=false;
    fail_sleep=true;
    assert(buddy_board_set_display_sleep(true)==IO_ERROR);
    assert(!paused && !locked && !s_display_sleeping);
    fail_sleep=false;
    for (int i=0; i<500; i++) {
        assert(buddy_board_set_display_sleep(true)==ESP_OK);
        assert(paused && !locked && s_display_sleeping);
        unsigned n=commands;
        assert(buddy_board_set_display_sleep(true)==ESP_OK && commands==n);
        timeout=true;
        assert(buddy_board_set_display_sleep(false)==ESP_ERR_TIMEOUT);
        assert(commands==n && paused && !locked && s_display_sleeping);
        timeout=false;
        fail_bright=true;
        assert(buddy_board_set_display_sleep(false)==IO_ERROR);
        assert(paused && !locked && s_display_sleeping && !s_display_waking);
        fail_bright=false;
        assert(buddy_board_set_display_sleep(false)==ESP_OK);
        assert(!locked && !paused && !s_display_sleeping && !s_display_waking);
        n=commands;
        assert(buddy_board_set_display_sleep(false)==ESP_OK && commands==n);
    }
    buddy_panel_stats_t s=buddy_board_panel_stats();
    assert(s.sleeps==500 && s.wakes==500 && s.errors==1003);
}
""")
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", root / "test.c",
                            "-o", root / "test"], check=True)
            subprocess.run([root / "test"], check=True)
