#!/usr/bin/env python3
"""
BuddyOS Companion & OTA HTTP Server.

Runs on osvaldo over Tailscale:
  - Browser / CLI (via Caddy HTTPS): https://ota.example.com
  - Direct ESP32-S3 device endpoint (Tailscale WireGuard, no TLS): http://100.64.0.1:8787

Endpoints:
  GET  /               HTML status dashboard (OTA + Osvaldo T3 Code live telemetry)
  GET  /manifest.json  Latest firmware metadata for BuddyOS Pull OTA
  GET  /buddy_os.bin   Latest firmware binary (legacy alias: /winton_os.bin)
  POST /publish        Upload new firmware binary (?version=0.2.1&notes=...)
  GET  /api/status     Live Osvaldo CPU/RAM + T3 Code thread/question state + project scope
                       (events: question / error / done; ages: question_age_s, run_age_s,
                       done_run_s, error_age_s; waiting_kind, error_kind, inbox, inbox_title,
                       source = api | sqlite). Data comes from T3's orchestration HTTP API
                       (--t3-token-file) with a read-only statev2.sqlite fallback.
  GET  /api/inbox      Threads that need the user (questions/approvals, failures, finished
                       but unreviewed), max 6, with project, age and last agent message
  GET  /api/request/<key>  Pending question (questions + options) or approval of a thread
                       (key = inbox item "key", a short hash, or the full thread id)
  POST /api/respond    Answer it: {"key", "req_key", "answers": [[opt idx...] per question]}
                       or {"key", "req_key", "decision": "accept" | "decline"}.
                       Only accepted from the BuddyOS device (tailscale whois, --device-nodes).
  POST /api/voice/transcribe  16 kHz mono int16 LE body (<= 30 s) -> {"voice_id", "text"} via
                       T3's local speech model (device only; "" text = nothing understood)
  POST /api/voice/send {"key", "voice_id", "target": "answer" | "message" | "new", "req_key",
                       "project"}: the reviewed transcript answers the pending question (single
                       question), goes to the thread as a new message, or starts a new thread
                       in a fresh worktree of "project" (device only)
  POST /api/notify     Notification for minivaldo from any script or agent (bearer token from
                       --notify-token-file): {"title", "text", "level": "info" | "ok" | "error",
                       "source", "silent"}. Bumps event_seq with last_event "notify" and stays
                       in /api/inbox (kind "notify") until dismissed, max 6, 24 h.
  POST /api/notify/dismiss  {"key"}: drop a notification from the inbox (device only)
  POST /api/scope      Update monitored project scope: {"all_projects": bool, "enabled_ids": [...]}
                       (device only, like /api/respond)
  POST /api/battery    Minivaldo battery history batch (see BatteryStore.ingest)
  GET  /api/battery    Battery samples + drain summary (?hours=24)
  GET  /api/battery.csv  Battery samples as CSV (?hours=168)
  GET  /battery        Battery dashboard (charts, drain by state, discharge sessions)
"""

from __future__ import annotations

import argparse
import array
import base64
from datetime import datetime, timezone
import hashlib
import hmac
import html
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import re
from pathlib import Path
import secrets
import shutil
import signal
import socket
import struct
import subprocess
import sqlite3
import sys
import tempfile
import threading
import time
import unicodedata
import uuid
from urllib.parse import parse_qs, unquote, urlsplit
import urllib.error
import urllib.request

MAX_FIRMWARE_BYTES = 6 * 1024 * 1024  # 6 MiB (matches ota_0 / ota_1 partition size)
CHUNK_SIZE = 64 * 1024
DEFAULT_HOST = "0.0.0.0"
DEFAULT_PORT = 8787
DEFAULT_DATA_DIR = os.path.expanduser("~/.local/share/buddy-ota")
DEFAULT_BASE_URL = "http://100.64.0.1:8787"
DEFAULT_T3_DB = os.path.expanduser("~/.t3/userdata/statev2.sqlite")
MAX_PROJECTS_RETURNED = 16
POLL_INTERVAL_S = 2.0
# Run end states reported to minivaldo as an "error" event (cancelled is a user action, not a failure)
RUN_ERROR_STATES = ("failed", "interrupted")

# T3 Code HTTP API (preferred source). Read-only bearer token issued with:
#   t3 auth session issue --scope orchestration:read --ttl 365d --label buddyos-companion --json
DEFAULT_T3_URL = "http://127.0.0.1:3773"
DEFAULT_T3_TOKEN_FILE = os.path.expanduser("~/.config/buddy-ota/t3-token")
T3_PROTOCOL_HEADER = "x-t3-orchestration-protocol"
T3_PROTOCOL_VERSION = "2"
# Trimmed snapshot (~190 KB instead of ~1.5 MB): drops idle subagents and older settled threads
T3_SHELL_PATH = "/api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1"
T3_API_TIMEOUT_S = 3.0
T3_API_REFRESH_S = 30.0          # refetch even if the DB looks unchanged (snooze expiry, safety)
T3_API_RETRY_S = 30.0            # after an API failure, use SQLite this long before retrying
T3_ACTIVE_STATES = ("preparing", "queued", "starting", "running", "waiting")
T3_ENDED_STATES = ("completed", "failed", "interrupted")
INBOX_MAX_ITEMS = 6              # keep /api/inbox well under the firmware's 4 KB buffer
INBOX_TEXT_MAX = 160
INBOX_RANK = {"question": 0, "approval": 0, "auth": 0, "error": 1, "notify": 1, "done": 2}
# Notifications (buddy-notify): kept for the device inbox until dismissed
NOTIFY_MAX = 6
NOTIFY_TTL_S = 24 * 3600
NOTIFY_TITLE_MAX = 60
NOTIFY_SOURCE_MAX = 20
NOTIFY_LEVELS = ("info", "ok", "error")
DEFAULT_NOTIFY_TOKEN_FILE = os.path.expanduser("~/.config/buddy-ota/notify-token")
# New threads dictated on the device are started with T3's CLI (most stable write path)
DEFAULT_T3_CLI = os.path.expanduser("~/.local/bin/t3")
NEW_THREAD_TIMEOUT_S = 40.0
GIT_TIMEOUT_S = 5.0
REQUEST_MAX_QUESTIONS = 4        # AskUserQuestion allows up to 4 questions with 2-4 options
REQUEST_MAX_OPTIONS = 4
VOICE_SAMPLE_RATE = 16000          # T3 transcribes 16 kHz mono; the device records exactly that
VOICE_MAX_SECONDS = 30
VOICE_MAX_BYTES = VOICE_SAMPLE_RATE * 2 * VOICE_MAX_SECONDS   # int16 from the device
VOICE_TEXT_MAX = 400               # transcript as shown on the device (ASCII)
VOICE_TTL_S = 900.0                # transcripts wait this long for "Enviar"
VOICE_KEEP = 8
DEFAULT_VOICE_LANGUAGE = "es"
# Names Whisper mishears; T3 rewrites the aliases to the term (spellings must be unique)
VOICE_CUSTOM_WORDS = [
    {"term": "minivaldo", "aliases": ["mini valdo", "mini baldo", "mini baldu", "minibaldo", "mini waldo", "vini baldo", "vinibaldo", "vini valdo"]},
    {"term": "osvaldo", "aliases": ["os valdo", "os baldo"]},
    {"term": "BuddyOS", "aliases": ["buddy os", "badi os", "body os"]},
    {"term": "T3", "aliases": ["t tres", "te tres", "tea three"]},
    {"term": "OTA", "aliases": ["o te a"]},
]
APPROVAL_KINDS = ("command", "file-read", "file-change", "permission")
APPROVAL_DECISIONS = ("accept", "decline")
DEFAULT_DEVICE_NODES = "minivaldo"   # tailnet node names allowed to call write endpoints
DEVICE_WHOIS_TTL_S = 600.0
# Pending runtime-request kinds that need the user, mapped to what minivaldo shows
T3_REQUEST_KINDS = {
    "user_input": "question",
    "mcp-elicitation": "question",
    "command": "approval",
    "file-read": "approval",
    "file-change": "approval",
    "permission": "approval",
    "auth_refresh": "auth",
}
BATTERY_RETENTION_DAYS = 120
BATTERY_MAX_HOURS = 24 * 30
BATTERY_RATE_WINDOW_S = 3600      # drain fit window (matches firmware)
BATTERY_RATE_MIN_SPAN_S = 900
BATTERY_GAP_S = 360               # samples further apart than this break a session (> 240 s Night Mode tick)

# Firmware flag bits (main/services/buddy_batlog.h)
BF_VBUS = 1 << 0
BF_CHARGING = 1 << 1
BF_BATTERY = 1 << 2
BF_SCREEN_DIM = 1 << 3
BF_WIFI = 1 << 4
BF_TAILSCALE = 1 << 5
BF_OSV_BUSY = 1 << 6
BF_SCREEN_OFF = 1 << 7
BATTERY_VIEWS = {0: "Pebble", 1: "Settings", 2: "Diag", 3: "Diag FPS test"}
RESET_REASONS = {
    0: "unknown", 1: "power-on", 2: "external", 3: "software", 4: "panic", 5: "int-wdt",
    6: "task-wdt", 7: "wdt", 8: "deep-sleep", 9: "brownout", 10: "sdio",
}


def format_size(num_bytes: int) -> str:
    if num_bytes < 1024:
        return f"{num_bytes} B"
    if num_bytes < 1024 * 1024:
        return f"{num_bytes / 1024:.1f} KiB ({num_bytes:,} B)"
    return f"{num_bytes / (1024 * 1024):.2f} MiB ({num_bytes:,} B)"


def ascii_clean(text: str | None, max_len: int = 34) -> str:
    """Normalize text to crisp printable ASCII so LVGL built-in Montserrat has zero missing glyphs."""
    if not text:
        return ""
    norm = unicodedata.normalize("NFKD", str(text))
    cleaned = "".join(ch if 32 <= ord(ch) <= 126 else (" " if ch in "\n\r\t" else "") for ch in norm)
    cleaned = " ".join(cleaned.split()).strip()
    if len(cleaned) > max_len:
        cleaned = cleaned[: max_len - 2].rstrip() + ".."
    return cleaned


def parse_iso_epoch(value: object) -> float | None:
    """Parses T3 timestamps like '2026-12-02T20:13:31.830Z' into epoch seconds."""
    if not isinstance(value, str) or not value:
        return None
    try:
        dt = datetime.fromisoformat(value.replace("Z", "+00:00"))
    except ValueError:
        return None
    if dt.tzinfo is None:
        dt = dt.replace(tzinfo=timezone.utc)
    return dt.timestamp()


def age_s(since_epoch: float | None, now_epoch: float) -> int:
    if since_epoch is None:
        return 0
    return int(max(0.0, now_epoch - since_epoch))


def atomic_write_bytes(target: Path, data: bytes) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(
        dir=target.parent,
        prefix=f".{target.name}.",
        suffix=".tmp",
    )
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, target)
    except BaseException:
        try:
            tmp_path.unlink(missing_ok=True)
        except OSError:
            pass
        raise


def _linear_slope(points: list[tuple[float, float]]) -> float | None:
    n = len(points)
    if n < 3:
        return None
    sx = sum(p[0] for p in points)
    sy = sum(p[1] for p in points)
    sxx = sum(p[0] * p[0] for p in points)
    sxy = sum(p[0] * p[1] for p in points)
    den = n * sxx - sx * sx
    if abs(den) < 1e-12:
        return None
    return (n * sxy - sx * sy) / den


def _on_battery(flags: int) -> bool:
    return bool(flags & BF_BATTERY) and not (flags & BF_VBUS)


def _state_label(flags: int, view: int, bri: int) -> str:
    """Bucket that drives consumption: what the screen is doing + radio activity."""
    if flags & BF_SCREEN_OFF:
        screen = "Pantalla apagada"
    elif flags & BF_SCREEN_DIM:
        screen = f"Pebble dormido (brillo {bri}%)"
    else:
        screen = f"{BATTERY_VIEWS.get(view, 'View ' + str(view))}, brillo {bri}%"
    if not (flags & BF_WIFI):
        net = "sin Wi-Fi"
    elif flags & BF_OSV_BUSY:
        net = "Wi-Fi + Osvaldo activo"
    else:
        net = "Wi-Fi"
    return f"{screen} · {net}"


class BatteryStore:
    """SQLite history of Minivaldo battery samples uploaded by the firmware batlog service."""

    def __init__(self, db_path: Path) -> None:
        self.db_path = db_path
        self._lock = threading.Lock()
        self._con = sqlite3.connect(str(db_path), check_same_thread=False)
        self._con.execute("PRAGMA journal_mode=WAL")
        self._con.executescript(
            """
            CREATE TABLE IF NOT EXISTS boots (
                boot_id TEXT PRIMARY KEY,
                first_seen REAL NOT NULL,
                fw TEXT,
                reset_reason INTEGER
            );
            CREATE TABLE IF NOT EXISTS samples (
                boot_id TEXT NOT NULL,
                seq INTEGER NOT NULL,
                ts REAL NOT NULL,
                uptime_s INTEGER NOT NULL,
                pct INTEGER NOT NULL,
                vbat_mv INTEGER NOT NULL,
                vsys_mv INTEGER NOT NULL,
                bri INTEGER NOT NULL,
                rssi INTEGER NOT NULL,
                flags INTEGER NOT NULL,
                view INTEGER NOT NULL,
                PRIMARY KEY (boot_id, seq)
            );
            CREATE INDEX IF NOT EXISTS samples_ts ON samples(ts);
            CREATE TABLE IF NOT EXISTS observations (
                boot_id TEXT NOT NULL, seq INTEGER NOT NULL,
                obs INTEGER, mode INTEGER, mood INTEGER, idle_s INTEGER,
                touch_s INTEGER, motion_s INTEGER, wake INTEGER, lit_s INTEGER,
                free_kb INTEGER, min_kb INTEGER, recordings INTEGER,
                wake_count INTEGER, t3_events INTEGER, sleep_ms INTEGER,
                PRIMARY KEY (boot_id, seq)
            );
            CREATE TABLE IF NOT EXISTS crashes (
                boot_id TEXT NOT NULL, elf TEXT NOT NULL, received REAL NOT NULL,
                core INTEGER, cause INTEGER, pc INTEGER, trace TEXT, history TEXT,
                PRIMARY KEY (boot_id, elf)
            );
            """
        )
        self._con.commit()
        self._last_prune = 0.0

    def ingest(self, data: dict, recv_ts: float) -> int:
        boot_id = str(data.get("boot", ""))[:16]
        if not boot_id:
            raise ValueError("missing boot")
        up_now = int(data.get("up", 0))
        rows, observations = [], []
        crash = data.get("crash")
        if crash is not None:
            if not (isinstance(crash, dict) and isinstance(crash.get("boot"), str)
                    and re.fullmatch(r"[a-f0-9]{8}", crash["boot"])
                    and isinstance(crash.get("elf"), str)
                    and re.fullmatch(r"[a-f0-9]{32}", str(crash.get("elf")))
                    and isinstance(crash.get("trace"), list) and len(crash["trace"]) <= 16
                    and isinstance(crash.get("history"), list) and len(crash["history"]) <= 24
                    and all(isinstance(row, list) and len(row) == 7 and
                            all(type(v) is int and 0 <= v <= 0xffffffff for v in row)
                            for row in crash["history"])
                    and crash.get("core") in (0, 1)
                    and all(type(v) is int and 0 <= v <= 0xffffffff
                            for v in [crash.get("pc"), crash.get("cause"), *crash["trace"]])):
                raise ValueError("invalid panic trace")
        for item in data.get("s", []):
            if not isinstance(item, list) or len(item) < 9:
                continue
            seq, uptime_s, pct, vbat, vsys, bri, rssi, flags, view = (int(x) for x in item[:9])
            ts = recv_ts - max(0, up_now - uptime_s)
            rows.append((boot_id, seq, ts, uptime_s, pct, vbat, vsys, bri, rssi, flags, view))
            # The 9-field battery protocol remains valid for older images.
            if len(item) >= 23:
                extra = item[9:23]
                if not all(type(x) is int and 0 <= x <= 0xffffffff for x in extra):
                    raise ValueError("invalid display observation")
                observations.append((boot_id, seq, *extra))
        with self._lock, self._con:
            self._con.execute(
                "INSERT OR IGNORE INTO boots(boot_id, first_seen, fw, reset_reason) VALUES (?,?,?,?)",
                (boot_id, recv_ts - up_now, str(data.get("fw", ""))[:32], int(data.get("rst", 0))),
            )
            self._con.executemany("INSERT OR IGNORE INTO samples VALUES (?,?,?,?,?,?,?,?,?,?,?)", rows)
            self._con.executemany(
                "INSERT OR IGNORE INTO observations VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", observations)
            if crash is not None:
                self._con.execute("INSERT OR IGNORE INTO crashes VALUES (?,?,?,?,?,?,?,?)",
                                  (crash["boot"], crash["elf"], recv_ts, crash["core"],
                                   crash["cause"], crash["pc"], json.dumps(crash["trace"]),
                                   json.dumps(crash["history"])))
            if recv_ts - self._last_prune > 3600:
                self._last_prune = recv_ts
                cutoff = recv_ts - BATTERY_RETENTION_DAYS * 86400
                self._con.execute("DELETE FROM observations WHERE (boot_id,seq) IN "
                                  "(SELECT boot_id,seq FROM samples WHERE ts < ?)", (cutoff,))
                self._con.execute("DELETE FROM samples WHERE ts < ?", (cutoff,))
            self._con.commit()
        return len(rows)

    def rows(self, hours: float) -> list[tuple]:
        since = time.time() - hours * 3600
        with self._lock:
            return self._con.execute(
                """
                SELECT ts, pct, vbat_mv, vsys_mv, bri, rssi, flags, view, boot_id
                FROM samples WHERE ts >= ? ORDER BY ts
                """,
                (since,),
            ).fetchall()

    def boots(self, hours: float) -> list[dict]:
        since = time.time() - hours * 3600
        with self._lock:
            rows = self._con.execute(
                "SELECT boot_id, first_seen, fw, reset_reason FROM boots WHERE first_seen >= ? ORDER BY first_seen",
                (since,),
            ).fetchall()
        return [
            {"boot_id": b, "ts": t, "fw": fw, "reset_reason": RESET_REASONS.get(r, str(r))}
            for b, t, fw, r in rows
        ]

    def report(self, hours: float) -> dict:
        rows = self.rows(hours)
        samples = [[round(r[0], 1), r[1], r[2], r[3], r[4], r[5], r[6], r[7]] for r in rows]

        # Discharge sessions: contiguous on-battery runs (same boot, no big gaps)
        sessions: list[list[tuple]] = []
        cur: list[tuple] = []
        prev = None
        for r in rows:
            contiguous = prev is not None and r[8] == prev[8] and (r[0] - prev[0]) <= BATTERY_GAP_S
            if _on_battery(r[6]) and r[1] >= 0:
                if cur and not contiguous:
                    sessions.append(cur)
                    cur = []
                cur.append(r)
            elif cur:
                sessions.append(cur)
                cur = []
            prev = r
        if cur:
            sessions.append(cur)

        sess_out = []
        for sess in sessions:
            dur_h = (sess[-1][0] - sess[0][0]) / 3600.0
            drop = sess[0][1] - sess[-1][1]
            slope = _linear_slope([((r[0] - sess[0][0]) / 3600.0, r[1]) for r in sess])
            dim_share = sum(1 for r in sess if r[6] & BF_SCREEN_DIM) / len(sess)
            sess_out.append(
                {
                    "start": sess[0][0],
                    "end": sess[-1][0],
                    "hours": round(dur_h, 2),
                    "pct_start": sess[0][1],
                    "pct_end": sess[-1][1],
                    "drop_pct": drop,
                    "rate_pct_h": round(-slope, 2) if (slope is not None and dur_h >= 0.25) else None,
                    "avg_bri": round(sum(r[4] for r in sess) / len(sess)),
                    "dim_share": round(dim_share, 2),
                    "ongoing": bool(sess is sessions[-1] and rows[-1] is sess[-1]),
                }
            )

        # Drain attributed to state: sum % lost and time spent per state across consecutive on-battery pairs
        states: dict[str, dict] = {}
        for a, b in zip(rows, rows[1:]):
            dt = b[0] - a[0]
            if a[8] != b[8] or dt <= 0 or dt > BATTERY_GAP_S or not (_on_battery(a[6]) and _on_battery(b[6])):
                continue
            if a[1] < 0 or b[1] < 0:
                continue
            key = _state_label(a[6], a[7], a[4])
            st = states.setdefault(key, {"state": key, "hours": 0.0, "drop_pct": 0.0, "drop_mv": 0.0})
            st["hours"] += dt / 3600.0
            st["drop_pct"] += a[1] - b[1]
            st["drop_mv"] += a[2] - b[2]
        state_out = []
        for st in states.values():
            h = st["hours"]
            state_out.append(
                {
                    "state": st["state"],
                    "hours": round(h, 2),
                    "rate_pct_h": round(st["drop_pct"] / h, 2) if h > 0 else None,
                    "rate_mv_h": round(st["drop_mv"] / h, 1) if h > 0 else None,
                    "confident": h >= 1.0,
                }
            )
        state_out.sort(key=lambda x: -x["hours"])

        summary: dict = {"samples": len(rows), "last": None}
        if rows:
            last = rows[-1]
            summary["last"] = {
                "ts": last[0],
                "age_s": int(time.time() - last[0]),
                "pct": last[1],
                "vbat_mv": last[2],
                "vsys_mv": last[3],
                "bri": last[4],
                "rssi": last[5],
                "on_battery": _on_battery(last[6]),
                "charging": bool(last[6] & BF_CHARGING),
                "screen_dim": bool(last[6] & BF_SCREEN_DIM),
                "screen_off": bool(last[6] & BF_SCREEN_OFF),
                "view": BATTERY_VIEWS.get(last[7], str(last[7])),
            }
            if sess_out and sess_out[-1]["ongoing"]:
                sess = sessions[-1]
                t_end = sess[-1][0]
                window = [r for r in sess if r[0] >= t_end - BATTERY_RATE_WINDOW_S]
                if window and t_end - window[0][0] >= BATTERY_RATE_MIN_SPAN_S:
                    sp = _linear_slope([((r[0] - window[0][0]) / 3600.0, r[1]) for r in window])
                    sv = _linear_slope([((r[0] - window[0][0]) / 3600.0, r[2]) for r in window])
                    if sp is not None:
                        rate = -sp
                        summary["rate_pct_h"] = round(rate, 2)
                        summary["rate_mv_h"] = round(-sv, 1) if sv is not None else None
                        summary["remaining_h"] = round(last[1] / rate, 1) if rate > 0.05 else None
                summary["session_hours"] = sess_out[-1]["hours"]
                summary["session_drop_pct"] = sess_out[-1]["drop_pct"]

        rated = [s for s in sess_out if s["rate_pct_h"] is not None and s["hours"] >= 1.0]
        if rated:
            tot_h = sum(s["hours"] for s in rated)
            summary["avg_rate_pct_h"] = round(sum(s["rate_pct_h"] * s["hours"] for s in rated) / tot_h, 2)

        return {
            "hours": hours,
            "now": time.time(),
            "summary": summary,
            "samples": samples,
            "sessions": sess_out,
            "states": state_out,
            "boots": self.boots(hours),
            "fields": ["ts", "pct", "vbat_mv", "vsys_mv", "bri", "rssi", "flags", "view"],
        }

    def csv(self, hours: float) -> str:
        lines = ["iso_time,pct,vbat_mv,vsys_mv,brightness,rssi,on_battery,charging,screen_dim,screen_off,wifi,tailscale,osvaldo_busy,view,boot_id"]
        for ts, pct, vbat, vsys, bri, rssi, flags, view, boot in self.rows(hours):
            iso = datetime.fromtimestamp(ts, timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
            lines.append(
                ",".join(
                    str(x)
                    for x in (
                        iso, pct, vbat, vsys, bri, rssi,
                        int(_on_battery(flags)), int(bool(flags & BF_CHARGING)),
                        int(bool(flags & BF_SCREEN_DIM)), int(bool(flags & BF_SCREEN_OFF)),
                        int(bool(flags & BF_WIFI)), int(bool(flags & BF_TAILSCALE)), int(bool(flags & BF_OSV_BUSY)),
                        BATTERY_VIEWS.get(view, view), boot,
                    )
                )
            )
        return "\n".join(lines) + "\n"


class T3ApiError(Exception):
    pass


class T3ApiClient:
    """Minimal client for T3 Code's orchestration HTTP API (read-only bearer token)."""

    def __init__(self, base_url: str, token_file: Path) -> None:
        self.base_url = base_url.rstrip("/")
        self.token_file = token_file
        self._token = ""
        self._token_mtime = 0.0

    def _load_token(self) -> str:
        try:
            mtime = self.token_file.stat().st_mtime
        except OSError:
            self._token = ""
            self._token_mtime = 0.0
            return ""
        if mtime != self._token_mtime:
            try:
                self._token = self.token_file.read_text(encoding="utf-8").strip()
            except OSError:
                self._token = ""
            self._token_mtime = mtime
        return self._token

    def configured(self) -> bool:
        return bool(self._load_token())

    def fetch_shell(self) -> dict:
        token = self._load_token()
        if not token:
            raise T3ApiError(f"no token in {self.token_file}")
        req = urllib.request.Request(
            self.base_url + T3_SHELL_PATH,
            headers={
                "Authorization": f"Bearer {token}",
                T3_PROTOCOL_HEADER: T3_PROTOCOL_VERSION,
                "Accept": "application/json",
            },
        )
        try:
            with urllib.request.urlopen(req, timeout=T3_API_TIMEOUT_S) as resp:
                body = resp.read()
        except urllib.error.HTTPError as exc:
            raise T3ApiError(f"HTTP {exc.code} from {T3_SHELL_PATH}") from exc
        except (urllib.error.URLError, OSError, TimeoutError) as exc:
            raise T3ApiError(f"T3 API unreachable: {exc}") from exc
        try:
            data = json.loads(body)
        except ValueError as exc:
            raise T3ApiError("T3 API returned invalid JSON") from exc
        if not isinstance(data, dict) or not isinstance(data.get("threads"), list):
            raise T3ApiError("unexpected T3 shell snapshot shape (resumable or schema change?)")
        return data


    def transcribe(self, pcm16: bytes, language: str, timeout_s: float = 90.0) -> str:
        """16 kHz mono int16 LE -> text with T3's local speech model (/api/voice/transcribe).
        T3 wants: uint32 LE options length + options JSON + float32 LE PCM."""
        token = self._load_token()
        if not token:
            raise T3ApiError(f"no token in {self.token_file}")
        samples = array.array("h")
        samples.frombytes(pcm16[: len(pcm16) - (len(pcm16) % 2)])
        if sys.byteorder != "little":
            samples.byteswap()
        # Quiet dictation (mic at arm's length) is boosted toward ~60 % peak, max x8
        peak = max((abs(v) for v in samples), default=0)
        gain = min(8.0, 20000.0 / peak) if 0 < peak < 20000 else 1.0
        floats = array.array("f", (max(-1.0, min(1.0, v * gain / 32768.0)) for v in samples))
        if sys.byteorder != "little":
            floats.byteswap()
        opts = json.dumps(
            {
                "speechLanguage": language,
                "speechTranslateToEnglish": False,
                "speechCustomWords": VOICE_CUSTOM_WORDS,
                "speechRemoveFillerWords": True,
            }
        ).encode("utf-8")
        body = struct.pack("<I", len(opts)) + opts + floats.tobytes()
        req = urllib.request.Request(
            self.base_url + "/api/voice/transcribe",
            data=body,
            method="POST",
            headers={"Authorization": f"Bearer {token}", "Content-Type": "application/octet-stream"},
        )
        try:
            with urllib.request.urlopen(req, timeout=timeout_s) as resp:
                data = json.loads(resp.read() or b"{}")
        except urllib.error.HTTPError as exc:
            detail = ""
            try:
                detail = json.loads(exc.read() or b"{}").get("code") or ""
            except Exception:
                pass
            raise T3ApiError(f"transcribe HTTP {exc.code} {detail}".strip()) from exc
        except (urllib.error.URLError, OSError, TimeoutError, ValueError) as exc:
            raise T3ApiError(f"transcribe failed: {exc}") from exc
        return str((data or {}).get("text") or "").strip()

    # ---- WebSocket RPC (Effect RPC over /ws, JSON frames) ----

    def _ws_ticket(self, token: str) -> str:
        req = urllib.request.Request(
            self.base_url + "/api/auth/websocket-ticket",
            method="POST",
            data=b"",
            headers={"Authorization": f"Bearer {token}"},
        )
        try:
            with urllib.request.urlopen(req, timeout=T3_API_TIMEOUT_S) as resp:
                data = json.loads(resp.read())
        except urllib.error.HTTPError as exc:
            raise T3ApiError(f"HTTP {exc.code} issuing a WebSocket ticket") from exc
        except (urllib.error.URLError, OSError, TimeoutError, ValueError) as exc:
            raise T3ApiError(f"WebSocket ticket failed: {exc}") from exc
        ticket = data.get("ticket") if isinstance(data, dict) else None
        if not ticket:
            raise T3ApiError("T3 returned no WebSocket ticket")
        return str(ticket)

    def rpc(self, tag: str, payload: dict, timeout_s: float = 10.0) -> object:
        """One request/response over a fresh WebSocket. Returns the success value or raises."""
        token = self._load_token()
        if not token:
            raise T3ApiError(f"no token in {self.token_file}")
        ticket = self._ws_ticket(token)
        parsed = urlsplit(self.base_url)
        host = parsed.hostname or "127.0.0.1"
        port = parsed.port or 80
        try:
            sock = socket.create_connection((host, port), timeout=timeout_s)
        except OSError as exc:
            raise T3ApiError(f"T3 WebSocket unreachable: {exc}") from exc
        try:
            key = base64.b64encode(os.urandom(16)).decode()
            sock.sendall(
                (
                    f"GET /ws?orchestrationProtocol={T3_PROTOCOL_VERSION}&wsTicket={ticket} HTTP/1.1\r\n"
                    f"Host: {host}:{port}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                    f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n"
                ).encode()
            )
            head = b""
            while b"\r\n\r\n" not in head:
                chunk = sock.recv(1)
                if not chunk:
                    raise T3ApiError("T3 closed the WebSocket handshake")
                head += chunk
                if len(head) > 16384:
                    raise T3ApiError("WebSocket handshake too large")
            status_line = head.split(b"\r\n", 1)[0].decode(errors="replace")
            if " 101 " not in status_line:
                raise T3ApiError(f"WebSocket upgrade refused: {status_line}")

            def recv_exact(n: int) -> bytes:
                buf = b""
                while len(buf) < n:
                    chunk = sock.recv(n - len(buf))
                    if not chunk:
                        raise T3ApiError("T3 closed the WebSocket")
                    buf += chunk
                return buf

            def send_frame(opcode: int, data: bytes) -> None:
                mask = os.urandom(4)
                n = len(data)
                if n < 126:
                    frame = bytes([0x80 | opcode, 0x80 | n])
                elif n < 65536:
                    frame = bytes([0x80 | opcode, 0x80 | 126]) + struct.pack(">H", n)
                else:
                    frame = bytes([0x80 | opcode, 0x80 | 127]) + struct.pack(">Q", n)
                sock.sendall(frame + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

            req_id = "1"
            send_frame(0x1, json.dumps({"_tag": "Request", "id": req_id, "tag": tag, "payload": payload, "headers": []}).encode())
            deadline = time.monotonic() + timeout_s
            message = b""
            while time.monotonic() < deadline:
                b1, b2 = recv_exact(2)
                n = b2 & 0x7F
                if n == 126:
                    n = struct.unpack(">H", recv_exact(2))[0]
                elif n == 127:
                    n = struct.unpack(">Q", recv_exact(8))[0]
                if b2 & 0x80:
                    recv_exact(4)  # servers never mask, but be tolerant
                data = recv_exact(n)
                opcode = b1 & 0x0F
                if opcode == 0x9:          # ping -> pong
                    send_frame(0xA, data)
                    continue
                if opcode == 0x8:
                    raise T3ApiError("T3 closed the WebSocket before answering")
                if opcode in (0x1, 0x2, 0x0):
                    message += data
                    if not (b1 & 0x80):
                        continue           # fragmented frame, wait for the rest
                    try:
                        msg = json.loads(message)
                    except ValueError:
                        message = b""
                        continue
                    message = b""
                    if not isinstance(msg, dict):
                        continue
                    if msg.get("_tag") == "Ping":
                        send_frame(0x1, b'{"_tag":"Pong"}')
                        continue
                    if msg.get("_tag") == "Exit" and str(msg.get("requestId")) == req_id:
                        exit_ = msg.get("exit") or {}
                        if exit_.get("_tag") == "Success":
                            return exit_.get("value")
                        detail = "rpc failed"
                        for c in exit_.get("cause") or []:
                            err = c.get("error") if isinstance(c, dict) else None
                            if isinstance(err, dict):
                                detail = str(err.get("detail") or err.get("message") or err.get("_tag") or detail)
                                break
                        raise T3ApiError(detail)
            raise T3ApiError(f"T3 RPC {tag} timed out")
        except socket.timeout as exc:
            raise T3ApiError(f"T3 RPC {tag} timed out") from exc
        except OSError as exc:
            raise T3ApiError(f"T3 WebSocket error: {exc}") from exc
        finally:
            try:
                sock.close()
            except OSError:
                pass

    def dispatch(self, command: dict) -> object:
        command = dict(command)
        command.setdefault("commandId", f"buddyos-{uuid.uuid4()}")
        return self.rpc("orchestration.dispatchCommand", command)


class DeviceGate:
    """Write endpoints only accept the BuddyOS device, identified by its tailnet node name
    (tailscale whois on the socket peer address; WireGuard makes it unspoofable)."""

    def __init__(self, node_names: list[str]) -> None:
        self.node_names = {n.strip().lower() for n in node_names if n.strip()}
        self._cache: dict[str, tuple[float, bool]] = {}
        self._lock = threading.Lock()

    def allowed(self, peer_ip: str) -> bool:
        now = time.monotonic()
        with self._lock:
            hit = self._cache.get(peer_ip)
            if hit and hit[0] > now:
                return hit[1]
        ok = False
        try:
            out = subprocess.run(
                ["tailscale", "whois", "--json", peer_ip],
                capture_output=True,
                text=True,
                timeout=3,
                check=False,
            )
            if out.returncode == 0:
                node = (json.loads(out.stdout) or {}).get("Node") or {}
                names = {
                    str(node.get("ComputedName") or "").lower(),
                    str((node.get("Hostinfo") or {}).get("Hostname") or "").lower(),
                    str(node.get("Name") or "").split(".")[0].lower(),
                }
                ok = bool(names & self.node_names)
        except (OSError, ValueError, subprocess.SubprocessError):
            ok = False
        with self._lock:
            self._cache[peer_ip] = (now + (DEVICE_WHOIS_TTL_S if ok else 30.0), ok)
        return ok


def _min_epoch(current: float | None, value: object) -> float | None:
    epoch = parse_iso_epoch(value)
    if epoch is None:
        return current
    return epoch if current is None else min(current, epoch)


_MD_LINK_RE = re.compile(r"\[([^\]]*)\]\([^)]*\)")
_MD_NOISE_RE = re.compile(r"[*_`#>|]+")
_MD_BULLET_RE = re.compile(r"(^|\n)\s*(?:[-+]|\d+\.)\s+")


def plain_snippet(text: str | None, max_len: int = INBOX_TEXT_MAX) -> str:
    """Markdown -> one plain ASCII line for the device (links keep their text)."""
    if not text:
        return ""
    t = _MD_LINK_RE.sub(r"\1", str(text))
    t = _MD_BULLET_RE.sub(r"\1", t)
    t = _MD_NOISE_RE.sub("", t)
    return ascii_clean(t, max_len)


class OsvaldoMonitor:
    """Background collector for Linux CPU/RAM + T3 Code thread status.

    Prefers T3's orchestration HTTP API (thread status, blocking questions, failure class,
    inbox/settled state, subagent lineage). Falls back to reading statev2.sqlite read-only
    when no token is configured or the API fails. The SQLite `data_version` is used as a
    cheap change trigger so the API snapshot is only fetched when T3 wrote something.
    """

    def __init__(
        self, data_dir: Path, t3_db_path: Path, t3_api: T3ApiClient | None = None, t3_cli: str = ""
    ) -> None:
        self.data_dir = data_dir
        self.scope_path = data_dir / "osvaldo_scope.json"
        self.notes_path = data_dir / "notifications.json"
        self.t3_db_path = t3_db_path
        self.t3_api = t3_api
        self.t3_cli = t3_cli or shutil.which("t3") or DEFAULT_T3_CLI
        self.hostname = ascii_clean(socket.gethostname() or "osvaldo", 24) or "osvaldo"

        # Source selection / API change detection
        self._poll_lock = threading.Lock()
        self._source = "none"            # "api" | "sqlite" | "none"
        self._api_retry_at = 0.0         # monotonic; API is skipped until then after a failure
        self._api_error = ""
        self._api_last_fetch = 0.0
        self._api_cache: dict | None = None   # last collected result from the API
        self._api_run_keys: dict[str, tuple] = {}
        self._api_primed_epoch: float | None = None
        self._dv_con: sqlite3.Connection | None = None
        self._dv_last: int | None = None
        self._attention: list[dict] = []
        self._pending: dict[str, dict] = {}   # thread_id -> attention entry with request_id
        self._voices: dict[str, dict] = {}    # voice_id -> {"text", "ts"} awaiting "Enviar"
        self._voice_lock = threading.Lock()
        self._snippets: dict[str, tuple[str, str]] = {}  # thread_id -> (msg_key, text)
        self._snip_lock = threading.Lock()  # get_inbox runs on concurrent HTTP threads

        self._lock = threading.Lock()
        self._cond = threading.Condition(self._lock)
        self._stop = threading.Event()
        self._sig = ""
        self._prev_cpu: tuple[int, int] | None = None
        self._cpu_pct = 0
        self._ram_pct = 0

        self._all_projects = True
        self._enabled_ids: set[str] = set()
        self._load_scope()

        self._initialized = False
        self._prev_running: dict[str, str] = {}
        self._prev_waiting: set[str] = set()
        self._event_seq = 0
        self._last_event = "none"
        self._done_title = ""
        self._done_ts = 0.0
        self._done_run_s = 0
        self._error_title = ""
        self._error_ts = 0.0
        self._question_since: float | None = None  # epoch of the oldest pending question
        self._run_since: float | None = None       # epoch of the oldest active run
        self._inbox_n = -1                         # last inbox count (part of the sig)

        # Notifications (buddy-notify), guarded by self._lock; persisted to notes_path
        self._notes: list[dict] = []    # {id, title, text, level, source, ts}, oldest first
        self._notes_gen = 0             # bumps on every add/dismiss/expiry (part of the sig)
        self._notify_title = ""         # notification behind the latest "notify" event
        self._notify_level = ""
        self._notify_source = ""
        self._notify_silent = False
        self._load_notes()

        self._snapshot: dict = {
            "host": self.hostname,
            "cpu_pct": 0,
            "ram_pct": 0,
            "running": 0,
            "waiting": 0,
            "active_title": "",
            "waiting_title": "",
            "done_title": "",
            "done_age_s": 9999,
            "done_run_s": 0,
            "error_title": "",
            "error_age_s": 9999,
            "question_age_s": 0,
            "run_age_s": 0,
            "event_seq": 0,
            "last_event": "none",
            "waiting_kind": "",
            "error_kind": "",
            "inbox": 0,
            "inbox_title": "",
            "source": "none",
            "all_projects": self._all_projects,
            "projects": [],
            **self._notify_fields_locked(),
        }
        self._error_kind = ""

        self._poll_once()
        self._thread = threading.Thread(target=self._run, name="osvaldo_mon", daemon=True)
        self._thread.start()

    def stop(self) -> None:
        self._stop.set()
        with self._cond:
            self._cond.notify_all()

    def source_info(self) -> dict:
        with self._lock:
            return {"source": self._source, "api_error": self._api_error}

    def _load_scope(self) -> None:
        if not self.scope_path.is_file():
            self._all_projects = True
            self._enabled_ids = set()
            return
        try:
            raw = json.loads(self.scope_path.read_text(encoding="utf-8"))
            self._all_projects = bool(raw.get("all_projects", True))
            ids = raw.get("enabled_ids", [])
            if isinstance(ids, list):
                self._enabled_ids = {str(x) for x in ids if isinstance(x, str) and x}
            else:
                self._enabled_ids = set()
        except Exception:
            self._all_projects = True
            self._enabled_ids = set()

    def set_scope(self, all_projects: bool, enabled_ids: list[str]) -> dict:
        clean_ids = [str(x).strip() for x in enabled_ids if isinstance(x, str) and str(x).strip()]
        with self._lock:
            self._all_projects = bool(all_projects)
            self._enabled_ids = set(clean_ids)
            payload = {
                "all_projects": self._all_projects,
                "enabled_ids": sorted(self._enabled_ids),
            }
        atomic_write_bytes(self.scope_path, (json.dumps(payload, indent=2) + "\n").encode("utf-8"))
        self._poll_once(force=True)  # the cached API result was filtered with the old scope
        return self.get_status()

    # ---------------- Notifications (buddy-notify) ----------------

    def _load_notes(self) -> None:
        try:
            raw = json.loads(self.notes_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return
        notes = raw.get("notes") if isinstance(raw, dict) else None
        if not isinstance(notes, list):
            return
        now = time.time()
        for n in notes:
            if (
                isinstance(n, dict)
                and isinstance(n.get("id"), str)
                and isinstance(n.get("title"), str)
                and isinstance(n.get("ts"), (int, float))
                and now - float(n["ts"]) < NOTIFY_TTL_S
            ):
                self._notes.append(
                    {
                        "id": n["id"][:12],
                        "title": n["title"],
                        "text": str(n.get("text") or ""),
                        "level": n.get("level") if n.get("level") in NOTIFY_LEVELS else "info",
                        "source": str(n.get("source") or ""),
                        "ts": float(n["ts"]),
                    }
                )
        self._notes = self._notes[-NOTIFY_MAX:]

    def _save_notes_locked(self) -> None:
        try:
            atomic_write_bytes(
                self.notes_path, (json.dumps({"notes": self._notes}, indent=2) + "\n").encode("utf-8")
            )
        except OSError as exc:
            sys.stderr.write(f"[osvaldo_mon] could not save notifications: {exc}\n")
            sys.stderr.flush()

    def _expire_notes_locked(self, now_epoch: float) -> bool:
        keep = [n for n in self._notes if now_epoch - n["ts"] < NOTIFY_TTL_S]
        if len(keep) == len(self._notes):
            return False
        self._notes = keep
        self._notes_gen += 1
        self._save_notes_locked()
        return True

    def _notify_fields_locked(self) -> dict:
        return {
            "notify_title": self._notify_title,
            "notify_level": self._notify_level,
            "notify_source": self._notify_source,
            "notify_silent": self._notify_silent,
            "notes": len(self._notes),
        }

    def _update_sig_locked(self) -> None:
        """Status signature: the device long-polls on it and refetches the inbox when it moves."""
        snap = self._snapshot
        new_sig = (
            f"{snap.get('running', 0)}-{snap.get('waiting', 0)}-{self._event_seq}"
            f"-{int(bool(snap.get('all_projects', True)))}-{len(snap.get('projects', []))}"
            f"-{self._inbox_n}-{self._notes_gen}"
        )
        if new_sig != self._sig:
            self._sig = new_sig
            self._cond.notify_all()

    def notify(self, title: str, text: str = "", level: str = "info", source: str = "",
               silent: bool = False) -> tuple[int, dict]:
        title_c = ascii_clean(title, NOTIFY_TITLE_MAX)
        if not title_c:
            return 400, {"ok": False, "error": "title is required"}
        if level not in NOTIFY_LEVELS:
            return 400, {"ok": False, "error": "level must be info, ok or error"}
        note = {
            "id": uuid.uuid4().hex[:12],
            "title": title_c,
            "text": ascii_clean(re.sub(r"\*\*|`", "", text), INBOX_TEXT_MAX),  # keep _ in file names
            "level": level,
            "source": ascii_clean(source, NOTIFY_SOURCE_MAX),
            "ts": time.time(),
        }
        with self._cond:
            self._expire_notes_locked(note["ts"])
            self._notes.append(note)
            self._notes = self._notes[-NOTIFY_MAX:]
            self._notes_gen += 1
            self._save_notes_locked()
            self._event_seq += 1
            self._last_event = "notify"
            self._notify_title = title_c
            self._notify_level = level
            self._notify_source = note["source"]
            self._notify_silent = bool(silent)
            self._snapshot.update(self._notify_fields_locked())
            self._snapshot["event_seq"] = self._event_seq
            self._snapshot["last_event"] = self._last_event
            self._update_sig_locked()
        sys.stdout.write(f"[osvaldo_mon] notify ({level}{', silent' if silent else ''}) from "
                         f"{note['source'] or '?'}: {title_c}\n")
        sys.stdout.flush()
        return 200, {"ok": True, "key": note["id"]}

    def dismiss_note(self, key: str) -> tuple[int, dict]:
        with self._cond:
            keep = [n for n in self._notes if n["id"] != key]
            if len(keep) == len(self._notes):
                return 404, {"ok": False, "error": "notification not found"}
            self._notes = keep
            self._notes_gen += 1
            self._save_notes_locked()
            self._snapshot["notes"] = len(self._notes)
            self._update_sig_locked()
        return 200, {"ok": True}

    def get_status(self, *, wait_s: float = 0.0, since_sig: str = "") -> dict:
        with self._cond:
            if wait_s > 0.0 and since_sig and since_sig == self._sig and not self._stop.is_set():
                deadline = time.monotonic() + min(wait_s, 60.0)
                while since_sig == self._sig and not self._stop.is_set():
                    rem = deadline - time.monotonic()
                    if rem <= 0.0:
                        break
                    self._cond.wait(timeout=rem)
            snap = dict(self._snapshot)
            snap["projects"] = [dict(p) for p in self._snapshot.get("projects", [])]
            snap["sig"] = self._sig
            snap["lp"] = True
            now_mono = time.monotonic()
            now_epoch = time.time()
            snap["done_age_s"] = int(max(0.0, now_mono - self._done_ts)) if self._done_ts > 0.0 else 9999
            snap["error_age_s"] = int(max(0.0, now_mono - self._error_ts)) if self._error_ts > 0.0 else 9999
            snap["question_age_s"] = age_s(self._question_since, now_epoch)
            snap["run_age_s"] = age_s(self._run_since, now_epoch)
            return snap

    def _latest_agent_text(self, thread_id: str) -> str:
        """Last finished assistant message of a thread, read-only from statev2.sqlite."""
        if not self.t3_db_path.is_file():
            return ""
        con: sqlite3.Connection | None = None
        try:
            con = sqlite3.connect(f"file:{self.t3_db_path}?mode=ro", uri=True, timeout=0.5)
            row = con.execute(
                """
                SELECT json_extract(payload_json, '$.text')
                FROM orchestration_v2_projection_messages
                WHERE thread_id = ? AND role = 'assistant' AND streaming = 0
                ORDER BY created_at DESC
                LIMIT 1
                """,
                (thread_id,),
            ).fetchone()
            return plain_snippet(row[0]) if row and row[0] else ""
        except Exception as exc:
            sys.stderr.write(f"[osvaldo_mon] inbox snippet warning: {exc}\n")
            sys.stderr.flush()
            return ""
        finally:
            if con is not None:
                try:
                    con.close()
                except Exception:
                    pass

    def get_inbox(self) -> dict:
        """Threads that need the user, most urgent first: questions/approvals (oldest first),
        then failures, then finished-but-unreviewed (newest first)."""
        with self._lock:
            attention = [dict(a) for a in self._attention]
            notes = [dict(n) for n in self._notes]
            sig = self._sig
            source = self._source
        now_epoch = time.time()
        notes = [n for n in notes if now_epoch - n["ts"] < NOTIFY_TTL_S]
        for n in notes:
            attention.append({"id": "notify:" + n["id"], "note": n, "kind": "notify", "since": n["ts"]})

        def sort_key(a: dict) -> tuple:
            since = a.get("since") or now_epoch
            rank = INBOX_RANK.get(a.get("kind", "done"), 2)
            return (rank, since if rank == 0 else -since)

        attention.sort(key=sort_key)
        items = []
        with self._snip_lock:
            for a in attention[:INBOX_MAX_ITEMS]:
                tid = a["id"]
                note = a.get("note")
                if note is not None:
                    items.append(
                        {
                            "id": tid,
                            "key": note["id"],
                            "title": note["title"],
                            "project": note["source"],
                            "kind": "notify",
                            "level": note["level"],
                            "age_s": age_s(note["ts"], now_epoch),
                            "text": note["text"],
                        }
                    )
                    continue
                cached = self._snippets.get(tid)
                if cached and cached[0] == a.get("msg_key"):
                    text = cached[1]
                else:
                    text = self._latest_agent_text(tid)
                    self._snippets[tid] = (a.get("msg_key", ""), text)
                items.append(
                    {
                        "id": tid,
                        "key": self.thread_key(tid),
                        "title": a.get("title", ""),
                        "project": a.get("project", ""),
                        "kind": a.get("kind", "done"),
                        "age_s": age_s(a.get("since"), now_epoch),
                        "text": text,
                    }
                )
            # Forget snippets of threads that left the inbox
            keep = {a["id"] for a in attention}
            for tid in [k for k in self._snippets if k not in keep]:
                del self._snippets[tid]
        return {"count": len(attention), "items": items, "sig": sig, "source": source}

    @staticmethod
    def thread_key(thread_id: str) -> str:
        """Short handle for a thread: T3 thread ids reach ~130 chars, the device keeps 16."""
        return hashlib.sha1(thread_id.encode("utf-8")).hexdigest()[:12]

    def _find_pending(self, handle: str) -> dict:
        """Pending request entry by thread id or thread key."""
        with self._lock:
            pend = self._pending.get(handle)
            if pend is None:
                pend = next((p for tid, p in self._pending.items() if self.thread_key(tid) == handle), None)
            return dict(pend or {})

    def _find_thread(self, handle: str) -> dict:
        """Inbox entry (any kind) by thread id or thread key."""
        with self._lock:
            for a in self._attention:
                if a["id"] == handle or self.thread_key(a["id"]) == handle:
                    return dict(a)
        return {}

    @staticmethod
    def request_key(request_id: str) -> str:
        """Short stable handle for a runtime request (T3 ids are ~400 chars)."""
        return hashlib.sha1(request_id.encode("utf-8")).hexdigest()[:12]

    def _load_request_item(self, request_id: str) -> dict | None:
        """The turn item that carries a request's questions (user_input) or prompt (approval)."""
        if not self.t3_db_path.is_file():
            return None
        con: sqlite3.Connection | None = None
        try:
            con = sqlite3.connect(f"file:{self.t3_db_path}?mode=ro", uri=True, timeout=0.5)
            row = con.execute(
                """
                SELECT ti.payload_json
                FROM orchestration_v2_projection_runtime_requests q
                JOIN orchestration_v2_projection_turn_items ti ON ti.node_id = q.node_id
                WHERE q.runtime_request_id = ?
                  AND ti.type IN ('user_input_request', 'approval_request')
                ORDER BY ti.updated_at DESC
                LIMIT 1
                """,
                (request_id,),
            ).fetchone()
            if not row or not row[0]:
                return None
            data = json.loads(row[0])
            return data if isinstance(data, dict) else None
        except Exception as exc:
            sys.stderr.write(f"[osvaldo_mon] request lookup warning: {exc}\n")
            sys.stderr.flush()
            return None
        finally:
            if con is not None:
                try:
                    con.close()
                except Exception:
                    pass

    @staticmethod
    def _usable_questions(item: dict) -> list[dict] | None:
        qs = item.get("questions")
        if not isinstance(qs, list) or not (1 <= len(qs) <= REQUEST_MAX_QUESTIONS):
            return None
        out = []
        for q in qs:
            if not isinstance(q, dict) or not q.get("id"):
                return None
            opts = [o for o in (q.get("options") or []) if isinstance(o, dict) and o.get("label")]
            if not (1 <= len(opts) <= REQUEST_MAX_OPTIONS):
                return None  # free-text answers need the keyboard in T3
            out.append({"id": str(q["id"]), "q": q, "options": opts})
        return out

    def get_request(self, handle: str) -> tuple[int, dict]:
        pend = self._find_pending(handle)
        if not pend:
            return 404, {"ok": False, "error": "no pending request"}
        thread_id = pend["id"]
        request_id = pend["request_id"]
        item = self._load_request_item(request_id) or {}
        kind = pend.get("kind", "question")
        out: dict = {
            "ok": True,
            "key": self.thread_key(thread_id),
            "req_key": self.request_key(request_id),
            "kind": kind,
            "title": pend.get("title", ""),
            "answerable": False,
            "prompt": "",
            "questions": [],
        }
        out["voice"] = self._voice_question(pend, item) is not None
        if kind == "question" and not pend.get("user_only"):
            usable = self._usable_questions(item)
            if usable:
                out["answerable"] = True
                for uq in usable:
                    q = uq["q"]
                    out["questions"].append(
                        {
                            "header": ascii_clean(q.get("header"), 24),
                            "question": ascii_clean(q.get("question") or q.get("id"), 200),
                            "multi": bool(q.get("multiSelect")),
                            "options": [
                                {"label": ascii_clean(o.get("label"), 40), "desc": ascii_clean(o.get("description"), 70)}
                                for o in uq["options"]
                            ],
                        }
                    )
        elif kind == "approval":
            out["prompt"] = ascii_clean(item.get("prompt") or item.get("title") or "", 240)
            out["answerable"] = pend.get("raw_kind") in APPROVAL_KINDS
        return 200, out

    @staticmethod
    def _voice_question(pend: dict, item: dict) -> dict | None:
        """The question a dictated answer goes to: questions with exactly one question
        (a custom text answer, like T3's "Other")."""
        if pend.get("kind") != "question" or pend.get("user_only"):
            return None
        qs = item.get("questions")
        if not isinstance(qs, list) or len(qs) != 1 or not isinstance(qs[0], dict) or not qs[0].get("id"):
            return None
        return qs[0]

    def voice_transcribe(self, pcm16: bytes, language: str, upload_s: float = 0.0) -> tuple[int, dict]:
        if self.t3_api is None or not self.t3_api.configured():
            return 503, {"ok": False, "error": "T3 API not configured"}
        if len(pcm16) < VOICE_SAMPLE_RATE // 5 * 2:   # < 0.2 s
            return 200, {"ok": True, "voice_id": "", "text": ""}
        t0 = time.monotonic()
        try:
            text = self.t3_api.transcribe(pcm16, language)
            sys.stdout.write(
                f"[osvaldo_mon] dictation {len(pcm16) / 2 / VOICE_SAMPLE_RATE:.1f} s audio: "
                f"upload {upload_s:.1f} s, transcribe {time.monotonic() - t0:.1f} s, {len(text)} chars\n"
            )
            sys.stdout.flush()
        except T3ApiError as exc:
            sys.stderr.write(f"[osvaldo_mon] transcribe failed: {exc}\n")
            sys.stderr.flush()
            busy = "speech_busy" in str(exc)
            return 502, {"ok": False, "error": "T3 ocupado, reintenta" if busy else "No se pudo transcribir"}
        if not text:
            return 200, {"ok": True, "voice_id": "", "text": ""}
        voice_id = uuid.uuid4().hex[:12]
        now = time.monotonic()
        with self._voice_lock:
            for vid in [v for v, e in self._voices.items() if now - e["ts"] > VOICE_TTL_S]:
                del self._voices[vid]
            while len(self._voices) >= VOICE_KEEP:
                del self._voices[min(self._voices, key=lambda v: self._voices[v]["ts"])]
            self._voices[voice_id] = {"text": text, "ts": now}
        return 200, {"ok": True, "voice_id": voice_id, "text": ascii_clean(text, VOICE_TEXT_MAX)}

    def _project_root(self, project_id: str) -> str:
        """Workspace folder of a T3 project (read-only from statev2.sqlite; "" if unknown)."""
        if not project_id or not self.t3_db_path.is_file():
            return ""
        con: sqlite3.Connection | None = None
        try:
            con = sqlite3.connect(f"file:{self.t3_db_path}?mode=ro", uri=True, timeout=0.5)
            row = con.execute(
                "SELECT workspace_root FROM projection_projects "
                "WHERE project_id = ? AND deleted_at IS NULL AND archived_at IS NULL",
                (project_id,),
            ).fetchone()
            return str(row[0]) if row and row[0] else ""
        except Exception as exc:
            sys.stderr.write(f"[osvaldo_mon] project root lookup failed: {exc}\n")
            sys.stderr.flush()
            return ""
        finally:
            if con is not None:
                try:
                    con.close()
                except Exception:
                    pass

    @staticmethod
    def _git(root: str, *args: str) -> str | None:
        try:
            out = subprocess.run(
                ["git", "-C", root, *args], capture_output=True, text=True, timeout=GIT_TIMEOUT_S, check=False
            )
        except (OSError, subprocess.SubprocessError):
            return None
        return out.stdout.strip() if out.returncode == 0 else None

    @classmethod
    def worktree_base(cls, root: str) -> str | None:
        """Local default branch to base a new thread's worktree on (None: not a git repo).
        origin/HEAD names it when there is a remote; else main, master or the folder's branch."""
        if not root or cls._git(root, "rev-parse", "--is-inside-work-tree") != "true":
            return None
        candidates = []
        origin_head = cls._git(root, "symbolic-ref", "--quiet", "--short", "refs/remotes/origin/HEAD")
        if origin_head and "/" in origin_head:
            candidates.append(origin_head.split("/", 1)[1])
        candidates += ["main", "master"]
        for name in candidates:
            if cls._git(root, "show-ref", "--verify", "--quiet", f"refs/heads/{name}") is not None:
                return name
        head = cls._git(root, "rev-parse", "--abbrev-ref", "HEAD")
        return head if head and head != "HEAD" else None

    def start_thread(self, project_id: str, text: str) -> tuple[int, dict]:
        """New T3 thread in a fresh worktree of the project's default branch (T3 picks the
        branch name and the project's default model; the title is generated from the text)."""
        with self._lock:
            known = any(p.get("id") == project_id for p in self._snapshot.get("projects", []))
        if not known:
            return 404, {"ok": False, "error": "proyecto desconocido"}
        root = self._project_root(project_id)
        if not root:
            return 404, {"ok": False, "error": "proyecto sin carpeta"}
        base = self.worktree_base(root)
        cmd = [self.t3_cli, "thread", "start", project_id, "-", "--generate-title", "--json"]
        if base:
            cmd += ["--worktree", base]
        try:
            out = subprocess.run(
                cmd, input=text, capture_output=True, text=True, timeout=NEW_THREAD_TIMEOUT_S, check=False
            )
        except subprocess.TimeoutExpired:
            sys.stderr.write(f"[osvaldo_mon] t3 thread start timed out for project {project_id}\n")
            sys.stderr.flush()
            return 504, {"ok": False, "error": "T3 tardo demasiado"}
        except OSError as exc:
            sys.stderr.write(f"[osvaldo_mon] t3 CLI unavailable ({self.t3_cli}): {exc}\n")
            sys.stderr.flush()
            return 503, {"ok": False, "error": "no encuentro la CLI de T3"}
        if out.returncode != 0:
            err = (out.stderr or out.stdout or "").strip().splitlines()
            sys.stderr.write(f"[osvaldo_mon] t3 thread start failed ({out.returncode}): {out.stderr.strip()}\n")
            sys.stderr.flush()
            return 502, {"ok": False, "error": ascii_clean(err[-1] if err else "T3 no pudo crearlo", 44)}
        thread_id = ""
        try:
            obj = json.loads(out.stdout)
            if isinstance(obj, dict):
                thread_id = str(obj.get("threadId") or obj.get("id") or (obj.get("thread") or {}).get("id") or "")
        except ValueError:
            thread_id = out.stdout.strip().splitlines()[-1] if out.stdout.strip() else ""
        sys.stdout.write(
            f"[osvaldo_mon] new thread {thread_id or '?'} in {project_id} "
            f"({'worktree from ' + base if base else 'project folder'}) dictated on the device\n"
        )
        sys.stdout.flush()
        return 200, {"ok": True, "thread_id": thread_id, "worktree": base or ""}

    def voice_send(self, handle: str, voice_id: str, target: str, req_key: str = "",
                   project_id: str = "") -> tuple[int, dict]:
        """Sends a reviewed transcript: as the answer of the thread's pending question
        (target "answer"), as a new user message to the thread (target "message"), or as
        the first message of a new thread in project_id (target "new")."""
        if target != "new" and (self.t3_api is None or not self.t3_api.configured()):
            return 503, {"ok": False, "error": "T3 API not configured"}
        with self._voice_lock:
            entry = self._voices.get(voice_id)
            text = entry["text"] if entry and time.monotonic() - entry["ts"] <= VOICE_TTL_S else ""
        if not text:
            return 410, {"ok": False, "error": "el dictado expiro"}

        if target == "new":
            code, obj = self.start_thread(project_id, text)
            if code == 200:
                with self._voice_lock:
                    self._voices.pop(voice_id, None)
                threading.Thread(target=lambda: self._poll_once(force=True), daemon=True).start()
            return code, obj

        if target == "answer":
            pend = self._find_pending(handle)
            if not pend:
                return 404, {"ok": False, "error": "no pending request"}
            if req_key != self.request_key(pend["request_id"]):
                return 409, {"ok": False, "error": "the request changed"}
            q = self._voice_question(pend, self._load_request_item(pend["request_id"]) or {})
            if q is None:
                return 422, {"ok": False, "error": "answer it in T3 Code"}
            thread_id = pend["id"]
            command = {
                "type": "runtime-request.respond",
                "threadId": thread_id,
                "requestId": pend["request_id"],
                "answers": {str(q["id"]): text},
            }
        elif target == "message":
            th = self._find_thread(handle)
            if not th:
                return 404, {"ok": False, "error": "thread not in the inbox"}
            thread_id = th["id"]
            command = {
                "type": "message.dispatch",
                "threadId": thread_id,
                "messageId": f"message:buddyos:{uuid.uuid4()}",
                "text": text,
                "attachments": [],
                "dispatchMode": {"type": "queue_after_active"},
                "createdBy": "user",
                "creationSource": "mobile",
            }
        else:
            return 400, {"ok": False, "error": "target must be answer, message or new"}

        try:
            self.t3_api.dispatch(command)
        except T3ApiError as exc:
            sys.stderr.write(f"[osvaldo_mon] voice {target} failed for {thread_id}: {exc}\n")
            sys.stderr.flush()
            return 502, {"ok": False, "error": ascii_clean(str(exc), 80)}
        with self._voice_lock:
            self._voices.pop(voice_id, None)
        sys.stdout.write(f"[osvaldo_mon] dictated {target} sent to thread {thread_id} from the device\n")
        sys.stdout.flush()
        threading.Thread(target=lambda: self._poll_once(force=True), daemon=True).start()
        return 200, {"ok": True}

    def respond(self, handle: str, req_key: str, answers: object = None, decision: object = None) -> tuple[int, dict]:
        if self.t3_api is None or not self.t3_api.configured():
            return 503, {"ok": False, "error": "T3 API not configured"}
        pend = self._find_pending(handle)
        if not pend:
            return 404, {"ok": False, "error": "no pending request"}
        thread_id = pend["id"]
        request_id = pend["request_id"]
        if req_key != self.request_key(request_id):
            return 409, {"ok": False, "error": "the request changed"}

        command: dict = {"type": "runtime-request.respond", "threadId": thread_id, "requestId": request_id}
        kind = pend.get("kind")
        if kind == "question":
            usable = self._usable_questions(self._load_request_item(request_id) or {})
            if not usable or pend.get("user_only"):
                return 422, {"ok": False, "error": "answer it in T3 Code"}
            if not isinstance(answers, list) or len(answers) != len(usable):
                return 400, {"ok": False, "error": "one answer per question"}
            mapped: dict = {}
            for uq, picks in zip(usable, answers):
                if not isinstance(picks, list) or not picks or not all(isinstance(i, int) for i in picks):
                    return 400, {"ok": False, "error": "answers are lists of option indexes"}
                if any(i < 0 or i >= len(uq["options"]) for i in picks) or len(set(picks)) != len(picks):
                    return 400, {"ok": False, "error": "option index out of range"}
                labels = [str(uq["options"][i]["label"]) for i in picks]
                if uq["q"].get("multiSelect"):
                    mapped[uq["id"]] = labels
                elif len(labels) == 1:
                    mapped[uq["id"]] = labels[0]
                else:
                    return 400, {"ok": False, "error": "single-choice question"}
            command["answers"] = mapped
        elif kind == "approval":
            if pend.get("raw_kind") not in APPROVAL_KINDS:
                return 422, {"ok": False, "error": "answer it in T3 Code"}
            if decision not in APPROVAL_DECISIONS:
                return 400, {"ok": False, "error": "decision must be accept or decline"}
            command["decision"] = decision
        else:
            return 422, {"ok": False, "error": "answer it in T3 Code"}

        try:
            self.t3_api.dispatch(command)
        except T3ApiError as exc:
            sys.stderr.write(f"[osvaldo_mon] respond failed for {thread_id}: {exc}\n")
            sys.stderr.flush()
            return 502, {"ok": False, "error": ascii_clean(str(exc), 80)}
        sys.stdout.write(f"[osvaldo_mon] answered {kind} on thread {thread_id} from the device\n")
        sys.stdout.flush()
        threading.Thread(target=lambda: self._poll_once(force=True), daemon=True).start()
        return 200, {"ok": True}

    def _read_cpu_ram(self) -> tuple[int, int]:
        cpu_pct = self._cpu_pct
        try:
            with open("/proc/stat", "r", encoding="utf-8") as f:
                line = f.readline()
            parts = line.split()
            if parts and parts[0] == "cpu":
                vals = [int(x) for x in parts[1:]]
                idle = vals[3] + (vals[4] if len(vals) > 4 else 0)
                total = sum(vals)
                if self._prev_cpu is not None:
                    d_total = total - self._prev_cpu[0]
                    d_idle = idle - self._prev_cpu[1]
                    if d_total > 0:
                        busy = max(0, d_total - d_idle)
                        cpu_pct = int(round((busy * 100.0) / d_total))
                self._prev_cpu = (total, idle)
        except Exception:
            pass

        ram_pct = self._ram_pct
        try:
            mem_total = 0
            mem_avail = 0
            with open("/proc/meminfo", "r", encoding="utf-8") as f:
                for line in f:
                    if line.startswith("MemTotal:"):
                        mem_total = int(line.split()[1])
                    elif line.startswith("MemAvailable:"):
                        mem_avail = int(line.split()[1])
                    if mem_total and mem_avail:
                        break
            if mem_total > 0:
                used = max(0, mem_total - mem_avail)
                ram_pct = int(round((used * 100.0) / mem_total))
        except Exception:
            pass

        self._cpu_pct = max(0, min(100, cpu_pct))
        self._ram_pct = max(0, min(100, ram_pct))
        return self._cpu_pct, self._ram_pct

    def _project_allowed(self, project_id: str, all_projects: bool, enabled_ids: set[str]) -> bool:
        if all_projects:
            return True
        return project_id in enabled_ids

    @staticmethod
    def _empty_collected(source: str) -> dict:
        return {
            "source": source,
            "projects": [],
            "running": {},           # thread_id -> title
            "waiting": {},           # thread_id -> title
            "active_title": "",
            "waiting_title": "",
            "waiting_kind": "",
            "question_since": None,
            "run_since": None,
            "completed_now": [],     # (thread_id, title, run seconds)
            "failed_now": [],        # (thread_id, title, failure class)
            "inbox": 0,
            "inbox_title": "",
            # Threads that need the user: {id, title, project, kind, since, msg_key}
            "attention": [],
        }

    def _db_changed(self) -> bool:
        """Cheap change trigger: SQLite data_version moves when another connection commits."""
        if not self.t3_db_path.is_file():
            return True
        try:
            if self._dv_con is None:
                self._dv_con = sqlite3.connect(
                    f"file:{self.t3_db_path}?mode=ro", uri=True, timeout=0.5, check_same_thread=False
                )
                self._dv_last = None
            dv = int(self._dv_con.execute("PRAGMA data_version").fetchone()[0])
        except Exception:
            if self._dv_con is not None:
                try:
                    self._dv_con.close()
                except Exception:
                    pass
            self._dv_con = None
            return True
        changed = dv != self._dv_last
        self._dv_last = dv
        return changed

    def _collect_api(self, all_projects: bool, enabled_ids: set[str], *, force: bool) -> dict | None:
        """Returns collected state from T3's HTTP API, the cached result if nothing changed,
        or None if the API is unavailable (caller falls back to SQLite)."""
        api = self.t3_api
        if api is None or not api.configured():
            self._api_error = "no token" if api is not None else ""
            return None
        now_mono = time.monotonic()
        if now_mono < self._api_retry_at:
            return None
        changed = self._db_changed()
        if (
            not force
            and self._api_cache is not None
            and not changed
            and (now_mono - self._api_last_fetch) < T3_API_REFRESH_S
        ):
            return self._api_cache

        try:
            shell = api.fetch_shell()
        except T3ApiError as exc:
            msg = str(exc)
            if msg != self._api_error:
                sys.stderr.write(f"[osvaldo_mon] T3 API unavailable, using SQLite for {int(T3_API_RETRY_S)} s: {msg}\n")
                sys.stderr.flush()
            self._api_error = msg
            self._api_retry_at = now_mono + T3_API_RETRY_S
            self._api_cache = None
            return None
        if self._api_error:
            sys.stderr.write("[osvaldo_mon] T3 API reachable again\n")
            sys.stderr.flush()
        self._api_error = ""
        self._api_last_fetch = now_mono

        out = self._empty_collected("api")
        now_epoch = time.time()
        primed = self._api_primed_epoch is not None

        projects = [
            p for p in shell.get("projects", [])
            if isinstance(p, dict) and p.get("id") and not p.get("archivedAt") and not p.get("deletedAt")
        ]
        projects.sort(key=lambda p: parse_iso_epoch(p.get("updatedAt")) or 0.0, reverse=True)
        proj_titles = {str(p["id"]): ascii_clean(p.get("title") or "", 20) for p in projects}
        for p in projects[:MAX_PROJECTS_RETURNED]:
            pid_s = str(p["id"])
            out["projects"].append(
                {
                    "id": pid_s,
                    "title": ascii_clean(p.get("title") or pid_s, 22) or "Project",
                    "enabled": True if all_projects else (pid_s in enabled_ids),
                }
            )

        threads = [t for t in shell.get("threads", []) if isinstance(t, dict) and t.get("id")]
        # Newest activity first so the reported titles are the most recent ones
        threads.sort(
            key=lambda t: parse_iso_epoch(t.get("latestRunRequestedAt") or t.get("updatedAt")) or 0.0,
            reverse=True,
        )
        inbox_best = -1.0
        for t in threads:
            if t.get("archivedAt") or t.get("deletedAt"):
                continue
            lineage = t.get("lineage") or {}
            if lineage.get("relationshipToParent") == "subagent":
                continue  # internal work of another thread: no counts, no chimes
            tid = str(t["id"])
            status = str(t.get("status") or "")
            active = status in T3_ACTIVE_STATES
            completed_at = t.get("latestRunCompletedAt")
            ended = bool(completed_at) and not active and status in T3_ENDED_STATES
            run_ended_now = False
            if ended:
                # Run end detection keyed on (latest run, completion time): catches runs shorter
                # than the poll interval. Tracked for every project so enabling one later does
                # not replay old completions.
                key = (t.get("latestRunId"), completed_at)
                prev = self._api_run_keys.get(tid)
                self._api_run_keys[tid] = key
                run_ended_now = (
                    primed
                    and prev != key
                    and (parse_iso_epoch(completed_at) or 0.0) >= (self._api_primed_epoch or 0.0) - 5.0
                )
            if not self._project_allowed(str(t.get("projectId") or ""), all_projects, enabled_ids):
                continue
            title = ascii_clean(t.get("title"), 30) or "Thread"

            req = t.get("pendingRuntimeRequest")
            req_kind = T3_REQUEST_KINDS.get(str(req.get("kind"))) if isinstance(req, dict) else None
            # Non-blocking questions only need the user once the run stops working past them
            needs_user = bool(req_kind) and (req.get("blocking") is not False or not active)

            project_title = proj_titles.get(str(t.get("projectId") or ""), "")
            if needs_user:
                out["waiting"][tid] = title
                if not out["waiting_title"]:
                    out["waiting_title"] = title
                    out["waiting_kind"] = req_kind
                out["question_since"] = _min_epoch(out["question_since"], req.get("createdAt"))
                out["attention"].append(
                    {
                        "id": tid,
                        "title": title,
                        "project": project_title,
                        "kind": req_kind,
                        "since": parse_iso_epoch(req.get("createdAt")),
                        "msg_key": str(t.get("updatedAt") or ""),
                        "request_id": str(req.get("id") or ""),
                        "raw_kind": str(req.get("kind") or ""),
                        "user_only": bool(req.get("userOnly")),
                    }
                )
            elif active:
                out["running"][tid] = title
                if not out["active_title"]:
                    out["active_title"] = title
                out["run_since"] = _min_epoch(
                    out["run_since"],
                    t.get("activityRunStartedAt") or t.get("latestRunStartedAt") or t.get("latestRunRequestedAt"),
                )

            if ended:
                completed_epoch = parse_iso_epoch(completed_at) or 0.0
                if run_ended_now:
                    if status == "completed":
                        t0 = parse_iso_epoch(t.get("latestRunStartedAt") or t.get("latestRunRequestedAt"))
                        run_s = int(max(0.0, completed_epoch - t0)) if t0 is not None else 0
                        out["completed_now"].append((tid, title, run_s))
                    else:
                        out["failed_now"].append((tid, title, str(t.get("lastErrorClass") or status)))

                # Inbox: finished threads the user has not looked at (T3 "unsettled"), not snoozed
                snoozed_until = parse_iso_epoch(t.get("snoozedUntil"))
                snoozed = snoozed_until is not None and snoozed_until > now_epoch
                if not t.get("settledAt") and not snoozed and not needs_user:
                    out["inbox"] += 1
                    if completed_epoch > inbox_best:
                        inbox_best = completed_epoch
                        out["inbox_title"] = title
                    out["attention"].append(
                        {
                            "id": tid,
                            "title": title,
                            "project": project_title,
                            "kind": "done" if status == "completed" else "error",
                            "since": completed_epoch or None,
                            "msg_key": str(t.get("updatedAt") or completed_at),
                        }
                    )

        if not primed:
            self._api_primed_epoch = now_epoch
        self._api_cache = out
        return out

    def _collect_sqlite(self, all_projects: bool, enabled_ids: set[str], *, detect_ended: bool) -> dict:
        out = self._empty_collected("sqlite")
        out["inbox"] = None  # not derivable from SQLite without T3's settle rules

        if not self.t3_db_path.is_file():
            return out
        con: sqlite3.Connection | None = None
        try:
            uri = f"file:{self.t3_db_path}?mode=ro"
            con = sqlite3.connect(uri, uri=True, timeout=0.5)
            con.execute("PRAGMA query_only = ON")

            # 1. Projects list (newest updated first)
            proj_rows = con.execute(
                """
                SELECT project_id, title
                FROM projection_projects
                WHERE deleted_at IS NULL AND archived_at IS NULL
                ORDER BY COALESCE(updated_at, created_at) DESC
                LIMIT ?
                """,
                (MAX_PROJECTS_RETURNED,),
            ).fetchall()
            proj_titles = {
                str(pid): ascii_clean(title or "", 20)
                for pid, title in con.execute(
                    "SELECT project_id, title FROM projection_projects WHERE deleted_at IS NULL"
                ).fetchall()
            }
            for pid, title in proj_rows:
                pid_s = str(pid)
                out["projects"].append(
                    {
                        "id": pid_s,
                        "title": ascii_clean(title or pid_s, 22) or "Project",
                        "enabled": True if all_projects else (pid_s in enabled_ids),
                    }
                )

            not_subagent = (
                "COALESCE(json_extract(t.payload_json, '$.lineage.relationshipToParent'), '') != 'subagent'"
            )

            # 2. Pending user questions & approval requests (highest priority!)
            kinds = ",".join(f"'{k}'" for k in T3_REQUEST_KINDS)
            req_rows = con.execute(
                f"""
                SELECT q.thread_id, t.project_id, t.title, q.created_at, q.kind, q.runtime_request_id
                FROM orchestration_v2_projection_runtime_requests q
                JOIN orchestration_v2_projection_threads t ON t.thread_id = q.thread_id
                WHERE t.deleted_at IS NULL
                  AND t.archived_at IS NULL
                  AND q.resolved_at IS NULL
                  AND COALESCE(q.status, 'pending') = 'pending'
                  AND q.kind IN ({kinds})
                  AND {not_subagent}
                ORDER BY q.created_at DESC
                LIMIT 24
                """
            ).fetchall()
            for tid, pid, title, created, kind, request_id in req_rows:
                if not self._project_allowed(str(pid), all_projects, enabled_ids):
                    continue
                out["question_since"] = _min_epoch(out["question_since"], created)
                clean_t = ascii_clean(title, 30) or "Thread"
                if str(tid) not in out["waiting"]:
                    out["attention"].append(
                        {
                            "id": str(tid),
                            "title": clean_t,
                            "project": proj_titles.get(str(pid), ""),
                            "kind": T3_REQUEST_KINDS.get(str(kind), "question"),
                            "since": parse_iso_epoch(created),
                            "msg_key": str(created),
                            "request_id": str(request_id or ""),
                            "raw_kind": str(kind or ""),
                            "user_only": False,
                        }
                    )
                out["waiting"][str(tid)] = clean_t
                if not out["waiting_title"]:
                    out["waiting_title"] = clean_t
                    out["waiting_kind"] = T3_REQUEST_KINDS.get(str(kind), "question")

            # 3. Active runs (running / preparing / starting / queued / waiting)
            run_rows = con.execute(
                f"""
                SELECT r.thread_id, t.project_id, t.title, r.status, r.requested_at
                FROM orchestration_v2_projection_runs r
                JOIN orchestration_v2_projection_threads t ON t.thread_id = r.thread_id
                WHERE t.deleted_at IS NULL
                  AND t.archived_at IS NULL
                  AND r.status IN ('running', 'starting', 'preparing', 'queued', 'waiting')
                  AND {not_subagent}
                ORDER BY r.requested_at DESC
                LIMIT 32
                """
            ).fetchall()
            for tid, pid, title, status, req_at in run_rows:
                if not self._project_allowed(str(pid), all_projects, enabled_ids):
                    continue
                tid_s = str(tid)
                clean_t = ascii_clean(title, 30) or "Thread"
                if status == "waiting":
                    out["waiting"][tid_s] = clean_t
                    if not out["waiting_title"]:
                        out["waiting_title"] = clean_t
                        out["waiting_kind"] = "question"
                    out["question_since"] = _min_epoch(out["question_since"], req_at)
                elif tid_s not in out["waiting"]:
                    out["run_since"] = _min_epoch(out["run_since"], req_at)
                    out["running"][tid_s] = clean_t
                    if not out["active_title"]:
                        out["active_title"] = clean_t

            # 4. Detect threads that just ended (running -> completed / failed / interrupted)
            if detect_ended and self._prev_running:
                ended_ids = [
                    tid for tid in self._prev_running if tid not in out["running"] and tid not in out["waiting"]
                ]
                for tid in ended_ids:
                    row = con.execute(
                        """
                        SELECT status, requested_at, completed_at
                        FROM orchestration_v2_projection_runs
                        WHERE thread_id = ?
                        ORDER BY ordinal DESC
                        LIMIT 1
                        """,
                        (tid,),
                    ).fetchone()
                    if not row:
                        continue
                    if row[0] == "completed":
                        t0 = parse_iso_epoch(row[1])
                        t1 = parse_iso_epoch(row[2])
                        run_s = int(max(0.0, t1 - t0)) if (t0 is not None and t1 is not None) else 0
                        out["completed_now"].append((tid, self._prev_running[tid], run_s))
                    elif row[0] in RUN_ERROR_STATES:
                        out["failed_now"].append((tid, self._prev_running[tid], str(row[0])))
        except Exception as exc:
            sys.stderr.write(f"[osvaldo_mon] sqlite poll warning: {exc}\n")
            sys.stderr.flush()
        finally:
            if con is not None:
                try:
                    con.close()
                except Exception:
                    pass
        return out

    def _poll_once(self, *, force: bool = False) -> None:
        # Called from the monitor thread and from HTTP handlers (set_scope): serialize
        with self._poll_lock:
            self._poll_once_locked(force=force)

    def _poll_once_locked(self, *, force: bool) -> None:
        cpu_pct, ram_pct = self._read_cpu_ram()
        with self._lock:
            all_projects = self._all_projects
            enabled_ids = set(self._enabled_ids)
            prev_source = self._source

        got = self._collect_api(all_projects, enabled_ids, force=force)
        if got is None:
            # Only diff against the previous poll when it also came from SQLite
            got = self._collect_sqlite(all_projects, enabled_ids, detect_ended=(prev_source == "sqlite"))
            self._api_run_keys.clear()
            self._api_primed_epoch = None
        else:
            # The cached copy must not replay one-shot events on later (unchanged) polls
            self._api_cache = dict(got, completed_now=[], failed_now=[])

        running_threads: dict[str, str] = got["running"]
        waiting_threads: dict[str, str] = got["waiting"]
        completed_now = got["completed_now"]
        failed_now = got["failed_now"]
        source = got["source"]

        now_mono = time.monotonic()
        with self._cond:
            if self._initialized and prev_source == source:
                new_waiting = [tid for tid in waiting_threads if tid not in self._prev_waiting]
                # One event per poll, by priority: question > error > done
                if new_waiting:
                    self._event_seq += 1
                    self._last_event = "question"
                elif failed_now:
                    self._event_seq += 1
                    self._last_event = "error"
                    self._error_title = failed_now[0][1]
                    self._error_kind = failed_now[0][2]
                    self._error_ts = now_mono
                elif completed_now:
                    self._event_seq += 1
                    self._last_event = "done"
                    self._done_title = completed_now[0][1]
                    self._done_run_s = completed_now[0][2]
                    self._done_ts = now_mono

            self._source = source
            self._prev_running = dict(running_threads)
            self._prev_waiting = set(waiting_threads.keys())
            self._question_since = got["question_since"]
            self._run_since = got["run_since"]
            self._attention = list(got["attention"])
            self._pending = {a["id"]: dict(a) for a in got["attention"] if a.get("request_id")}
            self._initialized = True
            now_epoch = time.time()

            self._snapshot = {
                "host": self.hostname,
                "cpu_pct": cpu_pct,
                "ram_pct": ram_pct,
                "running": len(running_threads),
                "waiting": len(waiting_threads),
                "active_title": got["active_title"],
                "waiting_title": got["waiting_title"],
                "waiting_kind": got["waiting_kind"],
                "done_title": self._done_title,
                "done_age_s": int(max(0.0, now_mono - self._done_ts)) if self._done_ts > 0.0 else 9999,
                "done_run_s": self._done_run_s,
                "error_title": self._error_title,
                "error_kind": self._error_kind,
                "error_age_s": int(max(0.0, now_mono - self._error_ts)) if self._error_ts > 0.0 else 9999,
                "question_age_s": age_s(got["question_since"], now_epoch),
                "run_age_s": age_s(got["run_since"], now_epoch),
                "inbox": got["inbox"] if got["inbox"] is not None else -1,
                "inbox_title": got["inbox_title"],
                "source": source,
                "event_seq": self._event_seq,
                "last_event": self._last_event,
                "all_projects": all_projects,
                "projects": got["projects"],
            }
            self._expire_notes_locked(now_epoch)
            self._snapshot.update(self._notify_fields_locked())
            self._inbox_n = got["inbox"] if got["inbox"] is not None else -1
            self._update_sig_locked()

    def _run(self) -> None:
        while not self._stop.wait(POLL_INTERVAL_S):
            self._poll_once()
        if self._dv_con is not None:
            try:
                self._dv_con.close()
            except Exception:
                pass


def render_status_html(
    manifest: dict | None,
    base_url: str,
    bin_exists: bool,
    status: dict,
    *,
    web_url: str | None = None,
) -> bytes:
    esc_base = html.escape(base_url, quote=True)
    esc_web = html.escape(web_url or base_url, quote=True)
    if manifest is None:
        status_badge = '<span class="badge idle">NO FIRMWARE PUBLISHED</span>'
        body_card = f"""
        <div class="card">
          <p>No firmware image has been published yet.</p>
          <p class="muted">Publish a build from a developer machine:</p>
          <pre>./scripts/idf.sh publish-ota "release notes"</pre>
        </div>
        """
    else:
        version = html.escape(str(manifest.get("version", "")))
        build_id = html.escape(str(manifest.get("build_id", "")))
        raw_size = manifest.get("size", 0)
        size_str = html.escape(format_size(raw_size)) if isinstance(raw_size, int) else html.escape(str(raw_size))
        sha = html.escape(str(manifest.get("sha256", "")))
        notes = html.escape(str(manifest.get("notes", "")))
        status_badge = '<span class="badge ok">READY</span>' if bin_exists else '<span class="badge warn">MISSING BIN</span>'
        body_card = f"""
        <div class="card">
          <h2>OTA Firmware</h2>
          <dl class="meta">
            <dt>Version</dt><dd>v{version} ({build_id})</dd>
            <dt>Size</dt><dd>{size_str}</dd>
            <dt>SHA256</dt><dd class="mono">{sha}</dd>
            <dt>Notes</dt><dd>{notes}</dd>
          </dl>
        </div>
        """

    t3_card = f"""
    <div class="card">
      <h2>Osvaldo T3 Code Monitor</h2>
      <dl class="meta">
        <dt>Host</dt><dd>{html.escape(str(status.get("host", "osvaldo")))}</dd>
        <dt>CPU / RAM</dt><dd class="mono">{status.get("cpu_pct", 0)}% / {status.get("ram_pct", 0)}%</dd>
        <dt>Threads</dt><dd>running={status.get("running", 0)}, waiting={status.get("waiting", 0)}</dd>
        <dt>Active</dt><dd>{html.escape(str(status.get("active_title") or "--"))}</dd>
        <dt>Question</dt><dd>{html.escape(str(status.get("waiting_title") or "--"))}</dd>
        <dt>Last error</dt><dd>{html.escape(str(status.get("error_title") or "--"))}{(" (" + html.escape(str(status.get("error_kind"))) + ")") if status.get("error_kind") else ""}</dd>
        <dt>Inbox</dt><dd>{status.get("inbox") if (status.get("inbox", -1) or 0) >= 0 else "--"}{(" · " + html.escape(str(status.get("inbox_title")))) if status.get("inbox_title") else ""}</dd>
        <dt>Source</dt><dd>{"T3 API" if status.get("source") == "api" else ("SQLite (fallback)" if status.get("source") == "sqlite" else "--")}</dd>
        <dt>Scope</dt><dd>{"All projects" if status.get("all_projects", True) else "Custom"} ({len(status.get("projects", []))} known)</dd>
      </dl>
    </div>
    """

    battery_card = """
    <div class="card">
      <h2>Minivaldo Battery</h2>
      <p style="margin:0">History, drain rate and consumption by state:
        <a href="/battery" style="color:var(--ok)">/battery</a> ·
        <a href="/api/battery.csv" style="color:var(--muted)">CSV</a></p>
    </div>
    """

    footer_base = (
        f'<span>Web: <code class="mono">{esc_web}</code> · Device OTA: <code class="mono">{esc_base}</code></span>'
        if web_url and web_url != base_url
        else f'<span>Base: <code class="mono">{esc_base}</code></span>'
    )

    page = f"""<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width,initial-scale=1">
  <title>BuddyOS Companion (osvaldo)</title>
  <style>
    :root {{ --bg:#000; --card:#141311; --border:#2e2b25; --fg:#f4f0e6; --muted:#8e897f; --ok:#98c7b3; --warn:#e09668; }}
    body {{ margin:0; background:var(--bg); color:var(--fg); font-family:system-ui,-apple-system,sans-serif; }}
    main {{ max-width:680px; margin:28px auto; padding:0 16px; }}
    header {{ display:flex; justify-content:space-between; align-items:center; gap:12px; margin-bottom:16px; }}
    h1 {{ margin:0; font-size:1.35rem; }}
    h2 {{ margin:0 0 10px; font-size:.92rem; text-transform:uppercase; letter-spacing:.06em; color:var(--muted); }}
    .badge {{ font-size:.75rem; font-weight:700; padding:4px 10px; border-radius:999px; }}
    .badge.ok {{ background:#1d2e27; color:var(--ok); }}
    .badge.warn,.badge.idle {{ background:#2b211a; color:var(--warn); }}
    .card {{ background:var(--card); border:1px solid var(--border); border-radius:14px; padding:16px; margin-bottom:14px; }}
    .meta {{ display:grid; grid-template-columns:120px 1fr; gap:6px 12px; margin:0; font-size:.9rem; }}
    dt {{ color:var(--muted); }}
    dd {{ margin:0; word-break:break-word; }}
    .mono {{ font-family:ui-monospace,SFMono-Regular,Menlo,monospace; font-size:.85rem; }}
    pre {{ background:#0d0c0b; border:1px solid var(--border); padding:10px; border-radius:8px; overflow-x:auto; }}
    footer {{ color:var(--muted); font-size:.8rem; display:flex; justify-content:space-between; flex-wrap:wrap; gap:8px; }}
  </style>
</head>
<body>
  <main>
    <header><h1>BuddyOS Companion</h1>{status_badge}</header>
    {t3_card}
    {battery_card}
    {body_card}
    <footer>
      {footer_base}
      <span><code class="mono">GET /api/status</code> · <code class="mono">POST /api/scope</code> · <code class="mono">GET /manifest.json</code></span>
    </footer>
  </main>
</body>
</html>
"""
    return page.encode("utf-8")


BATTERY_PAGE = r"""<!doctype html>
<html lang="es">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Minivaldo Battery</title>
<style>
  :root {
    color-scheme: light;
    --bg:#f6f5f2; --card:#ffffff; --border:#e3e0d8; --fg:#191919; --muted:#666666; --grid:#ebe8e1;
    --line:#257de0; --st-usb:#b9b5ab; --st-on:#f47230; --st-dim:#00b894; --warn:#c2410c;
  }
  @media (prefers-color-scheme: dark) {
    :root:not([data-theme="light"]) {
      color-scheme: dark;
      --bg:#000000; --card:#141311; --border:#2e2b25; --fg:#f4f0e6; --muted:#9c9890; --grid:#24221e;
      --line:#338ced; --st-usb:#4a4740; --st-on:#e76624; --st-dim:#00a888; --warn:#e09668;
    }
  }
  :root[data-theme="dark"] {
    color-scheme: dark;
    --bg:#000000; --card:#141311; --border:#2e2b25; --fg:#f4f0e6; --muted:#9c9890; --grid:#24221e;
    --line:#338ced; --st-usb:#4a4740; --st-on:#e76624; --st-dim:#00a888; --warn:#e09668;
  }
  * { box-sizing:border-box; }
  body { margin:0; background:var(--bg); color:var(--fg); font-family:system-ui,-apple-system,sans-serif; }
  main { max-width:960px; margin:24px auto; padding:0 16px; }
  header { display:flex; justify-content:space-between; align-items:center; gap:12px; flex-wrap:wrap; margin-bottom:16px; }
  h1 { margin:0; font-size:1.3rem; }
  h2 { margin:0 0 10px; font-size:.8rem; text-transform:uppercase; letter-spacing:.06em; color:var(--muted); font-weight:600; }
  a { color:var(--line); }
  .ranges { display:flex; gap:4px; background:var(--card); border:1px solid var(--border); border-radius:999px; padding:3px; }
  .ranges button { border:0; background:transparent; color:var(--muted); font:inherit; font-size:.85rem; padding:5px 12px; border-radius:999px; cursor:pointer; }
  .ranges button.on { background:var(--fg); color:var(--bg); }
  .tiles { display:grid; grid-template-columns:repeat(auto-fit,minmax(170px,1fr)); gap:10px; margin-bottom:14px; }
  .tile, .card { background:var(--card); border:1px solid var(--border); border-radius:14px; padding:14px 16px; }
  .card { margin-bottom:14px; }
  .tile .k { font-size:.75rem; color:var(--muted); text-transform:uppercase; letter-spacing:.05em; }
  .tile .v { font-size:1.7rem; font-weight:650; margin-top:4px; font-variant-numeric:tabular-nums; }
  .tile .s { font-size:.82rem; color:var(--muted); margin-top:2px; }
  .chart { position:relative; }
  svg { display:block; width:100%; height:auto; overflow:visible; }
  .axis text { fill:var(--muted); font-size:11px; }
  .grid line { stroke:var(--grid); stroke-width:1; }
  .legend { display:flex; gap:14px; flex-wrap:wrap; font-size:.8rem; color:var(--muted); margin-top:8px; }
  .legend i { display:inline-block; width:12px; height:12px; border-radius:3px; vertical-align:-2px; margin-right:5px; }
  .tip { position:absolute; pointer-events:none; background:var(--card); border:1px solid var(--border); border-radius:10px;
         padding:8px 10px; font-size:.8rem; line-height:1.45; box-shadow:0 4px 18px rgba(0,0,0,.25); display:none; white-space:nowrap; z-index:2; }
  .tip b { font-variant-numeric:tabular-nums; }
  table { width:100%; border-collapse:collapse; font-size:.85rem; }
  th, td { text-align:left; padding:7px 8px; border-bottom:1px solid var(--border); }
  th { color:var(--muted); font-weight:600; font-size:.75rem; text-transform:uppercase; letter-spacing:.04em; }
  td.n, th.n { text-align:right; font-variant-numeric:tabular-nums; }
  .muted { color:var(--muted); }
  .warn { color:var(--warn); font-weight:600; }
  .scroll { overflow-x:auto; }
  .note { font-size:.8rem; color:var(--muted); margin:8px 0 0; }
</style>
</head>
<body>
<main>
  <header>
    <h1>Minivaldo · Batería</h1>
    <div class="ranges" id="ranges">
      <button data-h="6">6 h</button><button data-h="24">24 h</button><button data-h="72">3 d</button><button data-h="168">7 d</button>
    </div>
  </header>

  <div class="tiles" id="tiles"></div>

  <div class="card">
    <h2>Nivel de batería (%)</h2>
    <div class="chart" id="c-pct"></div>
    <div class="legend">
      <span><i style="background:var(--st-on)"></i>Pantalla activa (en batería)</span>
      <span><i style="background:var(--st-dim)"></i>Pebble dormido (en batería)</span>
      <span><i style="background:var(--st-usb)"></i>USB conectado</span>
    </div>
  </div>

  <div class="card">
    <h2>Voltaje de batería (<span style="text-transform:none">mV</span>)</h2>
    <div class="chart" id="c-mv"></div>
  </div>

  <div class="card">
    <h2>Consumo por estado</h2>
    <div class="scroll"><table id="t-states"></table></div>
    <p class="note">El AXP2101 no mide corriente: el consumo se infiere de cuánto baja el % en cada estado.
      Con menos de 1 h observada en un estado la cifra es solo indicativa.</p>
  </div>

  <div class="card">
    <h2>Sesiones de descarga</h2>
    <div class="scroll"><table id="t-sessions"></table></div>
  </div>

  <div class="card">
    <h2>Reinicios</h2>
    <div class="scroll"><table id="t-boots"></table></div>
  </div>

  <p class="note">Muestras cada 30 s, subidas a osvaldo cada ~60 s. <a href="/api/battery.csv">Descargar CSV (7 d)</a> · <a href="/api/battery?hours=24">JSON</a> · <a href="/">Companion</a></p>
</main>

<script>
(function () {
  const F = { VBUS: 1, CHG: 2, BAT: 4, DIM: 8, WIFI: 16, TS: 32, BUSY: 64, OFF: 128 };
  const VIEWS = ["Pebble", "Settings", "Diag", "Diag FPS test"];
  let hours = 24;
  try { hours = parseFloat(localStorage.getItem("bat_hours")) || 24; } catch (e) {}
  let data = null;

  const $ = (id) => document.getElementById(id);
  const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c]));
  const onBatt = (f) => (f & F.BAT) && !(f & F.VBUS);
  const fmtDur = (h) => {
    if (h == null) return "—";
    const m = Math.round(h * 60);
    return m >= 60 ? Math.floor(m / 60) + " h " + String(m % 60).padStart(2, "0") + " min" : m + " min";
  };
  const fmtTime = (ts, withDay) => {
    const d = new Date(ts * 1000);
    const t = d.toLocaleTimeString("es-CL", { hour: "2-digit", minute: "2-digit" });
    return withDay ? d.toLocaleDateString("es-CL", { day: "2-digit", month: "short" }) + " " + t : t;
  };

  function tiles(sum) {
    const L = sum.last;
    if (!L) { $("tiles").innerHTML = '<div class="tile"><div class="k">Sin datos</div><div class="s">Esperando que Minivaldo suba muestras.</div></div>'; return; }
    const state = L.on_battery ? "En batería" : (L.charging ? "Cargando" : "USB");
    const staleLimit = L.on_battery ? 660 : 180;
    const stale = L.age_s > staleLimit ? ' <span class="warn">(hace ' + fmtDur(L.age_s / 3600) + ')</span>' : "";
    const t = [
      ["Nivel", L.pct + "%", L.vbat_mv + " mV" + stale],
      ["Estado", state, L.on_battery && sum.session_hours != null ? fmtDur(sum.session_hours) + " · −" + sum.session_drop_pct + "%" : "Brillo " + L.bri + "% · " + L.view],
      ["Consumo actual", sum.rate_pct_h != null ? sum.rate_pct_h.toFixed(1) + " %/h" : "—", sum.rate_mv_h != null ? sum.rate_mv_h.toFixed(0) + " mV/h (última hora)" : (L.on_battery ? "Se calcula tras 15 min" : "Desconecta el USB para medir")],
      ["Autonomía estimada", sum.remaining_h != null ? fmtDur(sum.remaining_h) : "—", sum.remaining_h != null ? "al ritmo actual" : ""],
      ["Promedio histórico", sum.avg_rate_pct_h != null ? sum.avg_rate_pct_h.toFixed(1) + " %/h" : "—", sum.avg_rate_pct_h ? "≈ " + fmtDur(100 / sum.avg_rate_pct_h) + " de 100 a 0%" : "Sesiones ≥ 1 h en el rango"],
    ];
    $("tiles").innerHTML = t.map(([k, v, s]) => '<div class="tile"><div class="k">' + k + '</div><div class="v">' + v + '</div><div class="s">' + s + "</div></div>").join("");
  }

  function niceTicks(min, max, n) {
    const span = max - min || 1;
    const step0 = span / n, mag = Math.pow(10, Math.floor(Math.log10(step0)));
    const step = [1, 2, 5, 10].map((m) => m * mag).find((s) => span / s <= n) || mag * 10;
    const out = [];
    for (let v = Math.ceil(min / step) * step; v <= max + 1e-9; v += step) out.push(v);
    return out;
  }

  const charts = [];
  function drawChart(el, samples, key, yMin, yMax, withStrip) {
    const W = Math.max(320, el.clientWidth || 600), H = withStrip ? 230 : 190;
    const m = { l: 44, r: 12, t: 8, b: withStrip ? 46 : 24 };
    const pw = W - m.l - m.r, ph = H - m.t - m.b;
    const t0 = data.now - data.hours * 3600, t1 = data.now;
    const x = (t) => m.l + ((t - t0) / (t1 - t0)) * pw;
    const y = (v) => m.t + (1 - (v - yMin) / (yMax - yMin)) * ph;
    let g = '<svg viewBox="0 0 ' + W + " " + H + '" role="img">';
    g += '<g class="grid">';
    const yt = niceTicks(yMin, yMax, 4);
    yt.forEach((v) => (g += '<line x1="' + m.l + '" x2="' + (W - m.r) + '" y1="' + y(v) + '" y2="' + y(v) + '"/>'));
    g += '</g><g class="axis">';
    yt.forEach((v) => (g += '<text x="' + (m.l - 6) + '" y="' + (y(v) + 4) + '" text-anchor="end">' + v + "</text>"));
    const xt = 6;
    for (let i = 0; i <= xt; i++) {
      const t = t0 + ((t1 - t0) * i) / xt;
      g += '<text x="' + x(t) + '" y="' + (H - 4) + '" text-anchor="' + (i === 0 ? "start" : i === xt ? "end" : "middle") + '">' + fmtTime(t, data.hours > 24) + "</text>";
    }
    g += "</g>";
    // line, broken at gaps > 5 min
    let d = "", prev = null;
    samples.forEach((s) => {
      const v = s[key];
      if (v < 0 || v === 0 && key === 2) { prev = null; return; }
      const cmd = prev && s[0] - prev[0] <= 300 ? "L" : "M";
      d += cmd + x(s[0]).toFixed(1) + "," + y(Math.max(yMin, Math.min(yMax, v))).toFixed(1);
      prev = s;
    });
    g += '<path d="' + d + '" fill="none" stroke="var(--line)" stroke-width="2" stroke-linejoin="round" stroke-linecap="round"/>';
    if (withStrip) {
      const sy = m.t + ph + 6, sh = 10;
      for (let i = 0; i < samples.length; i++) {
        const s = samples[i], n = samples[i + 1];
        const end = n && n[0] - s[0] <= 300 ? n[0] : s[0] + 30;
        const col = onBatt(s[6]) ? ((s[6] & (F.DIM | F.OFF)) ? "var(--st-dim)" : "var(--st-on)") : "var(--st-usb)";
        const w = Math.max(1, x(end) - x(s[0]));
        g += '<rect x="' + x(s[0]).toFixed(1) + '" y="' + sy + '" width="' + w.toFixed(1) + '" height="' + sh + '" fill="' + col + '"/>';
      }
    }
    g += '<line class="xh" x1="0" x2="0" y1="' + m.t + '" y2="' + (m.t + ph) + '" stroke="var(--muted)" stroke-width="1" style="display:none"/>';
    g += '<circle class="dot" r="4" fill="var(--line)" stroke="var(--card)" stroke-width="2" style="display:none"/>';
    g += "</svg><div class=\"tip\"></div>";
    el.innerHTML = g;
    charts.push({ el, x, y, key, m, pw, W, t0, t1, samples });
  }

  function tipHtml(s) {
    const f = s[6];
    const state = onBatt(f) ? "En batería" : (f & F.CHG ? "Cargando" : "USB");
    return "<div>" + fmtTime(s[0], true) + "</div>" +
      "<div>Nivel <b>" + s[1] + "%</b> · <b>" + s[2] + " mV</b></div>" +
      "<div>" + state + " · brillo <b>" + s[4] + "%</b>" + (f & F.DIM ? " · dormido" : "") + "</div>" +
      "<div>" + (VIEWS[s[7]] || s[7]) + " · " + (f & F.WIFI ? "Wi-Fi " + s[5] + " dBm" : "sin Wi-Fi") + (f & F.BUSY ? " · Osvaldo activo" : "") + "</div>";
  }

  function hover(clientX) {
    charts.forEach((c) => {
      const svg = c.el.querySelector("svg"), tip = c.el.querySelector(".tip");
      const xh = svg.querySelector(".xh"), dot = svg.querySelector(".dot");
      if (clientX == null || !c.samples.length) { xh.style.display = dot.style.display = tip.style.display = "none"; return; }
      const r = svg.getBoundingClientRect(), scale = c.W / r.width;
      const px = (clientX - r.left) * scale;
      const t = c.t0 + ((px - c.m.l) / c.pw) * (c.t1 - c.t0);
      let lo = 0, hi = c.samples.length - 1;
      while (hi - lo > 1) { const mid = (lo + hi) >> 1; if (c.samples[mid][0] < t) lo = mid; else hi = mid; }
      const s = Math.abs(c.samples[lo][0] - t) < Math.abs(c.samples[hi][0] - t) ? c.samples[lo] : c.samples[hi];
      const sx = c.x(s[0]);
      xh.setAttribute("x1", sx); xh.setAttribute("x2", sx); xh.style.display = "";
      dot.setAttribute("cx", sx); dot.setAttribute("cy", c.y(s[c.key])); dot.style.display = "";
      if (c === charts[0]) {
        tip.innerHTML = tipHtml(s); tip.style.display = "block";
        const left = sx / scale + 12, tw = tip.offsetWidth;
        tip.style.left = (left + tw > r.width ? sx / scale - tw - 12 : left) + "px";
        tip.style.top = "8px";
      }
    });
  }

  function tables() {
    const st = data.states;
    $("t-states").innerHTML = st.length
      ? '<tr><th>Estado</th><th class="n">Tiempo</th><th class="n">%/h</th><th class="n">Autonomía 100→0</th></tr>' +
        st.map((r) => "<tr><td>" + esc(r.state) + (r.confident ? "" : ' <span class="muted">(poco dato)</span>') + '</td><td class="n">' + fmtDur(r.hours) +
          '</td><td class="n">' + (r.rate_pct_h != null ? r.rate_pct_h.toFixed(1) : "—") +
          '</td><td class="n">' + (r.rate_pct_h > 0.05 ? fmtDur(100 / r.rate_pct_h) : "—") + "</td></tr>").join("")
      : '<tr><td class="muted">Sin tiempo en batería en este rango.</td></tr>';
    const se = data.sessions.slice().reverse();
    $("t-sessions").innerHTML = se.length
      ? '<tr><th>Inicio</th><th class="n">Duración</th><th class="n">%</th><th class="n">%/h</th><th class="n">Brillo medio</th><th class="n">Tiempo dormido</th></tr>' +
        se.map((r) => "<tr><td>" + fmtTime(r.start, true) + (r.ongoing ? ' <span class="muted">(en curso)</span>' : "") + '</td><td class="n">' + fmtDur(r.hours) +
          '</td><td class="n">' + r.pct_start + " → " + r.pct_end + '</td><td class="n">' + (r.rate_pct_h != null ? r.rate_pct_h.toFixed(1) : "—") +
          '</td><td class="n">' + r.avg_bri + '%</td><td class="n">' + Math.round(r.dim_share * 100) + "%</td></tr>").join("")
      : '<tr><td class="muted">Sin sesiones de descarga en este rango.</td></tr>';
    const b = data.boots.slice().reverse();
    $("t-boots").innerHTML = b.length
      ? "<tr><th>Hora</th><th>Firmware</th><th>Motivo</th></tr>" +
        b.map((r) => "<tr><td>" + fmtTime(r.ts, true) + "</td><td>" + esc(r.fw) + "</td><td" + (/brownout|panic|wdt/.test(r.reset_reason) ? ' class="warn"' : "") + ">" + esc(r.reset_reason) + "</td></tr>").join("")
      : '<tr><td class="muted">Sin reinicios en este rango.</td></tr>';
  }

  function render() {
    if (!data) return;
    tiles(data.summary);
    charts.length = 0;
    const s = data.samples;
    drawChart($("c-pct"), s, 1, 0, 100, true);
    const mv = s.map((r) => r[2]).filter((v) => v > 0);
    const lo = mv.length ? Math.floor((Math.min(...mv) - 50) / 100) * 100 : 3300;
    const hi = mv.length ? Math.ceil((Math.max(...mv) + 50) / 100) * 100 : 4300;
    drawChart($("c-mv"), s, 2, lo, hi, false);
    tables();
    charts.forEach((c) => {
      const svg = c.el.querySelector("svg");
      svg.addEventListener("pointermove", (e) => hover(e.clientX));
      svg.addEventListener("pointerleave", () => hover(null));
    });
  }

  async function load() {
    try {
      const r = await fetch("/api/battery?hours=" + hours, { cache: "no-store" });
      data = await r.json();
      render();
    } catch (e) {
      $("tiles").innerHTML = '<div class="tile"><div class="k">Error</div><div class="s">' + esc(e) + "</div></div>";
    }
  }

  document.querySelectorAll("#ranges button").forEach((b) => {
    b.classList.toggle("on", parseFloat(b.dataset.h) === hours);
    b.addEventListener("click", () => {
      hours = parseFloat(b.dataset.h);
      try { localStorage.setItem("bat_hours", String(hours)); } catch (e) {}
      document.querySelectorAll("#ranges button").forEach((o) => o.classList.toggle("on", o === b));
      load();
    });
  });
  let rt;
  window.addEventListener("resize", () => { clearTimeout(rt); rt = setTimeout(render, 150); });
  load();
  setInterval(load, 60000);
})();
</script>
</body>
</html>
"""


def read_token(path: Path | None) -> str:
    if path is None:
        return ""
    try:
        return path.read_text(encoding="utf-8").strip()
    except OSError:
        return ""


def ensure_notify_token(path: Path) -> None:
    """Creates the buddy-notify token (mode 600) on first start."""
    if read_token(path):
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(secrets.token_urlsafe(32) + "\n")
    os.chmod(path, 0o600)
    sys.stdout.write(f"Created notify token in {path}\n")
    sys.stdout.flush()


class OTAServer(ThreadingHTTPServer):
    allow_reuse_address = True
    daemon_threads = True

    def __init__(
        self,
        server_address: tuple[str, int],
        data_dir: Path,
        base_url: str,
        t3_db_path: Path,
        t3_api: T3ApiClient | None = None,
        device_gate: DeviceGate | None = None,
        voice_language: str = DEFAULT_VOICE_LANGUAGE,
        notify_token_file: Path | None = None,
        t3_cli: str = "",
    ) -> None:
        self.data_dir = data_dir
        self.device_gate = device_gate
        self.voice_language = voice_language
        self.notify_token_file = notify_token_file
        self.base_url = base_url.rstrip("/")
        self.publish_lock = threading.Lock()
        self.monitor = OsvaldoMonitor(data_dir=data_dir, t3_db_path=t3_db_path, t3_api=t3_api, t3_cli=t3_cli)
        self.battery = BatteryStore(data_dir / "battery.sqlite")
        super().__init__(server_address, OTAHandler)


class OTAHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    server_version = "BuddyCompanion/1.1"
    server: OTAServer  # type: ignore[assignment]

    def _client_ip(self) -> str:
        xff = self.headers.get("X-Forwarded-For") if getattr(self, "headers", None) else None
        if xff:
            first = xff.split(",")[0].strip()
            if first:
                return first
        return self.address_string()

    def _device_allowed(self) -> bool:
        """Write endpoints: only the BuddyOS device. Uses the socket peer, never X-Forwarded-For
        (requests proxied by Caddy arrive from osvaldo itself and are refused)."""
        gate = self.server.device_gate
        if gate is None:
            return True
        if gate.allowed(self.client_address[0]):
            return True
        self._send_json(HTTPStatus.FORBIDDEN, {"ok": False, "error": "device only"}, compact=True)
        return False

    def _notify_authorized(self) -> bool:
        """/api/notify: bearer token from --notify-token-file (re-read per request, so it can
        be rotated without a restart). Works from any tailnet machine and through Caddy."""
        expected = read_token(self.server.notify_token_file)
        auth = self.headers.get("Authorization") or ""
        given = auth[7:].strip() if auth[:7].lower() == "bearer " else ""
        if expected and given and hmac.compare_digest(given.encode("utf-8"), expected.encode("utf-8")):
            return True
        self._send_json(HTTPStatus.UNAUTHORIZED, {"ok": False, "error": "invalid notify token"}, compact=True)
        return False

    def _read_json_body(self, max_len: int) -> dict | None:
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            length = 0
        if length <= 0 or length > max_len:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid body size"}, compact=True)
            return None
        try:
            data = json.loads(self.rfile.read(length).decode("utf-8"))
        except Exception as exc:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": f"invalid JSON: {exc}"}, compact=True)
            return None
        if not isinstance(data, dict):
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "expected an object"}, compact=True)
            return None
        return data

    def _request_web_url(self) -> str | None:
        host = (self.headers.get("X-Forwarded-Host") or self.headers.get("Host") or "").strip()
        if not host:
            return None
        proto = (self.headers.get("X-Forwarded-Proto") or "http").split(",")[0].strip().lower()
        if proto not in ("http", "https"):
            proto = "http"
        return f"{proto}://{host}"

    def log_message(self, format: str, *args: object) -> None:
        # Quiet high-frequency /api/status polls unless non-200
        if len(args) >= 2 and str(args[1]) == "200" and (
            str(args[0]).startswith("GET /api/status") or str(args[0]).startswith("POST /api/battery")
        ):
            return
        ts = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        sys.stdout.write(f"[{ts}] {self._client_ip()} {format % args}\n")
        sys.stdout.flush()

    def _manifest_path(self) -> Path:
        return self.server.data_dir / "manifest.json"

    def _bin_path(self) -> Path:
        return self.server.data_dir / "buddy_os.bin"

    def _existing_bin_path(self) -> Path:
        primary = self._bin_path()
        if primary.is_file():
            return primary
        legacy = self.server.data_dir / "winton_os.bin"
        if legacy.is_file():
            return legacy
        return primary

    def _send_bytes(
        self,
        status: int,
        content_type: str,
        body: bytes,
        *,
        head_only: bool = False,
    ) -> None:
        self.close_connection = True
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("Connection", "close")
        self.end_headers()
        if not head_only and body:
            try:
                self.wfile.write(body)
            except (BrokenPipeError, ConnectionResetError):
                pass

    def _send_json(self, status: int, payload: dict, *, head_only: bool = False, compact: bool = False) -> None:
        if compact:
            text = json.dumps(payload, separators=(",", ":"), ensure_ascii=True)
        else:
            text = json.dumps(payload, indent=2, ensure_ascii=True) + "\n"
        self._send_bytes(status, "application/json; charset=utf-8", text.encode("utf-8"), head_only=head_only)

    def _handle_read(self, *, head_only: bool) -> None:
        path = urlsplit(self.path).path

        if path == "/api/status":
            qs = parse_qs(urlsplit(self.path).query)
            try:
                wait_s = float((qs.get("wait") or ["0"])[0])
            except ValueError:
                wait_s = 0.0
            since_sig = ((qs.get("sig") or [""])[0]).strip()
            status_obj = self.server.monitor.get_status(wait_s=max(0.0, min(wait_s, 60.0)), since_sig=since_sig)
            self._send_json(HTTPStatus.OK, status_obj, head_only=head_only, compact=True)
            return

        if path == "/api/inbox":
            self._send_json(HTTPStatus.OK, self.server.monitor.get_inbox(), head_only=head_only, compact=True)
            return

        if path.startswith("/api/request/"):
            thread_id = unquote(path[len("/api/request/"):])
            code, obj = self.server.monitor.get_request(thread_id)
            self._send_json(code, obj, head_only=head_only, compact=True)
            return

        if path in ("/api/battery", "/api/battery.csv", "/battery"):
            qs = parse_qs(urlsplit(self.path).query)
            try:
                hours = float((qs.get("hours") or ["24"])[0])
            except ValueError:
                hours = 24.0
            hours = max(0.5, min(float(BATTERY_MAX_HOURS), hours))
            if path == "/api/battery":
                self._send_json(HTTPStatus.OK, self.server.battery.report(hours), head_only=head_only, compact=True)
            elif path == "/api/battery.csv":
                body = self.server.battery.csv(hours if "hours" in qs else 24 * 7).encode("utf-8")
                self._send_bytes(HTTPStatus.OK, "text/csv; charset=utf-8", body, head_only=head_only)
            else:
                self._send_bytes(HTTPStatus.OK, "text/html; charset=utf-8", BATTERY_PAGE.encode("utf-8"), head_only=head_only)
            return

        if path == "/health":
            self._send_json(HTTPStatus.OK, {"ok": True}, head_only=head_only, compact=True)
            return

        if path == "/":
            manifest: dict | None = None
            manifest_path = self._manifest_path()
            if manifest_path.is_file():
                try:
                    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
                except (OSError, json.JSONDecodeError):
                    manifest = None
            body = render_status_html(
                manifest,
                self.server.base_url,
                self._existing_bin_path().is_file(),
                self.server.monitor.get_status(),
                web_url=self._request_web_url(),
            )
            self._send_bytes(HTTPStatus.OK, "text/html; charset=utf-8", body, head_only=head_only)
            return

        if path == "/manifest.json":
            manifest_path = self._manifest_path()
            try:
                raw = manifest_path.read_bytes()
            except FileNotFoundError:
                self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "no firmware published yet"}, head_only=head_only)
                return
            self._send_bytes(HTTPStatus.OK, "application/json; charset=utf-8", raw, head_only=head_only)
            return

        if path in ("/buddy_os.bin", "/winton_os.bin"):
            bin_path = self._existing_bin_path()
            try:
                f = bin_path.open("rb")
            except FileNotFoundError:
                self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "firmware binary not found"}, head_only=head_only)
                return

            with f:
                size = os.fstat(f.fileno()).st_size
                self.close_connection = True
                self.send_response(HTTPStatus.OK)
                self.send_header("Content-Type", "application/octet-stream")
                self.send_header("Content-Length", str(size))
                self.send_header("Content-Disposition", 'attachment; filename="buddy_os.bin"')
                self.send_header("Cache-Control", "no-store")
                self.send_header("Connection", "close")
                self.end_headers()
                if not head_only:
                    try:
                        while True:
                            chunk = f.read(CHUNK_SIZE)
                            if not chunk:
                                break
                            self.wfile.write(chunk)
                    except (BrokenPipeError, ConnectionResetError):
                        pass
            return

        self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not found"}, head_only=head_only)

    def do_GET(self) -> None:
        self._handle_read(head_only=False)

    def do_HEAD(self) -> None:
        self._handle_read(head_only=True)

    def do_POST(self) -> None:
        parsed = urlsplit(self.path)

        if parsed.path == "/api/battery":
            try:
                length = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                length = 0
            if length <= 0 or length > 65536:
                self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid body size"})
                return
            try:
                data = json.loads(self.rfile.read(length).decode("utf-8"))
                stored = self.server.battery.ingest(data, time.time())
            except Exception as exc:
                self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": f"invalid battery batch: {exc}"})
                return
            self._send_json(HTTPStatus.OK, {"ok": True, "stored": stored}, compact=True)
            return

        if parsed.path == "/api/voice/transcribe":
            if not self._device_allowed():
                return
            try:
                length = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                length = 0
            if length <= 0 or length > VOICE_MAX_BYTES:
                self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid audio size"}, compact=True)
                return
            t_read = time.monotonic()
            pcm = self.rfile.read(length)
            upload_s = time.monotonic() - t_read
            code, obj = self.server.monitor.voice_transcribe(pcm, self.server.voice_language, upload_s)
            self._send_json(code, obj, compact=True)
            return

        if parsed.path == "/api/voice/send":
            if not self._device_allowed():
                return
            data = self._read_json_body(4096)
            if data is None:
                return
            code, obj = self.server.monitor.voice_send(
                str(data.get("key") or ""),
                str(data.get("voice_id") or ""),
                str(data.get("target") or ""),
                str(data.get("req_key") or ""),
                str(data.get("project") or ""),
            )
            self._send_json(code, obj, compact=True)
            return

        if parsed.path == "/api/notify":
            if not self._notify_authorized():
                return
            data = self._read_json_body(8192)
            if data is None:
                return
            code, obj = self.server.monitor.notify(
                str(data.get("title") or ""),
                str(data.get("text") or ""),
                str(data.get("level") or "info"),
                str(data.get("source") or ""),
                bool(data.get("silent", False)),
            )
            self._send_json(code, obj, compact=True)
            return

        if parsed.path == "/api/notify/dismiss":
            if not self._device_allowed():
                return
            data = self._read_json_body(1024)
            if data is None:
                return
            code, obj = self.server.monitor.dismiss_note(str(data.get("key") or ""))
            self._send_json(code, obj, compact=True)
            return

        if parsed.path == "/api/respond":
            if not self._device_allowed():
                return
            data = self._read_json_body(8192)
            if data is None:
                return
            code, obj = self.server.monitor.respond(
                str(data.get("key") or data.get("thread_id") or ""),
                str(data.get("req_key") or ""),
                answers=data.get("answers"),
                decision=data.get("decision"),
            )
            self._send_json(code, obj, compact=True)
            return

        if parsed.path == "/api/scope":
            if not self._device_allowed():
                return
            raw_len = self.headers.get("Content-Length", "0")
            try:
                length = int(raw_len)
            except ValueError:
                self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid Content-Length"})
                return
            if length <= 0 or length > 32768:
                self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid body size"})
                return
            try:
                data = json.loads(self.rfile.read(length).decode("utf-8"))
                all_projects = bool(data.get("all_projects", True))
                enabled_ids = data.get("enabled_ids", [])
                if not isinstance(enabled_ids, list):
                    enabled_ids = []
            except Exception as exc:
                self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": f"invalid JSON: {exc}"})
                return

            updated = self.server.monitor.set_scope(all_projects, enabled_ids)
            self._send_json(HTTPStatus.OK, updated, compact=True)
            return

        if parsed.path != "/publish":
            self._send_json(HTTPStatus.NOT_FOUND, {"ok": False, "error": "not found"})
            return

        qs = parse_qs(parsed.query, keep_blank_values=True)
        version = (qs.get("version") or [""])[0].strip()
        notes = (qs.get("notes") or [""])[0]

        if not version:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "missing required query parameter: version"})
            return

        raw_length = self.headers.get("Content-Length")
        if raw_length is None:
            self._send_json(HTTPStatus.LENGTH_REQUIRED, {"ok": False, "error": "Content-Length header is required"})
            return

        try:
            content_length = int(raw_length)
        except ValueError:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid Content-Length header"})
            return

        if content_length <= 0 or content_length > MAX_FIRMWARE_BYTES:
            self._send_json(HTTPStatus.BAD_REQUEST, {"ok": False, "error": "invalid firmware length"})
            return

        data_dir = self.server.data_dir
        data_dir.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(dir=data_dir, prefix=".buddy_os.bin.", suffix=".tmp")
        tmp_path = Path(tmp_name)
        hasher = hashlib.sha256()
        received = 0

        try:
            with os.fdopen(fd, "wb") as f:
                remaining = content_length
                while remaining > 0:
                    chunk = self.rfile.read(min(CHUNK_SIZE, remaining))
                    if not chunk:
                        break
                    f.write(chunk)
                    hasher.update(chunk)
                    received += len(chunk)
                    remaining -= len(chunk)
                if received != content_length:
                    raise EOFError(f"expected {content_length} bytes, received {received} bytes")
                f.flush()
                os.fsync(f.fileno())

            os.chmod(tmp_path, 0o644)
            build_id = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%SZ")
            manifest = {
                "version": version,
                "build_id": build_id,
                "size": received,
                "sha256": hasher.hexdigest(),
                "url": f"{self.server.base_url}/buddy_os.bin",
                "notes": notes,
            }
            manifest_bytes = (json.dumps(manifest, indent=2) + "\n").encode("utf-8")
            with self.server.publish_lock:
                os.replace(tmp_path, self._bin_path())
                tmp_path = None  # type: ignore[assignment]
                atomic_write_bytes(self._manifest_path(), manifest_bytes)
        except Exception as exc:
            if tmp_path is not None:
                tmp_path.unlink(missing_ok=True)
            self._send_json(HTTPStatus.INTERNAL_SERVER_ERROR, {"ok": False, "error": f"publish failed: {exc}"})
            return

        self._send_json(HTTPStatus.OK, {"ok": True, "manifest": manifest})


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="BuddyOS Companion & OTA HTTP Server")
    parser.add_argument("--host", default=DEFAULT_HOST, help=f"Bind address (default: {DEFAULT_HOST})")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT, help=f"Listen port (default: {DEFAULT_PORT})")
    parser.add_argument(
        "--dir",
        "--data-dir",
        dest="data_dir",
        default=os.environ.get("BUDDY_OTA_DIR") or os.environ.get("WINTON_OTA_DIR") or DEFAULT_DATA_DIR,
        help="Storage directory (env: BUDDY_OTA_DIR)",
    )
    parser.add_argument(
        "--base-url",
        default=os.environ.get("BUDDY_OTA_BASE_URL") or os.environ.get("WINTON_OTA_BASE_URL") or DEFAULT_BASE_URL,
        help="Public base URL for firmware manifest (env: BUDDY_OTA_BASE_URL)",
    )
    parser.add_argument(
        "--t3-db",
        default=os.environ.get("BUDDY_T3_DB") or os.environ.get("WINTON_T3_DB") or DEFAULT_T3_DB,
        help="Path to T3 Code statev2.sqlite (env: BUDDY_T3_DB)",
    )
    parser.add_argument(
        "--t3-url",
        default=os.environ.get("BUDDY_T3_URL") or DEFAULT_T3_URL,
        help=f"T3 Code server URL for the orchestration API (env: BUDDY_T3_URL, default: {DEFAULT_T3_URL})",
    )
    parser.add_argument(
        "--t3-token-file",
        default=os.environ.get("BUDDY_T3_TOKEN_FILE") or DEFAULT_T3_TOKEN_FILE,
        help="File holding a T3 bearer token with orchestration:read; without it the SQLite "
        "fallback is used (env: BUDDY_T3_TOKEN_FILE)",
    )
    parser.add_argument(
        "--device-nodes",
        default=os.environ.get("BUDDY_DEVICE_NODES") or DEFAULT_DEVICE_NODES,
        help="Comma-separated tailnet node names allowed to call write endpoints (/api/respond, "
        "/api/scope); empty disables the check (env: BUDDY_DEVICE_NODES)",
    )
    parser.add_argument(
        "--voice-language",
        default=os.environ.get("BUDDY_VOICE_LANGUAGE") or DEFAULT_VOICE_LANGUAGE,
        help=f"Language hint for dictation transcribed by T3 (env: BUDDY_VOICE_LANGUAGE, default: "
        f"{DEFAULT_VOICE_LANGUAGE}; 'auto' detects it)",
    )
    parser.add_argument(
        "--notify-token-file",
        default=os.environ.get("BUDDY_NOTIFY_TOKEN_FILE") or DEFAULT_NOTIFY_TOKEN_FILE,
        help="Bearer token for POST /api/notify (buddy-notify); created on first start "
        "(env: BUDDY_NOTIFY_TOKEN_FILE)",
    )
    parser.add_argument(
        "--t3-cli",
        default=os.environ.get("BUDDY_T3_CLI") or "",
        help="T3 Code CLI used to start dictated threads (env: BUDDY_T3_CLI, default: t3 on PATH "
        f"or {DEFAULT_T3_CLI})",
    )
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    data_dir = Path(os.path.expanduser(args.data_dir)).resolve()
    data_dir.mkdir(parents=True, exist_ok=True)
    t3_db_path = Path(os.path.expanduser(args.t3_db)).resolve()
    t3_api = T3ApiClient(args.t3_url, Path(os.path.expanduser(args.t3_token_file)))
    nodes = [n for n in args.device_nodes.split(",") if n.strip()]
    notify_token_file = Path(os.path.expanduser(args.notify_token_file))
    ensure_notify_token(notify_token_file)

    server = OTAServer(
        (args.host, args.port),
        data_dir=data_dir,
        base_url=args.base_url,
        t3_db_path=t3_db_path,
        t3_api=t3_api,
        device_gate=DeviceGate(nodes) if nodes else None,
        voice_language=args.voice_language,
        notify_token_file=notify_token_file,
        t3_cli=args.t3_cli,
    )

    def _handle_signal(signum: int, _frame: object) -> None:
        sys.stdout.write(f"Received signal {signum}, shutting down...\n")
        sys.stdout.flush()
        server.monitor.stop()
        threading.Thread(target=server.shutdown, daemon=True).start()

    signal.signal(signal.SIGTERM, _handle_signal)
    signal.signal(signal.SIGINT, _handle_signal)

    sys.stdout.write(
        f"BuddyOS Companion & OTA server listening on http://{args.host}:{args.port} "
        f"(base_url={server.base_url}, dir={data_dir}, t3_db={t3_db_path}, "
        f"t3_api={args.t3_url}, t3_source={server.monitor.source_info()['source']}, "
        f"device_nodes={','.join(nodes) or 'any'})\n"
    )
    sys.stdout.flush()

    try:
        server.serve_forever()
    finally:
        server.monitor.stop()
        server.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
