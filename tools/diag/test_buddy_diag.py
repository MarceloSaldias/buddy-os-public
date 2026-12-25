import json
import tempfile
import unittest
from importlib.machinery import SourceFileLoader
from importlib.util import module_from_spec, spec_from_loader
from pathlib import Path
from unittest.mock import patch

loader = SourceFileLoader("diag", str(Path(__file__).with_name("buddy-diag")))
diag = module_from_spec(spec_from_loader("diag", loader))
loader.exec_module(diag)

DAY = diag.BF_BATTERY | diag.BF_SCREEN_OFF | diag.BF_WIFI | diag.BF_TS
NIGHT = diag.BF_BATTERY | diag.BF_SCREEN_OFF


def sample(t, flags=DAY, boot="a", fw="0.5.5"):
    return diag.Sample(t, round(80 - t / 1800), 4000 - t / 180, -53, flags, boot, fw)


def measure(rows, name="reposo", end=7200):
    with patch.object(diag, "samples_between", return_value=rows):
        return diag.measure(name, 0, end)


def pm(t, boot="a", recordings=0):
    return diag.parse_pm(f"""uptime_s: {t}
uptime_us: {t * 1000000}
boot_id: {boot}
fw: 0.5.5
auto_sleep_us: {t * 800000}
night_sleep_us: 0
recordings: {recordings}
frames_normal: count=120 total_us=40000 max_us=510 over_budget=0 fps_x10=299 age_ms=200
i2s_driver APB_FREQ_MAX 0 0 2 1700 1 %
i2s_driver APB_FREQ_MAX 0 0 3 2300 1 %
SLEEP     40 M        0           0 %
""")


class DiagnosticTests(unittest.TestCase):
    def setUp(self):
        self.rows = [sample(t) for t in range(0, 7201, 30)]
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        directory = patch.object(diag, "DATA_DIR", Path(tmp.name))
        directory.start()
        self.addCleanup(directory.stop)

    def test_setup_and_fit(self):
        self.rows[0] = sample(0, DAY | diag.BF_VBUS)
        self.rows[1] = sample(30, DAY & ~diag.BF_SCREEN_OFF)
        m = measure(self.rows)
        self.assertNotIn("invalid", m)
        self.assertEqual(m["start"], 360)
        self.assertAlmostEqual(m["rate_pct_h"], 2, delta=.12)
        self.assertEqual(m["rate_mv_h"], 20)

    def test_contamination(self):
        for flag in (DAY | diag.BF_VBUS, DAY | diag.BF_CHARGING, DAY | diag.BF_BUSY,
                     DAY & ~diag.BF_TS, DAY & ~diag.BF_SCREEN_OFF, NIGHT):
            with self.subTest(flag=flag):
                self.rows[100] = sample(3000, flag)
                self.assertIn("invalid", measure(self.rows))

    def test_screen_on(self):
        self.assertIn("invalid", measure([s._replace(flags=52) for s in self.rows]))

    def test_reboot_gap_stale_and_short(self):
        self.assertIn("invalid", measure(self.rows[:100] + self.rows[115:]))
        self.assertIn("invalid", measure(self.rows[:-26]))
        self.assertIn("invalid", measure(self.rows[:121], end=3600))
        self.rows[100] = sample(3000, boot="b")
        self.assertIn("invalid", measure(self.rows))

    def test_time_weighted_night(self):
        rows = [sample(t, 52) for t in range(0, 600, 30)]
        rows += [sample(t, NIGHT) for t in range(600, 7201, 240)]
        m = measure(rows, "night")
        self.assertNotIn("invalid", m)
        self.assertAlmostEqual(m["off_share"], 1 - 600 / rows[-1].ts, places=4)
        self.assertAlmostEqual(m["wifi_share"], 600 / rows[-1].ts, places=4)
        self.assertIn("invalid", measure(self.rows, "night"))

    def test_sleep_and_lock_counters(self):
        before, after = pm(500), pm(7700)
        self.assertEqual(before["frames"]["normal"]["fps"], 29.9)
        self.assertEqual(before["locks_us"]["i2s_driver/APB_FREQ_MAX"], 4000)
        self.assertEqual(diag.pm_delta(before, after)["sleep_pct"], 80)
        self.assertIsNone(diag.pm_delta(before, pm(7700, boot="b")))
        self.assertIsNone(diag.pm_delta(before, pm(100)))
        self.assertIsNone(diag.pm_delta(before, dict(after, auto_sleep_us=0)))
        self.assertIsNone(diag.pm_delta(before, dict(after, auto_sleep_us=10**11)))
        self.assertIsNone(diag.pm_delta(None, after))

    def test_dictation_required(self):
        for name, recorded, valid in (("reposo", 0, True), ("reposo", 1, False),
                                      ("dictado", 0, False), ("dictado", 1, True)):
            m = measure(self.rows)
            diag.validate_day(name, m, pm(500), pm(7700, recordings=recorded))
            self.assertEqual("invalid" not in m, valid)

    def test_no_false_green(self):
        m = measure(self.rows)
        self.assertEqual(diag.verdict("reposo", m, None, None)[0], "info")
        for i in range(1, 4):
            prev = dict(m, start=-i*8000, end=-i*8000+7200, rate_pct_h=4, rate_mv_h=35)
            diag.log({"test": "reposo", "measure": prev})
        self.assertEqual(diag.verdict("reposo", m, None, None)[0], "ok")
        for change in (dict(rssi=-75), dict(fw="0.5.4"), dict(pct_start=40), dict(rate_mv_h=49)):
            self.assertEqual(diag.verdict("reposo", dict(m, **change), None, None)[0], "info")

    def test_battery_recovery_is_not_an_improvement(self):
        rising = [s._replace(mv=8000 - s.mv) for s in self.rows]
        self.assertIn("invalid", measure(rising))

    def test_boot_id_must_match_battery_samples(self):
        m = measure(self.rows)
        diag.validate_day("reposo", m, pm(500, boot="b"), pm(7700, boot="b"))
        self.assertIn("invalid", m)

    def test_i2s_warning_uses_total_channel_time(self):
        before, after = pm(500), pm(7700)
        key = "i2s_driver/APB_FREQ_MAX"
        after["active_locks"] = [key]
        m = measure(self.rows)
        self.assertEqual(diag.verdict("reposo", m, diag.pm_delta(before, after), after)[0], "info")
        after["active_locks"] = []
        after["locks_us"][key] += 500_000_000
        self.assertEqual(diag.verdict("reposo", m, diag.pm_delta(before, after), after)[0], "error")

    def test_unreachable_start_does_not_request_unplugging(self):
        with patch.object(diag, "read_pm", return_value=None), patch.object(diag, "notify") as notify:
            diag.cmd_start("reposo", True)
        self.assertFalse((diag.DATA_DIR / "reposo.json").exists())
        self.assertEqual(notify.call_args.args[1], "Prueba no iniciada")

    def test_full_report_with_local_db(self):
        import sqlite3
        db_path = diag.DATA_DIR / "battery.sqlite"
        db = sqlite3.connect(db_path)
        db.executescript("""
            CREATE TABLE boots (boot_id TEXT, fw TEXT);
            INSERT INTO boots VALUES ('a', '0.5.5');
            CREATE TABLE samples (ts REAL, pct INTEGER, vbat_mv INTEGER, rssi INTEGER,
                                  flags INTEGER, boot_id TEXT);
        """)
        db.executemany("INSERT INTO samples VALUES (?,?,?,?,?,?)", [s[:-1] for s in self.rows])
        db.commit()
        db.close()
        with patch.object(diag, "DB", db_path), patch.dict(diag.os.environ, clear=True), \
                patch.object(diag, "read_pm", side_effect=[pm(500), pm(7700)]), \
                patch.object(diag.time, "time", side_effect=[0, 7200]), patch.object(diag, "notify") as notify:
            diag.cmd_start("reposo", True)
            diag.cmd_report("reposo", True)
        self.assertEqual(notify.call_count, 2)
        self.assertFalse((diag.DATA_DIR / "reposo.json").exists())
        entry = json.loads((diag.DATA_DIR / "log.jsonl").read_text())
        self.assertNotIn("invalid", entry["measure"])
        self.assertEqual(entry["measure"]["fw"], "0.5.5")
        self.assertEqual(entry["pm_delta"]["sleep_pct"], 80)
        self.assertEqual(entry["level"], "info")

    def test_dry_run_does_not_consume_marker(self):
        path = diag.DATA_DIR / "reposo.json"
        path.write_text(json.dumps({"ts": 0, "pm": pm(500)}))
        with patch.object(diag.time, "time", return_value=7200), patch.object(diag, "read_pm", return_value=pm(7700)), \
                patch.object(diag, "samples_between", return_value=self.rows), patch.object(diag, "notify") as notify:
            diag.cmd_report("reposo", False)
            self.assertFalse(notify.call_args.args[-1])
        self.assertTrue(path.is_file())
        self.assertFalse((diag.DATA_DIR / "log.jsonl").exists())


if __name__ == "__main__":
    unittest.main()
