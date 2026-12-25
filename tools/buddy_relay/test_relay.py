#!/usr/bin/env python3
import http.client
import json
import math
import shutil
import struct
import subprocess
import tempfile
import threading
import time
import unittest
from http.server import ThreadingHTTPServer
from pathlib import Path
from unittest import mock

import server as relay


class TestBuddyRelay(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory(prefix="buddy_relay_test_")
        self.base = Path(self.tmp.name)
        self.secrets = relay.load_or_create_secrets(self.base / "secrets.json")
        self.store = relay.RelayStore(self.base / "data", self.secrets, "https://buddy.example.com")
        handler_cls = relay.make_handler(self.store)
        self.srv = ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
        self.port = self.srv.server_address[1]
        self.thread = threading.Thread(target=self.srv.serve_forever, kwargs={"poll_interval": 0.1}, daemon=True)
        self.thread.start()

    def tearDown(self) -> None:
        self.srv.shutdown()
        self.srv.server_close()
        self.tmp.cleanup()

    def _req(self, method: str, path: str, body: bytes | None = None, headers: dict[str, str] | None = None):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=15)
        try:
            conn.request(method, path, body=body, headers=headers or {})
            resp = conn.getresponse()
            data = resp.read()
            return resp.status, dict(resp.getheaders()), data
        finally:
            conn.close()

    def _multipart(self, fields: dict[str, str], files: dict[str, tuple[str, str, bytes]]):
        boundary = "----BuddyTestBoundary12345"
        parts: list[bytes] = []
        for k, v in fields.items():
            parts.append(
                f"--{boundary}\r\nContent-Disposition: form-data; name=\"{k}\"\r\n\r\n{v}\r\n".encode("utf-8")
            )
        for k, (fname, ctype, raw) in files.items():
            parts.append(
                f"--{boundary}\r\nContent-Disposition: form-data; name=\"{k}\"; filename=\"{fname}\"\r\n"
                f"Content-Type: {ctype}\r\n\r\n".encode("utf-8") + raw + b"\r\n"
            )
        parts.append(f"--{boundary}--\r\n".encode("utf-8"))
        return f"multipart/form-data; boundary={boundary}", b"".join(parts)

    def test_health_and_auth(self) -> None:
        st, _, data = self._req("GET", "/health")
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(data)["ok"])

        st, _, _ = self._req("GET", "/api/poll")
        self.assertEqual(st, 401)

        st, _, _ = self._req("GET", "/api/poll", headers={"Authorization": "Bearer wrong"})
        self.assertEqual(st, 401)

    def test_text_message_poll_wakeup_and_seen(self) -> None:
        wav_tok = self.secrets["devices"]["companion"]["token"]
        owner_web = self.secrets["devices"]["minivaldo"]["web_token"]

        # Initial poll for companion
        st, _, data = self._req("GET", "/api/poll?wait=0", headers={"Authorization": f"Bearer {wav_tok}"})
        self.assertEqual(st, 200)
        p0 = json.loads(data)
        self.assertEqual(p0["name"], "Companion")
        self.assertEqual(p0["partner_name"], "Owner")
        self.assertEqual(p0["latest_id"], 0)
        self.assertIn("/u/", p0["qr_url"])

        # Start long-poll in background and send message from Owner -> Companion
        poll_out: dict[str, object] = {}

        def _poll():
            t0 = time.monotonic()
            s, _, d = self._req(
                "GET",
                f"/api/poll?wait=10&sig={p0['sig']}",
                headers={"Authorization": f"Bearer {wav_tok}"},
            )
            poll_out["status"] = s
            poll_out["data"] = json.loads(d)
            poll_out["dt"] = time.monotonic() - t0

        th = threading.Thread(target=_poll)
        th.start()
        time.sleep(0.15)

        msg_text = "¡Hola Companion! ¿Vamos por un café con piñón?"
        st, _, send_data = self._req(
            "POST",
            "/api/web/send",
            body=json.dumps({"text": msg_text}).encode("utf-8"),
            headers={"X-Web-Token": owner_web, "Content-Type": "application/json"},
        )
        self.assertEqual(st, 200)
        sent = json.loads(send_data)
        self.assertEqual(sent["kind"], "text")

        th.join(timeout=5)
        self.assertEqual(poll_out["status"], 200)
        self.assertLess(poll_out["dt"], 3.0)
        p1 = poll_out["data"]
        self.assertEqual(p1["unread"], 1)
        self.assertEqual(p1["latest"]["text"], msg_text)
        self.assertEqual(p1["latest"]["from"], "Owner")

        # Device ack (older firmware also sends a reaction, which is ignored)
        st, _, ack_data = self._req(
            "POST",
            f"/api/messages/{sent['id']}/ack",
            body=json.dumps({"seen": True, "reaction": "heart"}).encode("utf-8"),
            headers={"Authorization": f"Bearer {wav_tok}", "Content-Type": "application/json"},
        )
        self.assertEqual(st, 200)
        self.assertTrue(json.loads(ack_data)["message"]["seen"])
        self.assertNotIn("reaction", json.loads(ack_data)["message"])

        # Verify web history reflects seen
        st, _, h_data = self._req("GET", "/api/web/history?wait=0", headers={"X-Web-Token": owner_web})
        self.assertEqual(st, 200)
        hist = json.loads(h_data)["messages"]
        self.assertEqual(len(hist), 1)
        self.assertGreater(hist[0]["seen_at"], 0)

    def test_photo_and_video_transcode_bmj(self) -> None:
        wav_tok = self.secrets["devices"]["companion"]["token"]
        owner_web = self.secrets["devices"]["minivaldo"]["web_token"]

        # Generate a 400x300 PNG photo with ffmpeg
        png_path = self.base / "sample.png"
        subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi", "-i", "testsrc=size=400x300:duration=0.1", "-frames:v", "1", str(png_path)],
            check=True,
        )
        ct, body = self._multipart({"text": "Foto linda"}, {"media": ("foto.png", "image/png", png_path.read_bytes())})
        st, _, data = self._req("POST", "/api/web/send", body=body, headers={"X-Web-Token": owner_web, "Content-Type": ct})
        self.assertEqual(st, 200, data.decode("utf-8", errors="replace"))
        r_photo = json.loads(data)
        self.assertEqual(r_photo["kind"], "photo")

        # Download .bmj and validate header + JPEG SOI/EOI
        st, _, bmj = self._req("GET", f"/api/media/{r_photo['id']}.bmj", headers={"Authorization": f"Bearer {wav_tok}"})
        self.assertEqual(st, 200)
        magic, w, h, fps_x10, nframes, flags, _ = struct.unpack(relay.BMJ_HEADER_FMT, bmj[:16])
        self.assertEqual(magic, b"BMJ1")
        self.assertEqual((w, h, nframes), (288, 288, 1))
        off, sz = struct.unpack(relay.BMJ_ENTRY_FMT, bmj[16:24])
        jpg = bmj[off : off + sz]
        self.assertTrue(jpg.startswith(b"\xff\xd8") and jpg.endswith(b"\xff\xd9"))

        # Generate a 2.5 s MP4 video with ffmpeg
        mp4_path = self.base / "clip.mp4"
        subprocess.run(
            ["ffmpeg", "-y", "-loglevel", "error", "-f", "lavfi", "-i", "testsrc2=size=320x240:duration=2.5:rate=24", "-c:v", "libx264", "-pix_fmt", "yuv420p", str(mp4_path)],
            check=True,
        )
        ct, body = self._multipart(
            {"text": "Clip corto", "trim_start": "0", "trim_dur": "2.5"},
            {"media": ("clip.mp4", "video/mp4", mp4_path.read_bytes())},
        )
        st, _, data = self._req("POST", "/api/web/send", body=body, headers={"X-Web-Token": owner_web, "Content-Type": ct})
        self.assertEqual(st, 200, data.decode("utf-8", errors="replace"))
        r_vid = json.loads(data)
        self.assertEqual(r_vid["kind"], "video")
        self.assertLessEqual(r_vid["media_size"], relay.MAX_BMJ_HARD_BYTES)

        st, _, bmj_v = self._req("GET", f"/api/media/{r_vid['id']}.bmj", headers={"Authorization": f"Bearer {wav_tok}"})
        self.assertEqual(st, 200)
        magic, w, h, fps_x10, nframes, flags, _ = struct.unpack(relay.BMJ_HEADER_FMT, bmj_v[:16])
        self.assertEqual(magic, b"BMJ1")
        self.assertEqual((w, h), (240, 240))
        self.assertGreaterEqual(nframes, 15)
        self.assertTrue(flags & relay.BMJ_FLAG_LOOP)

    def test_pwa_and_companion_ota(self) -> None:
        wav_web = self.secrets["devices"]["companion"]["web_token"]
        st, _, html = self._req("GET", f"/u/{wav_web}")
        self.assertEqual(st, 200)
        self.assertIn("Companion", html.decode("utf-8"))
        self.assertIn("Owner", html.decode("utf-8"))

        st, _, man = self._req("GET", f"/u/{wav_web}/manifest.webmanifest")
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(man)["start_url"], f"/u/{wav_web}")

        # OTA publish requires admin token
        fake_bin = self._app_image("0.6.0", b"\x11")
        st, _, _ = self._req("POST", "/ota/companion/publish?version=0.6.0", body=fake_bin)
        self.assertEqual(st, 401)

        admin_tok = self.secrets["admin_token"]
        st, _, pub = self._req(
            "POST",
            "/ota/companion/publish?version=0.6.0&notes=Prueba",
            body=fake_bin,
            headers={"Authorization": f"Bearer {admin_tok}"},
        )
        self.assertEqual(st, 200)
        pub_j = json.loads(pub)
        self.assertEqual(pub_j["version"], "0.6.0")
        self.assertEqual(pub_j["url"], "https://buddy.example.com/ota/companion/buddy_os.bin")

        self.assertEqual(pub_j["app"], "11" * 8)

        # Only the board itself may read it: not the public, nor the other board, nor the web page
        own = {"Authorization": f"Bearer {self.secrets['devices']['companion']['token']}"}
        other = {"Authorization": f"Bearer {self.secrets['devices']['minivaldo']['token']}"}
        web = {"Authorization": f"Bearer {wav_web}"}
        for path in ("/ota/companion/manifest.json", "/ota/companion/buddy_os.bin"):
            for headers in ({}, other, web):
                self.assertEqual(self._req("GET", path, headers=headers)[0], 401)

        st, _, mget = self._req("GET", "/ota/companion/manifest.json", headers=own)
        self.assertEqual(st, 200)
        self.assertEqual(json.loads(mget)["sha256"], pub_j["sha256"])

        st, _, bget = self._req("GET", "/ota/companion/buddy_os.bin", headers=own)
        self.assertEqual(st, 200)
        self.assertEqual(bget, fake_bin)

    def _app_image(self, version: str, build: bytes, mark: bytes = b"Companion-Setup") -> bytes:
        img = bytearray(b"\xe9" + b"\xab" * (70 * 1024))
        struct.pack_into("<I", img, 32, 0xABCD5432)
        img[48:80] = version.encode().ljust(32, b"\0")
        img[176:208] = build * 32
        img[1000:1000 + len(mark)] = mark
        return bytes(img)

    def _publish(self, img: bytes, query: str = "") -> int:
        admin = {"Authorization": f"Bearer {self.secrets['admin_token']}"}
        return self._req("POST", f"/ota/companion/publish{query}", body=img, headers=admin)[0]

    def test_ota_rejects_wrong_images(self) -> None:
        self.assertEqual(self._publish(b"\xe9" + b"\xab" * (70 * 1024)), 400)
        self.assertEqual(self._publish(self._app_image("0.6.0", b"\x01", b"BuddyOS-Setup")), 400)
        self.assertEqual(self._publish(self._app_image("0.6.0", b"\x01"), "?version=0.6.1"), 400)
        self.assertFalse((self.store.ota_dir / "manifest.json").exists())

    def test_ota_announced_in_poll_and_fleet_status(self) -> None:
        def dev(name: str, state: str = "") -> dict[str, str]:
            h = {"Authorization": f"Bearer {self.secrets['devices'][name]['token']}"}
            return {**h, "X-Buddy-State": state} if state else h

        admin = {"Authorization": f"Bearer {self.secrets['admin_token']}"}
        p0 = json.loads(self._req("GET", "/api/poll", headers=dev("companion", "fw=0.5.8;app=aa;ok=1;usb=1;evil=<b>"))[2])
        self.assertNotIn("fw", p0)

        # A board already waiting hears about the new version at once
        out: dict[str, object] = {}

        def _poll() -> None:
            t0 = time.monotonic()
            out["data"] = json.loads(self._req("GET", f"/api/poll?wait=10&sig={p0['sig']}", headers=dev("companion"))[2])
            out["dt"] = time.monotonic() - t0

        th = threading.Thread(target=_poll)
        th.start()
        time.sleep(0.2)
        self.assertEqual(self._publish(self._app_image("0.6.0", b"\x22")), 200)
        th.join(timeout=5)
        self.assertEqual(out["data"]["fw"], "22" * 8)
        self.assertLess(out["dt"], 3)
        self.assertNotIn("fw", json.loads(self._req("GET", "/api/poll", headers=dev("minivaldo"))[2]))

        # Survives a restart, and the status shows each change of firmware once
        self.assertEqual(relay.RelayStore(self.base / "data", self.secrets, "https://x").ota_manifest["app"], "22" * 8)
        for _ in range(2):
            self._req("GET", "/api/poll", headers=dev("companion", "fw=0.6.0;app=2222;ok=1;last=rollback:1"))
        self.assertEqual(self._req("GET", "/api/fleet")[0], 401)
        self.assertEqual(self._req("GET", "/api/fleet", headers=dev("companion"))[0], 401)
        fleet = json.loads(self._req("GET", "/api/fleet", headers=admin)[2])
        self.assertEqual(fleet["devices"]["companion"]["fw"], "0.6.0")
        self.assertNotIn("evil", fleet["devices"]["companion"])
        self.assertLess(fleet["now"] - fleet["devices"]["companion"]["last_seen"], 5)
        self.assertEqual([e["fw"] for e in fleet["log"]], ["0.6.0", "0.5.8"])

        self.assertEqual(self._req("POST", "/ota/companion/withdraw")[0], 401)
        self.assertEqual(self._req("POST", "/ota/companion/withdraw", headers=admin)[0], 200)
        self.assertNotIn("fw", json.loads(self._req("GET", "/api/poll", headers=dev("companion"))[2]))

    def _clip(self, name: str, *args: str) -> bytes:
        out = self.base / name
        subprocess.run(["ffmpeg", "-y", "-v", "error", "-f", "lavfi", *args, str(out)], check=True)
        return out.read_bytes()

    def test_draft_is_private_until_sent(self) -> None:
        owner = self.secrets["devices"]["minivaldo"]["web_token"]
        companion = self.secrets["devices"]["companion"]["web_token"]
        dev = {"Authorization": f"Bearer {self.secrets['devices']['companion']['token']}"}
        # A phone recording: portrait webm without a duration in its header
        raw = self._clip("rec.webm", "-i", "testsrc=s=360x640:r=30:d=3", "-c:v", "libvpx", "-live", "1")

        st, _, _ = self._req("POST", "/api/web/draft?name=rec.webm", body=raw)
        self.assertEqual(st, 401)
        st, _, data = self._req("POST", "/api/web/draft?name=rec.webm&trim_dur=5", body=raw, headers={"X-Web-Token": owner})
        self.assertEqual(st, 200, data)
        d = json.loads(data)
        self.assertEqual((d["kind"], d["source_size"], d["preview_is_video"]), ("video", len(raw), True))
        self.assertLessEqual(d["media_size"], relay.MAX_BMJ_HARD_BYTES)

        # Nothing published yet, and only its author can see it
        _, _, msgs = self._req("GET", "/api/messages", headers=dev)
        self.assertEqual(json.loads(msgs)["messages"], [])
        prev = d["preview_url"].split("?")[0]
        self.assertEqual(self._req("GET", prev, headers={"X-Web-Token": owner})[0], 200)
        self.assertEqual(self._req("GET", prev, headers={"X-Web-Token": companion})[0], 404)
        full = self._req("GET", prev, headers={"X-Web-Token": owner})[2]
        for rng, want in (("bytes=0-1", full[:2]), ("bytes=10-", full[10:]), ("bytes=-5", full[-5:])):
            st, hd, part = self._req("GET", prev, headers={"X-Web-Token": owner, "Range": rng})
            self.assertEqual((st, part), (206, want))
            self.assertTrue(hd["Content-Range"].endswith(f"/{len(full)}"))
        self.assertEqual(self._req("GET", prev, headers={"X-Web-Token": owner, "Range": f"bytes={len(full)}-"})[0], 416)
        body = json.dumps({"text": "", "draft_id": d["draft_id"]}).encode()
        hdr = {"Content-Type": "application/json"}
        self.assertEqual(self._req("POST", "/api/web/send", body=body, headers={"X-Web-Token": companion, **hdr})[0], 400)

        st, _, sent = self._req("POST", "/api/web/send", body=body, headers={"X-Web-Token": owner, **hdr})
        self.assertEqual(st, 200, sent)
        st, _, bmj = self._req("GET", f"/api/media/{json.loads(sent)['id']}.bmj", headers=dev)
        self.assertEqual((st, bmj[:4], len(bmj)), (200, b"BMJ1", d["media_size"]))
        self.assertEqual(self._req("POST", "/api/web/send", body=body, headers={"X-Web-Token": owner, **hdr})[0], 400)
        self.assertEqual(list(self.store.media_dir.glob("draft_*")), [])

    def test_draft_cleanup_and_bad_files(self) -> None:
        h = {"X-Web-Token": self.secrets["devices"]["minivaldo"]["web_token"]}
        png = self._clip("a.png", "-i", "testsrc=s=300x200", "-frames:v", "1")
        ids = []
        for _ in range(relay.MAX_DRAFTS_PER_USER + 1):
            st, _, data = self._req("POST", "/api/web/draft?name=a.png", body=png, headers=h)
            self.assertEqual(st, 200, data)
            ids.append(json.loads(data)["draft_id"])
        self.assertEqual(set(self.store.drafts), set(ids[1:]))
        self._req("POST", "/api/web/draft/discard", body=json.dumps({"draft_id": ids[-1]}).encode(), headers=h)
        self.assertNotIn(ids[-1], self.store.drafts)
        for d in self.store.drafts.values():
            d["created"] = 0
        st, _, _ = self._req("POST", "/api/web/draft?name=x.mp4", body=b"not a video", headers=h)
        self.assertEqual(st, 422)
        st, _, _ = self._req("POST", "/api/web/send", body=json.dumps({"draft_id": ids[1]}).encode(),
                             headers={**h, "Content-Type": "application/json"})
        self.assertEqual(st, 400)
        self.assertEqual(list(self.store.media_dir.iterdir()), [])

    def test_upload_limit(self) -> None:
        h = {"X-Web-Token": self.secrets["devices"]["minivaldo"]["web_token"], "Content-Length": str(relay.MAX_UPLOAD_BYTES + 1)}
        st, _, data = self._req("POST", "/api/web/draft?name=a.mp4", headers=h)
        self.assertEqual(st, 400)
        self.assertIn("95 MB", json.loads(data)["error"])

    def test_video_sound(self) -> None:
        h = {"X-Web-Token": self.secrets["devices"]["minivaldo"]["web_token"], "Content-Type": "application/json"}
        dev = {"Authorization": f"Bearer {self.secrets['devices']['companion']['token']}"}
        av = ("-i", "testsrc=s=320x240:r=30:d=6", "-f", "lavfi", "-i")
        enc = ("-pix_fmt", "yuv420p", "-c:a", "aac", "-shortest")
        clip = self._clip("av.mp4", *av, "sine=f=700:d=6", *enc)
        mute = self._clip("mute.mp4", *av, "anullsrc=d=6", *enc)

        def send(raw: bytes, query: str) -> tuple[dict, bytes]:
            st, _, data = self._req("POST", f"/api/web/draft?name=a.mp4&trim_start=1&trim_dur=3&{query}", body=raw, headers=h)
            self.assertEqual(st, 200, data)
            d = json.loads(data)
            _, _, sent = self._req("POST", "/api/web/send", body=json.dumps({"draft_id": d["draft_id"]}).encode(), headers=h)
            return d, self._req("GET", f"/api/media/{json.loads(sent)['id']}.bmj", headers=dev)[2]

        def parse(bmj: bytes) -> tuple[int, bytes]:
            _, _, _, _, count, flags, _ = struct.unpack_from("<4sHHHHHH", bmj)
            off, size = struct.unpack_from("<II", bmj, 16 + 8 * (count - 1))
            return flags, bmj[off + size :]

        for raw, query in ((clip, "sound=0"), (clip, ""), (mute, "sound=1")):
            d, bmj = send(raw, query)
            self.assertEqual((d["sound"], parse(bmj)), (False, (relay.BMJ_FLAG_LOOP, b"")))

        d, bmj = send(clip, "sound=1")
        flags, block = parse(bmj)
        self.assertTrue(d["sound"])
        self.assertEqual(flags, relay.BMJ_FLAG_LOOP | relay.BMJ_FLAG_SOUND)
        samples = struct.unpack_from("<4sI", block)[1]
        self.assertEqual((block[:4], len(block)), (b"AUD1", 8 + (samples + 1) // 2))
        self.assertAlmostEqual(samples / relay.BMJ_SOUND_RATE, 3.0, delta=0.1)
        hist = json.loads(self._req("GET", "/api/web/history", headers=h)[2])["messages"]
        self.assertEqual([m["sound"] for m in hist], [True, False, False, False])

    @unittest.skipUnless(shutil.which("gcc"), "needs gcc")
    def test_adpcm_matches_firmware_decoder(self) -> None:
        pcm = [int(12000 * math.sin(i * 0.3) + 6000 * math.sin(i * 0.031)) for i in range(16001)]
        (self.base / "in").write_bytes(relay.adpcm_encode(struct.pack(f"<{len(pcm)}h", *pcm)))
        src = self.base / "d.c"
        src.write_text(
            '#include <stdio.h>\n#include "buddy_adpcm.h"\n'
            "int main(void){buddy_adpcm_t s={0};int c;while((c=getchar())!=EOF)for(int k=0;k<2;k++){"
            "int16_t v=buddy_adpcm_decode(&s,(c>>(4*k))&15);fwrite(&v,2,1,stdout);}return 0;}"
        )
        inc = relay.REPO_ROOT / "main" / "plugins" / "messages"
        subprocess.run(["gcc", "-Wall", "-Werror", f"-I{inc}", str(src), "-o", str(self.base / "d")], check=True)
        out = subprocess.run([str(self.base / "d")], input=(self.base / "in").read_bytes(), capture_output=True).stdout
        got = struct.unpack(f"<{len(out) // 2}h", out)[: len(pcm)]
        noise = sum((a - b) ** 2 for a, b in zip(pcm, got)) or 1
        self.assertGreater(10 * math.log10(sum(a * a for a in pcm) / noise), 20)

    def test_old_database_gets_sound_column(self) -> None:
        self.store.conn.execute("ALTER TABLE messages DROP COLUMN media_sound")
        self.store.conn.commit()
        again = relay.RelayStore(self.base / "data", self.secrets, "https://x")
        self.assertEqual(again.create_message("minivaldo", "companion", "hola")["media_sound"], 0)

    def test_youtube_urls(self) -> None:
        vid = "jNQXAC9IVRw"
        for url, start in [
            (f"https://www.youtube.com/watch?v={vid}", 0),
            (f"youtu.be/{vid}?si=abc&t=75", 75),
            (f"https://m.youtube.com/watch?app=desktop&v={vid}&t=1m05s", 65),
            (f"https://youtube.com/shorts/{vid}?feature=share", 0),
            (f"https://www.youtube.com/live/{vid}?t=1h2m3s", 3723),
        ]:
            self.assertEqual(relay.parse_youtube_url(url), (vid, start), url)
        for url in ["", "hola", "https://evil.com/watch?v=" + vid, f"https://youtube.com.evil.com/watch?v={vid}",
                    "https://youtu.be/--exec=id", "https://www.youtube.com/@canal", "http://[bad"]:
            with self.assertRaises(ValueError, msg=url):
                relay.parse_youtube_url(url)

    def test_youtube_clip_flow(self) -> None:
        h = {"X-Web-Token": self.secrets["devices"]["minivaldo"]["web_token"]}
        clip = self._clip("yt.mp4", "-i", "testsrc=s=854x480:r=30:d=3", "-pix_fmt", "yuv420p")
        calls = []

        def fake(args, vid, timeout):
            calls.append((args, vid))
            if "--skip-download" in args:
                heat = [{"value": v} for v in [1.0] + [0.1] * 49 + [0.9] + [0.2] * 49]
                sheet = {"format_id": "sb1", "width": 160, "height": 90, "rows": 5, "columns": 5, "fps": 0.5}
                return json.dumps({"title": "Gatos", "duration": 120, "is_live": False, "heatmap": heat, "formats": [
                    {**sheet, "fragments": [{"url": "https://i.ytimg.com/sb/a/M0.jpg"}]},
                    {**sheet, "fragments": [{"url": "https://evil.com/M0.jpg"}]},
                    {"format_id": "18", "url": "x"}]})
            Path(args[args.index("-o") + 1].replace("%(ext)s", "mp4")).write_bytes(clip)
            return ""

        with mock.patch.object(relay, "run_ytdlp", fake):
            url = "https://youtu.be/jNQXAC9IVRw?t=30"
            st, _, data = self._req("POST", "/api/web/youtube/info", body=json.dumps({"url": url}).encode(), headers=h)
            info = json.loads(data)
            self.assertEqual((st, info["start"], info["peaks"]), (200, 30, [60.0]))
            self.assertEqual({u for b in info["boards"] for u in b["urls"]}, {"https://i.ytimg.com/sb/a/M0.jpg"})
            self.assertEqual(info["boards"][0]["interval"], 2)
            st, _, data = self._req("POST", "/api/web/youtube/draft",
                                    body=json.dumps({"url": url, "start": 30, "dur": 3}).encode(), headers=h)
            self.assertEqual((st, json.loads(data)["kind"]), (200, "video"), data)
        self.assertIn("*30.00-33.00", calls[-1][0])

        # Whole-video copy for videos that refuse to play embedded: private, one per person, made once
        other = {"X-Web-Token": self.secrets["devices"]["companion"]["web_token"]}
        with mock.patch.object(relay, "run_ytdlp", fake):
            n = len(calls)
            for _ in range(2):
                st, _, data = self._req("POST", "/api/web/youtube/preview", body=json.dumps({"url": url}).encode(), headers=h)
                self.assertEqual(st, 200, data)
            self.assertEqual(len(calls), n + 1)
            first = json.loads(data)["url"].split("?")[0]
            self.assertEqual(self._req("GET", first, headers=h)[2], clip)
            self.assertNotEqual(self._req("GET", first, headers=other)[0], 200)
            st, _, _ = self._req("POST", "/api/web/youtube/preview", body=b'{"url":"https://youtu.be/dQw4w9WgXcQ"}', headers=h)
            self.assertEqual(st, 200)
        self.assertNotEqual(self._req("GET", first, headers=h)[0], 200)
        st, _, _ = self._req("POST", "/api/web/youtube/info", body=b'{"url":"https://example.com"}', headers=h)
        self.assertEqual(st, 400)


if __name__ == "__main__":
    unittest.main()
