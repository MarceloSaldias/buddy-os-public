#!/usr/bin/env python3
"""Keep the matching ELF outside the OTA server's document root."""
import hashlib
import sys
from pathlib import Path

root = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1]) if len(sys.argv) > 1 else root / "build"
with (build / "buddy_os.bin").open("rb") as f:
    # ESP image header + first segment header + esp_app_desc_t.app_elf_sha256
    f.seek(24 + 8 + 144)
    embedded = f.read(32)
elf = (build / "buddy_os.elf").read_bytes()
if hashlib.sha256(elf).digest() != embedded:
    raise SystemExit("ELF does not match the firmware image")
directory = Path.home() / ".local/state/buddy-os/symbols" / embedded.hex()
directory.mkdir(mode=0o700, parents=True, exist_ok=True)
target = directory / "buddy_os.elf"
if not target.exists():
    with target.open("xb") as f:
        f.write(elf)
if target.read_bytes() != elf:
    raise SystemExit("Incomplete or conflicting symbol archive")
print(f"Verified symbols at {target}")
