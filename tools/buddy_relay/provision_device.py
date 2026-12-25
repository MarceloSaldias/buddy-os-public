#!/usr/bin/env python3
"""Push BuddyOS Relay URL + device Bearer token to a device's /api/config endpoint."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
from urllib.request import Request, urlopen


DEFAULT_URLS = {
    "companion": "https://buddy.example.com",
    "minivaldo": "http://100.64.0.1:8788",
}


def main() -> int:
    ap = argparse.ArgumentParser(description="Provision buddy-relay token on a BuddyOS device")
    ap.add_argument("device", choices=["companion", "minivaldo"])
    ap.add_argument("ip", help="Device LAN or Tailscale IP (e.g. 192.168.1.50 or 100.x.x.x)")
    ap.add_argument("--url", default=None, help="Override relay base URL")
    ap.add_argument(
        "--secrets-file",
        default=str(Path.home() / ".config" / "buddy-relay" / "secrets.json"),
    )
    args = ap.parse_args()

    secrets = json.loads(Path(args.secrets_file).read_text(encoding="utf-8"))
    token = secrets["devices"][args.device]["token"]
    relay_url = args.url or DEFAULT_URLS[args.device]

    payload = json.dumps({"msg_url": relay_url, "msg_token": token}).encode("utf-8")
    req = Request(
        f"http://{args.ip}/api/config",
        data=payload,
        method="POST",
        headers={"Content-Type": "application/json"},
    )
    with urlopen(req, timeout=10) as resp:
        print(f"POST /api/config -> HTTP {resp.status}: {resp.read().decode('utf-8', errors='replace').strip()}")

    with urlopen(f"http://{args.ip}/api/info", timeout=10) as resp:
        info = json.loads(resp.read().decode("utf-8"))
    print(
        f"Device info: v{info.get('version')} ({info.get('partition')}), "
        f"msg_url={info.get('msg_url')}, msg_configured={info.get('msg_configured')}, "
        f"msg_reachable={info.get('msg_reachable')}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
