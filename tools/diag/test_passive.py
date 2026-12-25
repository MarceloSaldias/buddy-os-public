import runpy
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

from test_buddy_diag import diag, DAY, NIGHT

BatteryStore = runpy.run_path(str(Path(__file__).resolve().parents[1] / "ota_server/server.py"))["BatteryStore"]
T = 1797217200


def row(i, flags=DAY, obs=0, rec=0, wake=0, dt=30, events=0):
    return [i, i * dt, 90 - i // 60, 4050 - i, 4100, 0 if flags & 128 else 35, -51,
            flags, 0, obs, 1, 4, 180, 9999, 9999, 4, 700, 28, 11, rec, wake, events, i * dt * 500]


class PassiveTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        db = Path(tmp.name) / "test.sqlite"
        override = patch.object(diag, "DB", db)
        override.start()
        self.addCleanup(override.stop)
        self.store = BatteryStore(db)
        self.addCleanup(self.store._con.close)

    def send(self, rows, boot="11223344", **kwargs):
        return self.store.ingest(dict(up=rows[-1][1], boot=boot, s=rows, fw="0.5.6", **kwargs),
                                 T + rows[-1][1])

    def report(self):
        return diag.passive(T, T + 86400)

    def test_legacy_and_duplicate_ingestion(self):
        self.send([row(0)[:9]], boot="old")
        self.send([row(1), row(2)])
        self.send([row(1), row(2)])
        self.assertEqual(self.report()["samples"], 2)
        self.assertEqual(self.store._con.execute("select count(*) from samples").fetchone()[0], 3)

    def test_long_screen_once_and_flags(self):
        rows = [row(i, DAY & ~128, diag.LONG_ON | diag.ECO | diag.TILT) for i in range(3)]
        self.send(rows)
        m = self.report()
        self.assertEqual(len(m["long_on"]), 1)
        alert = m["long_on"][0]
        self.assertEqual(alert["signals"], ["tilt", "eco", "long_on"])
        self.assertEqual(alert["mode"], "work_dim")
        self.assertEqual(alert["last_wake"], ["t3"])
        self.assertEqual(m["intervals_s"], {"pantalla": 60})

    def test_first_boot_is_not_a_touch(self):
        first, second = row(0, diag.BF_BATTERY), row(1, DAY & ~128)
        for sample, age in ((first, 2), (second, 32)):
            sample[1] = sample[13] = sample[14] = age
        self.send([first, second])
        self.assertEqual(self.report()["intervals_s"], {"arranque": 30})
        self.assertEqual(diag.classify(dict(obs=0, flags=4, uptime_s=2, recordings=0,
                                           touch_s=2, motion_s=2, seq=0),
                                       dict(recordings=0, uptime_s=32, touch_s=3, motion_s=32)), "interaccion")

    def test_mixed_activity(self):
        rows = [row(0), row(1, DAY | diag.BF_BUSY), row(2, obs=diag.PRESS),
                row(3), row(4, rec=1, wake=1)]
        self.send(rows)
        m = self.report()
        self.assertEqual(m["intervals_s"], dict(reposo=30, trabajo=30, interaccion=30, dictado=30))
        self.assertEqual((m["recordings"], m["wakes"]), (1, 1))
        self.assertFalse(m["stable"])

    def test_no_bridge_across_boot_usb_missing_or_hidden_wake(self):
        for cut in ("boot", "usb", "gap", "wake", "event"):
            with self.subTest(cut=cut):
                rows = [row(i, wake=int(cut == "wake" and i >= 80),
                            events=int(cut == "event" and i >= 80)) for i in range(161)]
                self.assertEqual(self.send(rows[:80]), 80)
                if cut == "usb":
                    rows[80][7] |= diag.BF_VBUS
                self.send(rows[81 if cut == "gap" else 80:], boot="other" if cut == "boot" else "11223344")
                self.assertFalse(self.report()["stable"])
                for table in ("observations", "samples"):
                    self.store._con.execute("DELETE FROM " + table)

    def test_night_requires_explicit_flag(self):
        self.send([row(i, NIGHT, diag.NIGHT, dt=240) for i in range(35)])
        m = self.report()
        self.assertEqual(m["intervals_s"], {"noche": 8160})
        self.assertEqual(m["sleep_pct"], 50.0)
        self.assertEqual(m["stable"][0]["kind"], "noche")
        self.assertEqual(diag.classify(dict(obs=0, flags=NIGHT, uptime_s=0, recordings=0, touch_s=0, motion_s=0),
                                       dict(recordings=0, uptime_s=30, touch_s=90, motion_s=90)), "sin_red")

    def test_daily_sends_one_notice_and_preview_is_read_only(self):
        self.send([row(i, NIGHT, diag.NIGHT, dt=240) for i in range(35)])
        with patch.object(diag.time, "time", return_value=T + 10000), patch.object(diag, "log") as log, \
                patch.object(diag, "notify") as notify, patch("builtins.print"):
            diag.cmd_passive(False)
            notify.assert_not_called()
            log.assert_not_called()
            diag.cmd_passive(True)
            log.assert_called_once()
            notify.assert_called_once()
            self.assertIn("noche", notify.call_args.args[2])
            self.assertIn("%/h", notify.call_args.args[2])

    def test_crash_replay_and_bounds(self):
        crash = dict(boot="abcd1234", core=0, pc=0x42001000, cause=28, elf="a"*32,
                     trace=[0x42001000], history=[[31, 16, 21, 1, 4, 2, 116]])
        self.send([row(0)], crash=crash)
        self.send([row(0)], boot="new", crash=crash)
        self.assertEqual(self.report()["crashes"], 1)
        with patch.object(diag, "SYMBOLS", diag.DB.parent):
            self.assertEqual(diag.decode_crashes()[0]["history"], crash["history"])
        with self.assertRaises(ValueError):
            self.send([row(1)], crash=dict(crash, trace=[1]*17))
        self.assertEqual(self.report()["samples"], 2)
