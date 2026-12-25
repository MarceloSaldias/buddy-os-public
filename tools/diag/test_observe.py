"""Check the firmware's screen timer without leaving a real panel on for ten minutes."""
import subprocess
import tempfile
import unittest
from pathlib import Path


class ObserveTests(unittest.TestCase):
    def test_screen_deadline(self):
        services = Path(__file__).resolve().parents[2] / "main/services"
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "freertos").mkdir()
            for header in ("buddy_audio", "buddy_board", "esp_heap_caps", "esp_timer", "freertos/FreeRTOS"):
                (root / (header + ".h")).touch()
            # The service's quoted osvaldo include would otherwise pull in the IDF.
            (root / "buddy_osvaldo.h").touch()
            (root / "buddy_observe.c").write_bytes((services / "buddy_observe.c").read_bytes())
            (root / "test.c").write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
static int64_t secs;
int64_t esp_timer_get_time(void) { return secs * 1000000; }
bool buddy_audio_is_recording(void) { return false; }
bool buddy_osvaldo_is_paused(void) { return false; }
unsigned buddy_audio_recordings(void) { return 0; }
unsigned heap_caps_get_free_size(int cap) { return 24576; }
unsigned heap_caps_get_minimum_free_size(int cap) { return 14336; }
bool buddy_board_sleep_times(int64_t *a, int64_t *n) { *a=2000; *n=3000; return true; }
#include "buddy_observe.c"
int main(void) {
    buddy_observation_t s;
    secs=599;
    buddy_observe_ui(OBS_TILT | OBS_ECO, 0, 0, 0);
    buddy_observe_sample(&s, false, true);
    assert(!(s.flags & OBS_LONG_ON));
    ++secs;
    buddy_observe_sample(&s, false, true);
    assert(s.flags == (OBS_LONG_ON | OBS_TILT | OBS_ECO));
    assert(s.free_kb==24 && s.min_kb==14 && s.sleep_ms==5);
    buddy_observe_sample(&s, false, false);
    assert(!(s.flags & OBS_LONG_ON));
    buddy_observe_touch();
    secs+=500;
    buddy_observe_sample(&s, false, true);
    assert(!(s.flags & OBS_LONG_ON) && (s.flags & OBS_STALE_UI));
    buddy_observe_motion();
    secs+=500;
    buddy_observe_sample(&s, false, true);
    assert(!(s.flags & OBS_LONG_ON));
    buddy_observe_panel(true, 0);
    secs+=900;
    buddy_observe_sample(&s, true, true);
    assert(!s.lit_s && !(s.flags & OBS_LONG_ON));
    buddy_observe_panel(false, WAKE_T3);
    buddy_observe_t3();
    secs+=1;
    buddy_observe_sample(&s, false, true);
    assert(s.lit_s==1 && s.wake==WAKE_T3 && s.wake_count==1 && s.t3_events==1);
    assert(!(s.flags & OBS_LONG_ON));
}
""")
            subprocess.run(["cc", "-std=c11", "-I", root, "-I", services, root / "test.c",
                            "-o", root / "test"], check=True)
            subprocess.run([root / "test"], check=True)
