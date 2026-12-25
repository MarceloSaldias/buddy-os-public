#!/usr/bin/env python3
"""BuddyOS Relay Server (buddy.example.com).

Dedicated, isolated companion service for bidirectional messaging (text, photos,
GIFs, short videos transcoded to compact .bmj MJPEG), mobile
PWA with 480x480 curved-bezel live preview, and public Pull OTA for `companion`.

Media is prepared as a private draft first (upload, camera or a YouTube clip -> cropped,
compressed .bmj + preview) and only published when the sender sends it.

Zero external Python dependencies (stdlib + SQLite + /usr/bin/ffmpeg). YouTube clips also
need the `yt-dlp` executable (`uv tool install "yt-dlp[default]"`) and Node.js.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import math
import mimetypes
import os
import re
import secrets
import shutil
import signal
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any


BMJ_MAGIC = b"BMJ1"
BMJ_HEADER_FMT = "<4sHHHHHH"  # magic, width, height, fps_x10, frame_count, flags, reserved
BMJ_ENTRY_FMT = "<II"         # offset, size
BMJ_FLAG_LOOP = 1 << 0
BMJ_FLAG_SOUND = 1 << 1       # after the last frame: b"AUD1", u32 samples, IMA ADPCM
BMJ_SOUND_RATE = 16000

MAX_UPLOAD_BYTES = 95 * 1024 * 1024  # Cloudflare rejects bodies over 100 MB
MAX_FORM_BYTES = 25 * 1024 * 1024    # legacy multipart send, parsed in memory
DRAFT_PREFIX = "draft_"
DRAFT_TTL_S = 3600
MAX_YT_PREVIEW_S = 20 * 60
MAX_RANGE_BYTES = 2 * 1024 * 1024
MAX_DRAFTS_PER_USER = 4
MAX_MEDIA_JOBS = 2
YT_ID_RE = re.compile(r"^[A-Za-z0-9_-]{11}$")
YT_HOSTS = {"youtube.com", "www.youtube.com", "m.youtube.com", "music.youtube.com"}
MAX_BMJ_TARGET_BYTES = 520 * 1024
MAX_BMJ_HARD_BYTES = 750 * 1024
MAX_TEXT_CHARS = 240
MAX_VIDEO_DUR_S = 5.0
MAX_HISTORY_PER_PAIR = 30
FILENAME_RE = re.compile(r"^[a-zA-Z0-9._-]+$")

# What the board says about itself on every poll: X-Buddy-State: fw=0.5.8;app=<16 hex>;slot=ota_1;...
STATE_KEYS = ("fw", "app", "slot", "ok", "usb", "bat", "rssi", "up", "last")
STATE_RE = re.compile(r"^[a-zA-Z0-9._:-]{0,48}$")
OTA_DEVICE = "companion"
OTA_DEVICE_MARK = b"Companion-Setup"   # its setup network name: only builds of its own profile carry it

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent


def load_or_create_secrets(secrets_path: Path) -> dict[str, Any]:
    if secrets_path.exists():
        data = json.loads(secrets_path.read_text(encoding="utf-8"))
        # Backfill missing fields gently if upgraded
        changed = False
        if "admin_token" not in data:
            data["admin_token"] = secrets.token_urlsafe(24)
            changed = True
        if changed:
            _write_private_json(secrets_path, data)
        return data

    secrets_path.parent.mkdir(parents=True, exist_ok=True)
    tok_companion_dev = secrets.token_urlsafe(24)
    tok_minivaldo_dev = secrets.token_urlsafe(24)
    tok_companion_web = secrets.token_urlsafe(18)
    tok_owner_web = secrets.token_urlsafe(18)
    tok_admin = secrets.token_urlsafe(24)

    data = {
        "devices": {
            "companion": {
                "token": tok_companion_dev,
                "display_name": "Companion",
                "partner": "minivaldo",
                "partner_name": "Owner",
                "web_token": tok_companion_web,
            },
            "minivaldo": {
                "token": tok_minivaldo_dev,
                "display_name": "Owner",
                "partner": "companion",
                "partner_name": "Companion",
                "web_token": tok_owner_web,
            },
        },
        "web_tokens": {
            tok_companion_web: {
                "from_id": "companion",
                "from_name": "Companion",
                "to_id": "minivaldo",
                "to_name": "Owner",
            },
            tok_owner_web: {
                "from_id": "minivaldo",
                "from_name": "Owner",
                "to_id": "companion",
                "to_name": "Companion",
            },
        },
        "admin_token": tok_admin,
    }
    _write_private_json(secrets_path, data)
    return data


def _write_private_json(path: Path, payload: dict[str, Any]) -> None:
    tmp = path.with_suffix(".tmp")
    raw = json.dumps(payload, indent=2, ensure_ascii=False) + "\n"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w", encoding="utf-8") as f:
        f.write(raw)
    os.replace(tmp, path)


def parse_multipart(content_type: str, body: bytes) -> tuple[dict[str, str], dict[str, tuple[str, str, bytes]]]:
    """Minimal RFC-compliant multipart/form-data parser (Python 3.12+ safe)."""
    m = re.search(r'boundary=(?:"([^"]+)"|([^;\s]+))', content_type)
    if not m:
        raise ValueError("Missing multipart boundary")
    boundary = (m.group(1) or m.group(2)).encode("latin-1")
    delim = b"--" + boundary
    fields: dict[str, str] = {}
    files: dict[str, tuple[str, str, bytes]] = {}

    parts = body.split(delim)
    for part in parts[1:]:
        if part.startswith(b"--"):
            break
        if part.startswith(b"\r\n"):
            part = part[2:]
        if part.endswith(b"\r\n"):
            part = part[:-2]
        sep = part.find(b"\r\n\r\n")
        if sep < 0:
            continue
        hdr_blob = part[:sep].decode("utf-8", errors="replace")
        payload = part[sep + 4:]
        headers: dict[str, str] = {}
        for line in hdr_blob.split("\r\n"):
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()
        disp = headers.get("content-disposition", "")
        nm = re.search(r'name="([^"]+)"', disp)
        if not nm:
            continue
        field_name = nm.group(1)
        fn = re.search(r'filename="([^"]*)"', disp)
        if fn is not None:
            filename = fn.group(1)
            ctype = headers.get("content-type", "application/octet-stream")
            files[field_name] = (filename, ctype, payload)
        else:
            fields[field_name] = payload.decode("utf-8", errors="replace")
    return fields, files


def probe_media(path: Path) -> dict[str, Any]:
    cmd = [
        "ffprobe",
        "-v", "error",
        "-show_entries", "format=duration,format_name:stream=codec_type,codec_name,width,height,nb_frames,avg_frame_rate,duration",
        "-of", "json",
        str(path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=15)
    if res.returncode != 0:
        raise RuntimeError(f"ffprobe failed: {res.stderr.strip()[:160]}")
    info = json.loads(res.stdout or "{}")
    vstreams = [s for s in info.get("streams", []) if s.get("codec_type") == "video"]
    if not vstreams:
        raise RuntimeError("No se encontró imagen ni video válido")
    vs = vstreams[0]
    fmt_name = (info.get("format", {}).get("format_name") or "").lower()
    codec = (vs.get("codec_name") or "").lower()
    dur = 0.0
    for cand in (vs.get("duration"), info.get("format", {}).get("duration")):
        try:
            if cand is not None:
                dur = max(dur, float(cand))
        except (TypeError, ValueError):
            pass
    nb_frames = 0
    try:
        if vs.get("nb_frames") is not None:
            nb_frames = int(vs["nb_frames"])
    except (TypeError, ValueError):
        pass
    is_gif = codec == "gif" or "gif" in fmt_name
    is_video = (
        is_gif
        or nb_frames > 1
        or dur > 0.25
        or any(k in fmt_name for k in ("mp4", "mov", "matroska", "webm", "avi", "3gp"))
    )
    return {
        "codec": codec,
        "format": fmt_name,
        "duration": dur,
        "nb_frames": nb_frames,
        "is_gif": is_gif,
        "is_animated": is_video,
        "has_audio": any(s.get("codec_type") == "audio" for s in info.get("streams", [])),
    }


def parse_youtube_url(raw: str) -> tuple[str, float]:
    """Returns (video id, start seconds). Only the id ever reaches yt-dlp, never the pasted URL."""
    raw = (raw or "").strip()
    if "://" not in raw:
        raw = "https://" + raw
    bad = ValueError("Ese link no parece ser de un video de YouTube")
    try:
        u = urllib.parse.urlsplit(raw)
        host = (u.hostname or "").lower()
    except ValueError:
        raise bad from None
    qs = urllib.parse.parse_qs(u.query)
    parts = [x for x in u.path.split("/") if x]
    vid = ""
    if host == "youtu.be" and parts:
        vid = parts[0]
    elif host in YT_HOSTS:
        if parts and parts[0] in ("shorts", "embed", "live") and len(parts) > 1:
            vid = parts[1]
        else:
            vid = qs.get("v", [""])[0]
    if not YT_ID_RE.match(vid):
        raise bad
    stamp = (qs.get("t") or qs.get("start") or ["0"])[0]
    m = re.fullmatch(r"(?:(\d{1,3})h)?(?:(\d{1,4})m)?(?:(\d{1,6})s?)?", stamp)
    start = sum(int(v or 0) * k for v, k in zip(m.groups(), (3600, 60, 1))) if m else 0
    return vid, float(start)


def _find_tool(env: str, name: str, *candidates: Path) -> str | None:
    """systemd user services do not get the login PATH, so look in the usual places too."""
    if os.environ.get(env):
        return os.environ[env]
    found = shutil.which(name)
    if found:
        return found
    return next((str(c) for c in candidates if c.is_file() and os.access(c, os.X_OK)), None)


def run_ytdlp(args: list[str], video_id: str, timeout: float) -> str:
    home = Path.home()
    exe = _find_tool("BUDDY_YTDLP", "yt-dlp", home / ".local/bin/yt-dlp")
    if not exe:
        raise RuntimeError("YouTube no está disponible en el servidor (falta yt-dlp)")
    nodes = sorted((home / ".local/share/mise/installs/node").glob("*/bin/node"), reverse=True)
    node = _find_tool("BUDDY_NODE", "node", *nodes)
    cmd = [exe, "--ignore-config", "--no-playlist", "--no-warnings", "--no-progress", "--socket-timeout", "10"]
    if node:
        cmd += ["--js-runtimes", f"node:{node}"]
    cmd += [*args, "--", f"https://www.youtube.com/watch?v={video_id}"]
    # Own process group: a timeout must also stop the ffmpeg that yt-dlp starts.
    proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, start_new_session=True)
    try:
        out, err = proc.communicate(timeout=timeout)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.communicate()
        raise RuntimeError("YouTube tardó demasiado; intenta de nuevo") from None
    if proc.returncode != 0:
        print(f"[buddy-relay] yt-dlp failed for {video_id}: {err.strip()[-400:]}", flush=True)
        low = err.lower()
        if "private video" in low or "sign in" in low or "age" in low and "confirm" in low:
            raise RuntimeError("YouTube no deja descargar ese video (privado o restringido)")
        if "unavailable" in low or "not available" in low:
            raise RuntimeError("Ese video no está disponible")
        raise RuntimeError("No se pudo descargar desde YouTube; prueba con otro video")
    return out


def _storyboards(formats: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """YouTube's own thumbnail sheets, small and large, so the page can show any moment without playing it."""
    out = []
    for f in formats:
        try:
            urls = [str(x["url"]) for x in f["fragments"]]
            board = {k: int(f[k]) for k in ("width", "height", "rows", "columns")} | {
                "interval": 1.0 / float(f["fps"]), "urls": urls}
        except (KeyError, TypeError, ValueError, ZeroDivisionError):
            continue
        safe = all(re.match(r"https://i\d*\.ytimg\.com/", u) for u in urls)
        if str(f.get("format_id", "")).startswith("sb") and urls and safe and min(board["width"], board["height"]) >= 80:
            out.append(board)
    out.sort(key=lambda b: b["width"])
    return out[:1] + out[-1:] if out else []


def _heat(raw: list[dict[str, Any]], duration: float, n: int = 3) -> tuple[list[float], list[float]]:
    """Returns the "most replayed" curve and the start times of its peaks.

    Everybody replays the opening, so the curve is scaled to the rest of the video."""
    heat = [max(0.0, float(h.get("value") or 0)) for h in raw][:200]
    edge = max(3, round(0.04 * len(heat)))
    body = heat[edge:-edge]
    top = max(body, default=0)
    if top <= 0:
        return [], []
    heat = [round(min(1.0, v / top), 3) for v in heat]
    typical = sorted(heat[edge:-edge])[len(body) // 2]
    step = duration / len(heat)
    gap = max(3, round(8 / step))
    peaks: list[int] = []
    for i in sorted(range(edge, len(heat) - edge), key=lambda i: -heat[i]):
        if len(peaks) == n or heat[i] < max(0.5, 1.25 * typical):
            break
        if heat[i] >= max(heat[i - 1 : i + 2]) and all(abs(i - j) >= gap for j in peaks):
            peaks.append(i)
    return heat, sorted(round(i * step, 1) for i in peaks)


def youtube_info(url: str) -> dict[str, Any]:
    vid, start = parse_youtube_url(url)
    info = json.loads(run_ytdlp(["--skip-download", "--print", "%(.{title,duration,is_live,heatmap,formats})j"], vid, 40))
    dur = float(info.get("duration") or 0)
    if info.get("is_live") or dur <= 0:
        raise RuntimeError("No se pueden usar transmisiones en vivo")
    # A video this short is seen whole at a glance: no need for shortcuts.
    heat, peaks = _heat((info.get("heatmap") or []) if dur > 30 else [], dur)
    return {
        "id": vid,
        "title": str(info.get("title") or "")[:140],
        "duration": dur,
        "start": min(start, max(0.0, dur - 1.0)),
        "boards": _storyboards(info.get("formats") or []),
        "heat": heat,
        "peaks": peaks,
    }


_ADPCM_ADJ = (-1, -1, -1, -1, 2, 4, 6, 8)
_ADPCM_STEP = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80, 88, 97,
    107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871,
    5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767,
)


def adpcm_encode(pcm: bytes) -> bytes:
    """s16le mono -> IMA ADPCM, low nibble first (decoder: main/plugins/messages/buddy_adpcm.h)."""
    samples = struct.unpack(f"<{len(pcm) // 2}h", pcm[: len(pcm) // 2 * 2])
    out = bytearray((len(samples) + 1) // 2)
    pred = idx = 0
    for i, v in enumerate(samples):
        step = _ADPCM_STEP[idx]
        diff = v - pred
        nib = 0
        if diff < 0:
            nib, diff = 8, -diff
        delta = step >> 3
        if diff >= step:
            nib |= 4
            diff -= step
            delta += step
        if diff >= step >> 1:
            nib |= 2
            diff -= step >> 1
            delta += step >> 1
        if diff >= step >> 2:
            nib |= 1
            delta += step >> 2
        pred = max(-32768, min(32767, pred - delta if nib & 8 else pred + delta))
        idx = max(0, min(88, idx + _ADPCM_ADJ[nib & 7]))
        out[i >> 1] |= nib << 4 if i & 1 else nib
    return bytes(out)


def extract_sound(src: Path, start: float, dur: float) -> bytes:
    """Mono 16 kHz PCM levelled for the board's small speaker; empty if there is nothing to hear."""
    cmd = ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error"]
    if start > 0.01:
        cmd += ["-ss", f"{start:.2f}"]
    cmd += [
        "-i", str(src), "-t", f"{dur:.2f}", "-map", "0:a:0", "-vn", "-sn", "-dn",
        "-af", "highpass=f=120,loudnorm=I=-15:TP=-2:LRA=7",
        "-ac", "1", "-ar", str(BMJ_SOUND_RATE), "-f", "s16le", "-",
    ]
    res = subprocess.run(cmd, capture_output=True, timeout=30)
    if res.returncode != 0:
        return b""
    pcm = res.stdout[: int(dur * BMJ_SOUND_RATE) * 2]
    n = len(pcm) // 2
    if n < BMJ_SOUND_RATE // 10 or max(map(abs, struct.unpack(f"<{n}h", pcm[: n * 2]))) < 300:
        return b""
    return pcm


def pack_bmj(
    frames: list[bytes], width: int, height: int, fps_x10: int, loop: bool, sound_pcm: bytes = b""
) -> bytes:
    if not frames:
        raise RuntimeError("No JPEG frames produced")
    frame_count = len(frames)
    flags = BMJ_FLAG_LOOP if (loop and frame_count > 1) else 0
    sound = b""
    if sound_pcm:
        # Boards with older firmware ignore both the flag and the trailing block.
        flags |= BMJ_FLAG_SOUND
        sound = b"AUD1" + struct.pack("<I", len(sound_pcm) // 2) + adpcm_encode(sound_pcm)
    header = struct.pack(BMJ_HEADER_FMT, BMJ_MAGIC, width, height, fps_x10, frame_count, flags, 0)
    table_size = frame_count * struct.calcsize(BMJ_ENTRY_FMT)
    offset = len(header) + table_size
    entries = []
    for raw in frames:
        entries.append(struct.pack(BMJ_ENTRY_FMT, offset, len(raw)))
        offset += len(raw)
    return b"".join([header, *entries, *frames, sound])


def safe_suffix(filename: str) -> str:
    suffix = Path(filename or "").suffix.lower()
    return suffix if re.fullmatch(r"\.[a-z0-9]{1,7}", suffix) else ".bin"


def transcode_to_bmj(
    src_path: Path,
    out_bmj: Path,
    out_preview_base: Path,
    trim_start: float = 0.0,
    trim_dur: float = 4.0,
    sound: bool = False,
) -> dict[str, Any]:
    """Transcodes photo / GIF / video into compact .bmj + web preview (.jpg or .mp4)."""
    meta = probe_media(src_path)
    is_animated = meta["is_animated"]
    is_gif = meta["is_gif"]

    crop_expr = "crop='min(iw,ih)':'min(iw,ih)'"

    with tempfile.TemporaryDirectory(prefix="buddy_bmj_") as td:
        tmp = Path(td)
        if not is_animated:
            w = h = 288
            jpg_path = tmp / "still.jpg"
            cmd = [
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
                "-i", str(src_path),
                "-frames:v", "1",
                "-vf", f"{crop_expr},scale={w}:{h}:flags=lanczos",
                "-pix_fmt", "yuvj420p",
                "-q:v", "5",
                str(jpg_path),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=25)
            if r.returncode != 0 or not jpg_path.exists():
                raise RuntimeError(f"ffmpeg photo failed: {r.stderr.strip()[:160]}")
            frame_bytes = jpg_path.read_bytes()
            bmj_data = pack_bmj([frame_bytes], w, h, fps_x10=0, loop=False)
            out_bmj.write_bytes(bmj_data)

            preview_path = out_preview_base.with_suffix(".jpg")
            cmd_prev = [
                "ffmpeg", "-y", "-hide_banner", "-loglevel", "error",
                "-i", str(src_path),
                "-frames:v", "1",
                "-vf", f"{crop_expr},scale=420:420:flags=lanczos",
                "-pix_fmt", "yuvj420p",
                "-q:v", "4",
                str(preview_path),
            ]
            subprocess.run(cmd_prev, capture_output=True, text=True, timeout=20, check=True)
            return {
                "kind": "photo",
                "w": w,
                "h": h,
                "frames": 1,
                "fps_x10": 0,
                "size": len(bmj_data),
                "sound": False,
                "preview_name": preview_path.name,
            }

        # Animated GIF or short video -> 240x240 @ 10 FPS (or 8 FPS if needed to stay compact)
        w = h = 240
        start = max(0.0, float(trim_start))
        dur = min(MAX_VIDEO_DUR_S, max(0.5, float(trim_dur)))
        if meta["duration"] > 0.2:
            if start >= meta["duration"] - 0.2:
                start = 0.0
            dur = min(dur, max(0.5, meta["duration"] - start))

        pcm = extract_sound(src_path, start, dur) if sound and meta["has_audio"] else b""

        attempts = [
            (10, 8),
            (10, 12),
            (10, 16),
            (8, 16),
            (8, 20),
        ]
        bmj_data = b""
        used_fps = 10
        used_frames = 0
        for fps, qv in attempts:
            fdir = tmp / f"f_{fps}_{qv}"
            fdir.mkdir(exist_ok=True)
            vf = f"fps={fps},{crop_expr},scale={w}:{h}:flags=lanczos"
            cmd = ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error"]
            if start > 0.01:
                cmd += ["-ss", f"{start:.2f}"]
            cmd += [
                "-i", str(src_path),
                "-t", f"{dur:.2f}",
                "-an", "-sn", "-dn",
                "-vf", vf,
                "-pix_fmt", "yuvj420p",
                "-q:v", str(qv),
                "-frames:v", "50",
                str(fdir / "frame_%04d.jpg"),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=45)
            if r.returncode != 0:
                raise RuntimeError(f"ffmpeg video failed: {r.stderr.strip()[:160]}")
            frame_files = sorted(fdir.glob("frame_*.jpg"))
            if not frame_files:
                raise RuntimeError("No se pudieron extraer cuadros del video/GIF")
            frames = [p.read_bytes() for p in frame_files]
            candidate = pack_bmj(frames, w, h, fps_x10=fps * 10, loop=(len(frames) > 1), sound_pcm=pcm)
            bmj_data = candidate
            used_fps = fps
            used_frames = len(frames)
            if len(candidate) <= MAX_BMJ_TARGET_BYTES:
                break

        if len(bmj_data) > MAX_BMJ_HARD_BYTES:
            raise RuntimeError("El clip quedó muy pesado incluso comprimido; prueba 3-4 segundos")

        out_bmj.write_bytes(bmj_data)

        # Compact H.264 MP4 preview for iOS/Android PWA history
        preview_path = out_preview_base.with_suffix(".mp4")
        cmd_prev = ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error"]
        if start > 0.01:
            cmd_prev += ["-ss", f"{start:.2f}"]
        cmd_prev += [
            "-i", str(src_path),
            "-t", f"{dur:.2f}",
            *(["-c:a", "aac", "-b:a", "96k", "-ac", "1", "-ar", "44100"] if pcm else ["-an"]),
            "-sn", "-dn",
            "-vf", f"fps=15,{crop_expr},scale=360:360:flags=lanczos",
            "-c:v", "libx264", "-preset", "veryfast", "-crf", "26",
            "-pix_fmt", "yuv420p", "-movflags", "+faststart",
            str(preview_path),
        ]
        r_prev = subprocess.run(cmd_prev, capture_output=True, text=True, timeout=45)
        preview_name = preview_path.name if (r_prev.returncode == 0 and preview_path.exists()) else ""
        if not preview_name:
            # Fallback to first frame as JPG preview
            fb = out_preview_base.with_suffix(".jpg")
            fb.write_bytes(frames[0])
            preview_name = fb.name

        kind = "photo" if used_frames == 1 else ("gif" if is_gif else "video")
        return {
            "kind": kind,
            "w": w,
            "h": h,
            "frames": used_frames,
            "fps_x10": (used_fps * 10) if used_frames > 1 else 0,
            "size": len(bmj_data),
            "sound": bool(pcm),
            "preview_name": preview_name,
        }


def parse_app_image(binary: bytes) -> tuple[str, str]:
    """Version and build id (first 16 hex of the ELF SHA-256) from an ESP-IDF app image."""
    if len(binary) < 64 * 1024 or binary[0] != 0xE9 or struct.unpack_from("<I", binary, 32)[0] != 0xABCD5432:
        raise ValueError("Not an ESP-IDF app image")
    version = binary[48:80].split(b"\0", 1)[0].decode("ascii", "replace")
    return version, binary[176:208].hex()[:16]


def parse_state(header: str | None) -> dict[str, str]:
    out: dict[str, str] = {}
    for part in (header or "")[:400].split(";"):
        k, _, v = part.partition("=")
        if k in STATE_KEYS and STATE_RE.match(v):
            out[k] = v
    return out


class RelayStore:
    def __init__(self, data_dir: Path, secrets_cfg: dict[str, Any], public_base_url: str) -> None:
        self.data_dir = data_dir
        self.media_dir = data_dir / "media"
        self.ota_dir = data_dir / "ota" / "companion"
        self.media_dir.mkdir(parents=True, exist_ok=True)
        self.ota_dir.mkdir(parents=True, exist_ok=True)

        self.secrets = secrets_cfg
        self.public_base_url = public_base_url.rstrip("/")

        self.token_to_device: dict[str, str] = {}
        for dev_id, info in self.secrets.get("devices", {}).items():
            self.token_to_device[info["token"]] = dev_id

        self.lock = threading.Lock()
        self.cond = threading.Condition(self.lock)
        self.rev = 1
        # Drafts live in memory; whatever a previous run left behind is unreachable.
        self.drafts: dict[str, dict[str, Any]] = {}
        self.yt_previews: dict[str, dict[str, Any]] = {}   # one per person
        self.jobs = threading.BoundedSemaphore(MAX_MEDIA_JOBS)
        for f in self.media_dir.glob(f"{DRAFT_PREFIX}*"):
            f.unlink(missing_ok=True)

        self.db_path = data_dir / "relay.db"
        self.conn = sqlite3.connect(str(self.db_path), check_same_thread=False)
        self.conn.row_factory = sqlite3.Row
        with self.lock:
            self.conn.execute("PRAGMA journal_mode=WAL")
            self.conn.execute("PRAGMA synchronous=NORMAL")
            self.conn.execute(
                """
                CREATE TABLE IF NOT EXISTS messages (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    from_id TEXT NOT NULL,
                    to_id TEXT NOT NULL,
                    kind TEXT NOT NULL,
                    text TEXT NOT NULL DEFAULT '',
                    media_bmj TEXT NOT NULL DEFAULT '',
                    media_preview TEXT NOT NULL DEFAULT '',
                    media_w INTEGER NOT NULL DEFAULT 0,
                    media_h INTEGER NOT NULL DEFAULT 0,
                    media_frames INTEGER NOT NULL DEFAULT 0,
                    media_fps_x10 INTEGER NOT NULL DEFAULT 0,
                    media_size INTEGER NOT NULL DEFAULT 0,
                    created_at REAL NOT NULL,
                    seen_at REAL,
                    reaction TEXT NOT NULL DEFAULT '',
                    reacted_at REAL
                )
                """
            )
            cols = {c["name"] for c in self.conn.execute("PRAGMA table_info(messages)")}
            if "media_sound" not in cols:
                self.conn.execute("ALTER TABLE messages ADD COLUMN media_sound INTEGER NOT NULL DEFAULT 0")
            self.conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_messages_to_id ON messages(to_id, id DESC)"
            )
            self.conn.execute(
                """
                CREATE TABLE IF NOT EXISTS device_state (
                    dev_id TEXT PRIMARY KEY,
                    last_seen REAL NOT NULL,
                    state TEXT NOT NULL DEFAULT '{}'
                )
                """
            )
            self.conn.execute(
                """
                CREATE TABLE IF NOT EXISTS fw_log (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    dev_id TEXT NOT NULL,
                    at REAL NOT NULL,
                    fw TEXT NOT NULL,
                    app TEXT NOT NULL,
                    ok TEXT NOT NULL,
                    last TEXT NOT NULL
                )
                """
            )
            self.conn.commit()
        self.ota_manifest = self._load_manifest()

    def _load_manifest(self) -> dict[str, Any]:
        try:
            return json.loads((self.ota_dir / "manifest.json").read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}

    def note_device(self, dev_id: str, state: dict[str, str]) -> None:
        """Remember when a board was last here, what it runs, and every change of firmware."""
        now = time.time()
        with self.lock:
            row = self.conn.execute("SELECT state FROM device_state WHERE dev_id = ?", (dev_id,)).fetchone()
            old = json.loads(row["state"]) if row else {}
            new = state or old   # an older firmware sends nothing: keep what we knew
            self.conn.execute(
                "INSERT INTO device_state (dev_id, last_seen, state) VALUES (?, ?, ?) "
                "ON CONFLICT(dev_id) DO UPDATE SET last_seen = excluded.last_seen, state = excluded.state",
                (dev_id, now, json.dumps(new)),
            )
            if state and any(old.get(k) != new.get(k) for k in ("app", "ok", "last")):
                self.conn.execute(
                    "INSERT INTO fw_log (dev_id, at, fw, app, ok, last) VALUES (?, ?, ?, ?, ?, ?)",
                    (dev_id, now, *(new.get(k, "") for k in ("fw", "app", "ok", "last"))),
                )
            self.conn.commit()

    def fleet_status(self) -> dict[str, Any]:
        with self.lock:
            devices = {
                r["dev_id"]: {"last_seen": int(r["last_seen"]), **json.loads(r["state"])}
                for r in self.conn.execute("SELECT * FROM device_state")
            }
            log = [dict(r) for r in self.conn.execute("SELECT * FROM fw_log ORDER BY id DESC LIMIT 20")]
            published = {k: self.ota_manifest.get(k) for k in ("version", "app", "notes", "size", "updated_at")}
        return {"now": int(time.time()), "devices": devices, "published": published, "log": log}

    def auth_device(self, auth_header: str | None) -> str | None:
        if not auth_header or not auth_header.startswith("Bearer "):
            return None
        tok = auth_header[7:].strip()
        for expected_tok, dev_id in self.token_to_device.items():
            if secrets.compare_digest(tok, expected_tok):
                return dev_id
        return None

    def auth_web(self, token: str | None) -> dict[str, Any] | None:
        if not token:
            return None
        for expected_tok, info in self.secrets.get("web_tokens", {}).items():
            if secrets.compare_digest(token, expected_tok):
                out = dict(info)
                out["token"] = expected_tok
                return out
        return None

    def auth_admin(self, auth_header: str | None) -> bool:
        if not auth_header or not auth_header.startswith("Bearer "):
            return False
        tok = auth_header[7:].strip()
        expected = self.secrets.get("admin_token", "")
        return bool(expected) and secrets.compare_digest(tok, expected)

    def device_display_name(self, dev_id: str) -> str:
        return self.secrets.get("devices", {}).get(dev_id, {}).get("display_name", dev_id)

    def device_qr_url(self, dev_id: str) -> str:
        wt = self.secrets.get("devices", {}).get(dev_id, {}).get("web_token", "")
        return f"{self.public_base_url}/u/{wt}" if wt else self.public_base_url

    def _row_to_device_dict(self, row: sqlite3.Row) -> dict[str, Any]:
        return {
            "id": row["id"],
            "from_id": row["from_id"],
            "from": self.device_display_name(row["from_id"]),
            "kind": row["kind"],
            "text": row["text"],
            "has_media": bool(row["media_bmj"]),
            "media_w": row["media_w"],
            "media_h": row["media_h"],
            "frames": row["media_frames"],
            "fps_x10": row["media_fps_x10"],
            "media_size": row["media_size"],
            "created_at": int(row["created_at"]),
            "seen": row["seen_at"] is not None,
        }

    def _row_to_web_dict(self, row: sqlite3.Row, viewer_id: str, web_token: str) -> dict[str, Any]:
        preview_url = ""
        preview_is_video = False
        if row["media_preview"]:
            preview_url = f"/api/web/preview/{row['media_preview']}?t={urllib.parse.quote(web_token)}"
            preview_is_video = row["media_preview"].endswith(".mp4")
        return {
            "id": row["id"],
            "from_id": row["from_id"],
            "to_id": row["to_id"],
            "from_name": self.device_display_name(row["from_id"]),
            "to_name": self.device_display_name(row["to_id"]),
            "outgoing": row["from_id"] == viewer_id,
            "kind": row["kind"],
            "text": row["text"],
            "preview_url": preview_url,
            "preview_is_video": preview_is_video,
            "sound": bool(row["media_sound"]),
            "media_size": row["media_size"],
            "frames": row["media_frames"],
            "fps_x10": row["media_fps_x10"],
            "created_at": int(row["created_at"]),
            "seen_at": int(row["seen_at"]) if row["seen_at"] else 0,
        }

    def _device_status_locked(self, dev_id: str) -> dict[str, Any]:
        dev_info = self.secrets["devices"][dev_id]
        row = self.conn.execute(
            "SELECT * FROM messages WHERE to_id = ? ORDER BY id DESC LIMIT 1",
            (dev_id,),
        ).fetchone()
        unread = self.conn.execute(
            "SELECT COUNT(*) FROM messages WHERE to_id = ? AND seen_at IS NULL",
            (dev_id,),
        ).fetchone()[0]
        latest_id = row["id"] if row else 0
        sig = f"{latest_id}:{unread}:{self.rev}"
        fw = self.ota_manifest.get("app", "") if dev_id == OTA_DEVICE else ""
        return {
            **({"fw": fw} if fw else {}),
            "device": dev_id,
            "name": dev_info["display_name"],
            "partner_name": dev_info["partner_name"],
            "sig": sig,
            "latest_id": latest_id,
            "unread": int(unread),
            "qr_url": self.device_qr_url(dev_id),
            "latest": self._row_to_device_dict(row) if row else None,
        }

    def poll_device(self, dev_id: str, prev_sig: str, wait_s: float) -> dict[str, Any]:
        wait_s = max(0.0, min(55.0, wait_s))
        deadline = time.monotonic() + wait_s
        with self.cond:
            status = self._device_status_locked(dev_id)
            while prev_sig and status["sig"] == prev_sig:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    break
                self.cond.wait(timeout=rem)
                status = self._device_status_locked(dev_id)
            return status

    def list_device_messages(self, dev_id: str, limit: int = 8) -> list[dict[str, Any]]:
        limit = max(1, min(16, limit))
        with self.lock:
            rows = self.conn.execute(
                "SELECT * FROM messages WHERE to_id = ? ORDER BY id DESC LIMIT ?",
                (dev_id, limit),
            ).fetchall()
            return [self._row_to_device_dict(r) for r in rows]

    def get_media_path_for_device(self, dev_id: str, msg_id: int) -> Path | None:
        with self.lock:
            row = self.conn.execute(
                "SELECT media_bmj FROM messages WHERE id = ? AND (to_id = ? OR from_id = ?)",
                (msg_id, dev_id, dev_id),
            ).fetchone()
            if not row or not row["media_bmj"]:
                return None
            p = self.media_dir / row["media_bmj"]
            return p if p.exists() else None

    def ack_message(self, dev_id: str, msg_id: int, seen: bool) -> dict[str, Any] | None:
        now = time.time()
        with self.cond:
            row = self.conn.execute(
                "SELECT * FROM messages WHERE id = ? AND to_id = ?",
                (msg_id, dev_id),
            ).fetchone()
            if not row:
                return None
            if seen and row["seen_at"] is None:
                self.conn.execute("UPDATE messages SET seen_at = ? WHERE id = ?", (now, msg_id))
                self.conn.commit()
                self.rev += 1
                self.cond.notify_all()
            updated = self.conn.execute("SELECT * FROM messages WHERE id = ?", (msg_id,)).fetchone()
            return self._row_to_device_dict(updated)

    def make_draft(self, owner: str, src: Path, trim_start: float, trim_dur: float, sound: bool = False) -> dict[str, Any]:
        """Crops and compresses `src` into a private draft. The caller owns (and deletes) `src`."""
        draft_id = secrets.token_hex(12)
        out_bmj = self.media_dir / f"{DRAFT_PREFIX}{draft_id}.bmj"
        prev_base = self.media_dir / f"{DRAFT_PREFIX}{draft_id}_prev"
        try:
            info = transcode_to_bmj(
                src, out_bmj, prev_base, trim_start=trim_start, trim_dur=trim_dur, sound=sound
            )
        except BaseException:
            for f in self.media_dir.glob(f"{DRAFT_PREFIX}{draft_id}*"):
                f.unlink(missing_ok=True)
            raise
        draft = {**info, "id": draft_id, "owner": owner, "bmj_name": out_bmj.name, "created": time.time()}
        with self.lock:
            self._expire_drafts_locked()
            mine = sorted((d for d in self.drafts.values() if d["owner"] == owner), key=lambda d: d["created"])
            for old in mine[: max(0, len(mine) - MAX_DRAFTS_PER_USER + 1)]:
                self._drop_draft_locked(old["id"])
            self.drafts[draft_id] = draft
        return draft

    def make_youtube_draft(self, owner: str, url: str, start: float, dur: float, sound: bool = False) -> dict[str, Any]:
        vid, _ = parse_youtube_url(url)
        if not (math.isfinite(start) and math.isfinite(dur)):
            raise ValueError("Tiempo inválido")
        start = max(0.0, start)
        dur = min(MAX_VIDEO_DUR_S, max(0.5, dur))
        fmt = "bv*[height<=480]/b[height<=480]/bv*/b"
        if sound:
            fmt = "bv*[height<=480]+ba/b[height<=480]/bv*+ba/b/" + fmt
        with tempfile.TemporaryDirectory(prefix="buddy_yt_") as td:
            run_ytdlp(
                [
                    "-f", fmt,
                    "--download-sections", f"*{start:.2f}-{start + dur:.2f}",
                    "--force-keyframes-at-cuts",
                    "-o", f"{td}/clip.%(ext)s",
                ],
                vid,
                75,
            )
            clips = [f for f in Path(td).glob("clip.*") if f.suffix not in (".part", ".ytdl")]
            if not clips:
                raise RuntimeError("Ese momento del video no existe; elige otro inicio")
            return self.make_draft(owner, clips[0], 0.0, dur, sound)

    def make_youtube_preview(self, owner: str, url: str) -> str:
        """Small copy of a whole video, only for choosing the moment: many music videos refuse to play embedded."""
        vid, _ = parse_youtube_url(url)
        with self.lock:
            self._expire_drafts_locked()
            cur = self.yt_previews.get(owner)
            if cur and cur["vid"] == vid:
                return cur["name"]
        name = f"{DRAFT_PREFIX}{secrets.token_hex(12)}_yt.mp4"
        with tempfile.TemporaryDirectory(prefix="buddy_yt_") as td:
            run_ytdlp(
                [
                    "-f", "bv*[height<=240][fps<=30][vcodec^=avc1]+ba[ext=m4a]/18/b[height<=360][ext=mp4]",
                    "--match-filter", f"duration<={MAX_YT_PREVIEW_S}",
                    "--max-filesize", "80M",
                    "-N", "4",
                    "--merge-output-format", "mp4",
                    "--postprocessor-args", "Merger:-movflags +faststart",
                    "-o", f"{td}/full.%(ext)s",
                ],
                vid,
                75,
            )
            full = Path(td) / "full.mp4"
            if not full.exists():
                raise RuntimeError("Ese video es muy largo para reproducirlo aquí; elige con las imágenes")
            shutil.copyfile(full, self.media_dir / name)
        with self.lock:
            old = self.yt_previews.pop(owner, None)
            if old:
                (self.media_dir / old["name"]).unlink(missing_ok=True)
            self.yt_previews[owner] = {"vid": vid, "name": name, "created": time.time()}
        return name

    def discard_draft(self, owner: str, draft_id: str) -> None:
        with self.lock:
            if self.drafts.get(draft_id, {}).get("owner") == owner:
                self._drop_draft_locked(draft_id)

    def _drop_draft_locked(self, draft_id: str) -> None:
        d = self.drafts.pop(draft_id)
        for name in (d["bmj_name"], d["preview_name"]):
            if name:
                (self.media_dir / name).unlink(missing_ok=True)

    def _expire_drafts_locked(self) -> None:
        limit = time.time() - DRAFT_TTL_S
        for d in [d for d in self.drafts.values() if d["created"] < limit]:
            self._drop_draft_locked(d["id"])
        for owner in [o for o, v in self.yt_previews.items() if v["created"] < limit]:
            (self.media_dir / self.yt_previews.pop(owner)["name"]).unlink(missing_ok=True)

    def may_view_preview(self, viewer: str, name: str) -> bool:
        """A draft is only visible to the person preparing it."""
        if not name.startswith(DRAFT_PREFIX):
            return True
        with self.lock:
            if self.yt_previews.get(viewer, {}).get("name") == name:
                return True
            return any(d["owner"] == viewer and d["preview_name"] == name for d in self.drafts.values())

    def create_message(
        self,
        from_id: str,
        to_id: str,
        text: str,
        media_bytes: bytes | None = None,
        media_filename: str = "",
        trim_start: float = 0.0,
        trim_dur: float = 4.0,
        draft_id: str = "",
    ) -> dict[str, Any]:
        clean_text = " ".join((text or "").replace("\r", " ").replace("\n", " ").split())[:MAX_TEXT_CHARS]
        if not clean_text and not media_bytes and not draft_id:
            raise ValueError("Escribe un mensaje o adjunta una foto/GIF/video")

        if media_bytes and not draft_id:
            if len(media_bytes) > MAX_FORM_BYTES:
                raise ValueError("El archivo supera el límite de 25 MB")
            with tempfile.NamedTemporaryFile(prefix="buddy_up_", suffix=safe_suffix(media_filename)) as tf:
                tf.write(media_bytes)
                tf.flush()
                draft_id = self.make_draft(from_id, Path(tf.name), trim_start, trim_dur)["id"]

        kind = "text"
        media_bmj = ""
        media_preview = ""
        media_w = media_h = media_frames = media_fps_x10 = media_size = media_sound = 0

        if draft_id:
            with self.lock:
                self._expire_drafts_locked()
                info = self.drafts.get(draft_id)
                if not info or info["owner"] != from_id:
                    raise ValueError("El archivo preparado ya no está; adjúntalo de nuevo")
                del self.drafts[draft_id]
            stem = f"{int(time.time())}_{secrets.token_hex(6)}"
            media_bmj = f"{stem}.bmj"
            media_preview = f"{stem}_prev{Path(info['preview_name']).suffix}"
            os.replace(self.media_dir / info["bmj_name"], self.media_dir / media_bmj)
            os.replace(self.media_dir / info["preview_name"], self.media_dir / media_preview)
            kind = info["kind"]
            media_w = info["w"]
            media_h = info["h"]
            media_frames = info["frames"]
            media_fps_x10 = info["fps_x10"]
            media_size = info["size"]
            media_sound = int(info["sound"])

        now = time.time()
        with self.cond:
            cur = self.conn.execute(
                """
                INSERT INTO messages (
                    from_id, to_id, kind, text,
                    media_bmj, media_preview, media_w, media_h,
                    media_frames, media_fps_x10, media_size, media_sound, created_at
                ) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
                """,
                (
                    from_id, to_id, kind, clean_text,
                    media_bmj, media_preview, media_w, media_h,
                    media_frames, media_fps_x10, media_size, media_sound, now,
                ),
            )
            msg_id = int(cur.lastrowid)
            self._prune_old_locked()
            self.conn.commit()
            self.rev += 1
            self.cond.notify_all()
            row = self.conn.execute("SELECT * FROM messages WHERE id = ?", (msg_id,)).fetchone()
            return dict(row)

    def _prune_old_locked(self) -> None:
        rows = self.conn.execute(
            "SELECT id, media_bmj, media_preview FROM messages ORDER BY id DESC LIMIT -1 OFFSET ?",
            (MAX_HISTORY_PER_PAIR,),
        ).fetchall()
        for r in rows:
            for fname in (r["media_bmj"], r["media_preview"]):
                if fname:
                    try:
                        (self.media_dir / fname).unlink(missing_ok=True)
                    except OSError:
                        pass
            self.conn.execute("DELETE FROM messages WHERE id = ?", (r["id"],))

    def poll_web_history(self, web_info: dict[str, Any], prev_sig: str, wait_s: float) -> dict[str, Any]:
        wait_s = max(0.0, min(30.0, wait_s))
        deadline = time.monotonic() + wait_s
        viewer_id = web_info["from_id"]
        web_token = web_info["token"]
        with self.cond:
            sig = str(self.rev)
            while prev_sig and sig == prev_sig:
                rem = deadline - time.monotonic()
                if rem <= 0:
                    break
                self.cond.wait(timeout=rem)
                sig = str(self.rev)
            rows = self.conn.execute(
                "SELECT * FROM messages ORDER BY id DESC LIMIT ?",
                (MAX_HISTORY_PER_PAIR,),
            ).fetchall()
            items = [self._row_to_web_dict(r, viewer_id, web_token) for r in rows]
            return {
                "sig": sig,
                "from_id": viewer_id,
                "from_name": web_info["from_name"],
                "to_id": web_info["to_id"],
                "to_name": web_info["to_name"],
                "messages": items,
            }

    def publish_ota(self, version: str, notes: str, binary: bytes) -> dict[str, Any]:
        built, app = parse_app_image(binary)
        if OTA_DEVICE_MARK not in binary:
            raise ValueError(f"This firmware was not built with the {OTA_DEVICE} profile")
        if version and version != built:
            raise ValueError(f"The image says it is {built}, not {version}")
        sha256 = hashlib.sha256(binary).hexdigest()
        bin_path = self.ota_dir / "buddy_os.bin"
        tmp_bin = self.ota_dir / "buddy_os.bin.tmp"
        tmp_bin.write_bytes(binary)
        os.replace(tmp_bin, bin_path)

        manifest = {
            "version": built,
            "app": app,
            "url": f"{self.public_base_url}/ota/companion/buddy_os.bin",
            "sha256": sha256,
            "size": len(binary),
            "notes": notes.strip(),
            "updated_at": int(time.time()),
        }
        tmp_man = self.ota_dir / "manifest.json.tmp"
        tmp_man.write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        os.replace(tmp_man, self.ota_dir / "manifest.json")
        with self.cond:
            self.ota_manifest = manifest
            self.rev += 1            # a board waiting in a poll hears about it now
            self.cond.notify_all()
        return manifest

    def withdraw_ota(self) -> None:
        for name in ("manifest.json", "buddy_os.bin"):
            (self.ota_dir / name).unlink(missing_ok=True)
        with self.cond:
            self.ota_manifest = {}
            self.rev += 1
            self.cond.notify_all()


def load_webapp_template() -> str:
    return (SCRIPT_DIR / "webapp.html").read_text(encoding="utf-8")


def load_logo_svg() -> bytes:
    candidates = [
        SCRIPT_DIR / "buddyos-icon.svg",
        REPO_ROOT / "assets" / "logo" / "buddyos-icon.svg",
    ]
    for p in candidates:
        if p.exists():
            return p.read_bytes()
    return (
        b'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 128 128">'
        b'<rect x="9" y="19" width="98" height="98" rx="23" fill="#000" stroke="#2E2B25" stroke-width="4"/>'
        b'<circle cx="40" cy="68" r="14" fill="#F4F0E6"/><circle cx="76" cy="68" r="14" fill="#F4F0E6"/>'
        b"</svg>"
    )


def make_handler(store: RelayStore):
    webapp_html = load_webapp_template()
    logo_svg = load_logo_svg()

    class RelayHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        # Headers and body go in two writes; on a kept-alive connection Nagle would hold back the second.
        disable_nagle_algorithm = True

        def log_message(self, fmt: str, *args: Any) -> None:
            sys.stdout.write(f"[buddy-relay] {self.address_string()} - {fmt % args}\n")
            sys.stdout.flush()

        def _send_bytes(self, status: int, data: bytes, ctype: str, extra_headers: dict[str, str] | None = None) -> None:
            if status >= 400:
                self.close_connection = True
            self.send_response(status)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(data)))
            self.send_header("X-Content-Type-Options", "nosniff")
            self.send_header("Referrer-Policy", "no-referrer")
            if self.close_connection:
                self.send_header("Connection", "close")
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            self.wfile.write(data)

        def _send_json(self, status: int, obj: Any) -> None:
            raw = json.dumps(obj, ensure_ascii=False, separators=(",", ":")).encode("utf-8")
            self._send_bytes(status, raw, "application/json; charset=utf-8", {"Cache-Control": "no-store"})

        def _send_file(self, path: Path, ctype: str, cache: str = "private, max-age=3600") -> None:
            if not path.exists() or not path.is_file():
                self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                return
            headers = {"Cache-Control": cache, "Accept-Ranges": "bytes"}
            # Safari only plays <video> from servers that answer byte ranges.
            m = re.fullmatch(r"bytes=(\d*)-(\d*)", self.headers.get("Range", ""))
            if m and (m.group(1) or m.group(2)):
                size = path.stat().st_size
                first = int(m.group(1)) if m.group(1) else max(0, size - int(m.group(2)))
                last = min(size - 1, int(m.group(2))) if m.group(1) and m.group(2) else size - 1
                if first >= size or first > last:
                    self._send_bytes(HTTPStatus.REQUESTED_RANGE_NOT_SATISFIABLE, b"", ctype, {"Content-Range": f"bytes */{size}"})
                    return
                # A player jumping around a long video asks for "the rest" every time: answer in pieces.
                last = min(last, first + MAX_RANGE_BYTES - 1)
                with path.open("rb") as fh:
                    fh.seek(first)
                    part = fh.read(last - first + 1)
                headers["Content-Range"] = f"bytes {first}-{last}/{size}"
                self._send_bytes(HTTPStatus.PARTIAL_CONTENT, part, ctype, headers)
                return
            self._send_bytes(HTTPStatus.OK, path.read_bytes(), ctype, headers)

        def _read_body(self, limit: int) -> bytes:
            try:
                clen = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                raise ValueError("Invalid Content-Length")
            if clen < 0 or clen > limit:
                raise ValueError(f"Body size out of range ({clen})")
            return self.rfile.read(clen) if clen else b""

        def _stream_body_to(self, out: Any, limit: int) -> int:
            try:
                left = clen = int(self.headers.get("Content-Length", "0"))
            except ValueError:
                raise ValueError("Invalid Content-Length") from None
            if clen <= 0:
                raise ValueError("El archivo llegó vacío")
            if clen > limit:
                raise ValueError(f"El archivo supera el límite de {limit // (1024 * 1024)} MB")
            while left:
                chunk = self.rfile.read(min(left, 256 * 1024))
                if not chunk:
                    raise ValueError("La subida se cortó; intenta de nuevo")
                out.write(chunk)
                left -= len(chunk)
            return clen

        def _handle_draft_post(self, path: str, qs: dict[str, list[str]], web_info: dict[str, Any]) -> None:
            """Upload or YouTube link -> private compressed draft with its preview."""
            owner = web_info["from_id"]

            def num(raw: Any, default: float) -> float:
                try:
                    v = float(raw)
                except (TypeError, ValueError):
                    return default
                return v if math.isfinite(v) else default

            try:
                if path == "/api/web/draft":
                    with tempfile.NamedTemporaryFile(
                        prefix="buddy_up_", suffix=safe_suffix(qs.get("name", [""])[0])
                    ) as tf:
                        source_size = self._stream_body_to(tf, MAX_UPLOAD_BYTES)
                        tf.flush()
                        with store.jobs:
                            draft = store.make_draft(
                                owner,
                                Path(tf.name),
                                num(qs.get("trim_start", ["0"])[0], 0.0),
                                num(qs.get("trim_dur", ["4"])[0], 4.0),
                                qs.get("sound", ["0"])[0] == "1",
                            )
                else:
                    obj = json.loads(self._read_body(4096).decode("utf-8") or "{}")
                    if not isinstance(obj, dict):
                        raise ValueError("Solicitud inválida")
                    if path == "/api/web/draft/discard":
                        store.discard_draft(owner, str(obj.get("draft_id", "")))
                        self._send_json(HTTPStatus.OK, {"ok": True})
                        return
                    url = str(obj.get("url", ""))
                    if path == "/api/web/youtube/info":
                        with store.jobs:
                            info = youtube_info(url)
                        self._send_json(HTTPStatus.OK, info)
                        return
                    if path == "/api/web/youtube/preview":
                        with store.jobs:
                            name = store.make_youtube_preview(owner, url)
                        prev = f"/api/web/preview/{name}?t={urllib.parse.quote(web_info['token'])}"
                        self._send_json(HTTPStatus.OK, {"url": prev})
                        return
                    source_size = 0
                    with store.jobs:
                        draft = store.make_youtube_draft(
                            owner, url, num(obj.get("start"), 0.0), num(obj.get("dur"), 4.0), obj.get("sound") is True
                        )
                prev = f"/api/web/preview/{draft['preview_name']}?t={urllib.parse.quote(web_info['token'])}"
                self._send_json(
                    HTTPStatus.OK,
                    {
                        "draft_id": draft["id"],
                        "kind": draft["kind"],
                        "preview_url": prev,
                        "preview_is_video": draft["preview_name"].endswith(".mp4"),
                        "source_size": source_size,
                        "media_size": draft["size"],
                        "sound": draft["sound"],
                    },
                )
            except ValueError as e:
                self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(e)})
            except RuntimeError as e:
                self._send_json(HTTPStatus.UNPROCESSABLE_ENTITY, {"error": str(e)})
            except (OSError, subprocess.SubprocessError) as e:
                print(f"[buddy-relay] draft failed: {e!r}", flush=True)
                self._send_json(HTTPStatus.UNPROCESSABLE_ENTITY, {"error": "No se pudo procesar el archivo"})

        def do_GET(self) -> None:
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)

            if path == "/health":
                self._send_json(HTTPStatus.OK, {"ok": True, "service": "buddy-relay"})
                return

            if path == "/":
                html = (
                    "<!doctype html><html lang='es'><head><meta charset='utf-8'>"
                    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                    "<title>BuddyOS Relay</title><style>"
                    "body{background:#000;color:#F4F0E6;font-family:system-ui,sans-serif;display:grid;place-items:center;min-height:100vh;margin:0;padding:24px;text-align:center}"
                    ".card{background:#141311;border:1px solid #2E2B25;border-radius:24px;padding:28px;max-width:380px}"
                    "p{color:#8E897F;line-height:1.5}"
                    "</style></head><body><div class='card'>"
                    "<img src='/assets/icon.svg' width='68' height='68' alt='BuddyOS'>"
                    "<h2>BuddyOS Mensajes</h2>"
                    "<p>Escanea el código QR en tu BuddyOS para abrir tu link privado.</p>"
                    "</div></body></html>"
                ).encode("utf-8")
                self._send_bytes(HTTPStatus.OK, html, "text/html; charset=utf-8")
                return

            if path == "/assets/icon.svg":
                self._send_bytes(HTTPStatus.OK, logo_svg, "image/svg+xml", {"Cache-Control": "public, max-age=86400"})
                return

            # Pull OTA, only for the board itself: the image can carry private content
            if path in ("/ota/companion/manifest.json", "/ota/companion/buddy_os.bin"):
                if store.auth_device(self.headers.get("Authorization")) != OTA_DEVICE:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                name = path.rsplit("/", 1)[1]
                ctype = "application/json; charset=utf-8" if name.endswith(".json") else "application/octet-stream"
                self._send_file(store.ota_dir / name, ctype, "private, no-store")
                return

            if path == "/api/fleet":
                if not store.auth_admin(self.headers.get("Authorization")):
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                self._send_json(HTTPStatus.OK, store.fleet_status())
                return

            # Web PWA magic link: /u/<token> and /u/<token>/manifest.webmanifest
            if path.startswith("/u/"):
                parts = path.strip("/").split("/")
                if len(parts) == 2:
                    web_info = store.auth_web(parts[1])
                    if not web_info:
                        self._send_json(HTTPStatus.FORBIDDEN, {"error": "invalid_link"})
                        return
                    boot = json.dumps(
                        {
                            "token": web_info["token"],
                            "from_id": web_info["from_id"],
                            "from_name": web_info["from_name"],
                            "to_id": web_info["to_id"],
                            "to_name": web_info["to_name"],
                        },
                        ensure_ascii=False,
                    )
                    # Reload template on disk if dev-editing, fallback to cached
                    try:
                        tpl = load_webapp_template()
                    except OSError:
                        tpl = webapp_html
                    page = tpl.replace("__BUDDY_BOOT_JSON__", boot).replace("__WEB_TOKEN__", web_info["token"])
                    self._send_bytes(
                        HTTPStatus.OK,
                        page.encode("utf-8"),
                        "text/html; charset=utf-8",
                        {"Cache-Control": "no-store"},
                    )
                    return
                if len(parts) == 3 and parts[2] == "manifest.webmanifest":
                    web_info = store.auth_web(parts[1])
                    if not web_info:
                        self._send_json(HTTPStatus.FORBIDDEN, {"error": "invalid_link"})
                        return
                    manifest = {
                        "name": f"BuddyOS · {web_info['from_name']} y {web_info['to_name']}",
                        "short_name": "BuddyOS",
                        "start_url": f"/u/{web_info['token']}",
                        "display": "standalone",
                        "background_color": "#000000",
                        "theme_color": "#000000",
                        "icons": [
                            {"src": "/assets/icon.svg", "sizes": "any", "type": "image/svg+xml", "purpose": "any"}
                        ],
                    }
                    self._send_bytes(
                        HTTPStatus.OK,
                        json.dumps(manifest, ensure_ascii=False).encode("utf-8"),
                        "application/manifest+json; charset=utf-8",
                        {"Cache-Control": "no-store"},
                    )
                    return

            # Web history long-poll
            if path == "/api/web/history":
                web_info = store.auth_web(self.headers.get("X-Web-Token") or (qs.get("t", [""])[0]))
                if not web_info:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                prev_sig = qs.get("sig", [""])[0]
                try:
                    wait_s = float(qs.get("wait", ["0"])[0])
                except ValueError:
                    wait_s = 0.0
                data = store.poll_web_history(web_info, prev_sig=prev_sig, wait_s=wait_s)
                self._send_json(HTTPStatus.OK, data)
                return

            # Web preview file
            if path.startswith("/api/web/preview/"):
                web_info = store.auth_web(self.headers.get("X-Web-Token") or (qs.get("t", [""])[0]))
                if not web_info:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                fname = path.split("/")[-1]
                if not FILENAME_RE.match(fname):
                    self._send_json(HTTPStatus.BAD_REQUEST, {"error": "bad_name"})
                    return
                if not store.may_view_preview(web_info["from_id"], fname):
                    self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                    return
                ctype = mimetypes.guess_type(fname)[0] or "application/octet-stream"
                self._send_file(store.media_dir / fname, ctype, "private, max-age=86400")
                return

            # Device API: /api/poll, /api/messages, /api/media/<id>.bmj
            if path == "/api/poll":
                dev_id = store.auth_device(self.headers.get("Authorization"))
                if not dev_id:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                store.note_device(dev_id, parse_state(self.headers.get("X-Buddy-State")))
                prev_sig = qs.get("sig", [""])[0]
                try:
                    wait_s = float(qs.get("wait", ["0"])[0])
                except ValueError:
                    wait_s = 0.0
                data = store.poll_device(dev_id, prev_sig=prev_sig, wait_s=wait_s)
                self._send_json(HTTPStatus.OK, data)
                return

            if path == "/api/messages":
                dev_id = store.auth_device(self.headers.get("Authorization"))
                if not dev_id:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                try:
                    limit = int(qs.get("limit", ["8"])[0])
                except ValueError:
                    limit = 8
                items = store.list_device_messages(dev_id, limit=limit)
                self._send_json(HTTPStatus.OK, {"messages": items})
                return

            m_media = re.match(r"^/api/media/(\d+)\.bmj$", path)
            if m_media:
                dev_id = store.auth_device(self.headers.get("Authorization"))
                if not dev_id:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                msg_id = int(m_media.group(1))
                fpath = store.get_media_path_for_device(dev_id, msg_id)
                if not fpath:
                    self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                    return
                self._send_file(fpath, "application/octet-stream", "private, max-age=86400")
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})

        def do_POST(self) -> None:
            parsed = urllib.parse.urlsplit(self.path)
            path = parsed.path
            qs = urllib.parse.parse_qs(parsed.query)

            if path in ("/api/web/draft", "/api/web/draft/discard", "/api/web/youtube/info",
                        "/api/web/youtube/preview", "/api/web/youtube/draft"):
                web_info = store.auth_web(self.headers.get("X-Web-Token"))
                if not web_info:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                self._handle_draft_post(path, qs, web_info)
                return

            # Web send message
            if path == "/api/web/send":
                web_info = store.auth_web(self.headers.get("X-Web-Token") or (qs.get("t", [""])[0]))
                if not web_info:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                ctype = self.headers.get("Content-Type", "")
                try:
                    body = self._read_body(MAX_FORM_BYTES + 256 * 1024)
                    text = ""
                    media_bytes = None
                    media_filename = ""
                    trim_start = 0.0
                    trim_dur = 4.0
                    draft_id = ""
                    if ctype.startswith("multipart/form-data"):
                        fields, files = parse_multipart(ctype, body)
                        text = fields.get("text", "")
                        try:
                            trim_start = float(fields.get("trim_start", "0") or "0")
                        except ValueError:
                            trim_start = 0.0
                        try:
                            trim_dur = float(fields.get("trim_dur", "4") or "4")
                        except ValueError:
                            trim_dur = 4.0
                        if "media" in files and files["media"][2]:
                            media_filename, _, media_bytes = files["media"]
                    elif "application/json" in ctype:
                        obj = json.loads(body.decode("utf-8") or "{}")
                        text = str(obj.get("text", ""))
                        draft_id = str(obj.get("draft_id", ""))
                    else:
                        raise ValueError("Unsupported Content-Type")

                    row = store.create_message(
                        from_id=web_info["from_id"],
                        to_id=web_info["to_id"],
                        text=text,
                        media_bytes=media_bytes,
                        media_filename=media_filename,
                        trim_start=trim_start,
                        trim_dur=trim_dur,
                        draft_id=draft_id,
                    )
                    self._send_json(HTTPStatus.OK, {"ok": True, "id": row["id"], "kind": row["kind"], "media_size": row["media_size"]})
                except ValueError as e:
                    self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(e)})
                except Exception as e:
                    self._send_json(HTTPStatus.UNPROCESSABLE_ENTITY, {"error": str(e)})
                return

            # Device ack ("reaction" from older firmware is ignored)
            m_ack = re.match(r"^/api/messages/(\d+)/ack$", path)
            if m_ack:
                dev_id = store.auth_device(self.headers.get("Authorization"))
                if not dev_id:
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                try:
                    body = self._read_body(2048)
                    obj = json.loads(body.decode("utf-8") or "{}")
                    seen = bool(obj.get("seen", True))
                    updated = store.ack_message(dev_id, int(m_ack.group(1)), seen=seen)
                    if not updated:
                        self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})
                        return
                    self._send_json(HTTPStatus.OK, {"ok": True, "message": updated})
                except ValueError as e:
                    self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(e)})
                return

            if path == "/ota/companion/withdraw":
                if not store.auth_admin(self.headers.get("Authorization")):
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                store.withdraw_ota()
                self._send_json(HTTPStatus.OK, {"ok": True})
                return

            # Admin publish OTA for companion
            if path == "/ota/companion/publish":
                if not store.auth_admin(self.headers.get("Authorization")):
                    self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                    return
                try:
                    body = self._read_body(8 * 1024 * 1024)
                    version = qs.get("version", [""])[0]
                    notes = qs.get("notes", [""])[0]
                    manifest = store.publish_ota(version, notes, body)
                    self._send_json(HTTPStatus.OK, manifest)
                except ValueError as e:
                    self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(e)})
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "not_found"})

    return RelayHandler


def parse_bind(spec: str) -> tuple[str, int]:
    host, port_s = spec.rsplit(":", 1)
    return host, int(port_s)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="BuddyOS Relay Server")
    parser.add_argument(
        "--bind",
        action="append",
        default=[],
        help="Listen address host:port (repeatable; default 127.0.0.1:8788)",
    )
    parser.add_argument(
        "--data-dir",
        default=str(Path.home() / ".local" / "share" / "buddy-relay"),
        help="Persistent SQLite, media & OTA directory",
    )
    parser.add_argument(
        "--secrets-file",
        default=str(Path.home() / ".config" / "buddy-relay" / "secrets.json"),
        help="Private device/web/admin tokens file (mode 0600)",
    )
    parser.add_argument(
        "--public-url",
        default="https://buddy.example.com",
        help="Public HTTPS base URL for QR links & OTA manifests",
    )
    parser.add_argument(
        "--print-links",
        action="store_true",
        help="Initialize secrets if needed, print magic URLs, and exit",
    )
    args = parser.parse_args(argv)

    secrets_cfg = load_or_create_secrets(Path(args.secrets_file))
    if args.print_links:
        base = args.public_url.rstrip("/")
        for dev_id, info in secrets_cfg["devices"].items():
            print(f"{dev_id} ({info['display_name']} -> {info['partner_name']}): {base}/u/{info['web_token']}")
        return 0

    binds = [parse_bind(b) for b in (args.bind or ["127.0.0.1:8788"])]
    store = RelayStore(Path(args.data_dir), secrets_cfg, args.public_url)
    handler_cls = make_handler(store)

    servers: list[ThreadingHTTPServer] = []
    threads: list[threading.Thread] = []

    for host, port in binds:
        srv = ThreadingHTTPServer((host, port), handler_cls)
        srv.daemon_threads = True
        servers.append(srv)
        t = threading.Thread(target=srv.serve_forever, kwargs={"poll_interval": 0.5}, daemon=True)
        t.start()
        threads.append(t)
        print(f"[buddy-relay] Listening on http://{host}:{port}", flush=True)

    stop_evt = threading.Event()

    def _on_signal(signum: int, _frame: Any) -> None:
        print(f"[buddy-relay] Signal {signum} received, shutting down...", flush=True)
        stop_evt.set()

    signal.signal(signal.SIGTERM, _on_signal)
    signal.signal(signal.SIGINT, _on_signal)

    try:
        while not stop_evt.is_set():
            stop_evt.wait(1.0)
    finally:
        for srv in servers:
            srv.shutdown()
            srv.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
