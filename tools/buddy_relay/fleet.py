#!/usr/bin/env python3
"""Prints /api/fleet (stdin) as a short report: ./scripts/idf.sh fleet"""
import json
import sys
import time


def ago(s: float) -> str:
    for size, name in ((86400, "d"), (3600, "h"), (60, "min")):
        if s >= size:
            return f"{s / size:.0f} {name}"
    return f"{s:.0f} s"


def when(t: float) -> str:
    return time.strftime("%Y-%m-%d %H:%M", time.localtime(t))


def main() -> None:
    d = json.load(sys.stdin)
    pub = d["published"]
    for name, dev in sorted(d["devices"].items()):
        print(f"{name}: visto hace {ago(d['now'] - dev['last_seen'])} ({when(dev['last_seen'])})")
        if dev.get("fw"):
            trial = "" if dev.get("ok") == "1" else "  [a prueba]"
            power = "enchufado" if dev.get("usb") == "1" else "a bateria"
            print(f"  v{dev['fw']} ({dev.get('app')}, {dev.get('slot')}){trial}  bateria {dev.get('bat')}% {power}"
                  f"  Wi-Fi {dev.get('rssi')} dBm  encendido hace {ago(int(dev.get('up') or 0))}")
            if dev.get("last"):
                print(f"  ultima actualizacion: {dev['last']}")
    if pub.get("app"):
        mine = d["devices"].get("companion", {}).get("app")
        state = "instalada" if mine == pub["app"] else "pendiente"
        print(f"publicada para companion: v{pub['version']} ({pub['app']}) el {when(pub['updated_at'])}: {state}")
    else:
        print("publicada para companion: nada")
    for e in d["log"][:8]:
        print(f"  {when(e['at'])}  {e['dev_id']}  v{e['fw']} {e['app']}  ok={e['ok']}  {e['last']}")


if __name__ == "__main__":
    main()
