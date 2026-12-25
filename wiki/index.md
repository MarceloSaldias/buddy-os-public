# BuddyOS Wiki — Index

Living engineering knowledge base maintained by AI agents alongside the codebase (LLM Wiki pattern). Read this index first before designing or modifying any subsystem, then drill into the relevant page.

## Pages

- [deploy-ota.md](deploy-ota.md) — **Deploy & OTA workflow (read before shipping):** `version.txt`, `publish-ota` (`ota.example.com`), push OTA to `minivaldo` over LAN/Tailscale, pull OTA from `osvaldo`, remote self-updates of `companion` over its private channel (`fleet` status), and rollback safety.
- [ui-design-system.md](ui-design-system.md) — **UI v3 & 314 PPI AMOLED design rules:** physical screen metrics (38.8 mm, R=72 px), Pebble palette, 4-way Pebble gestures + 1-tap Bento Hub, separated T3 Code / Avisos / Sistema screens, 60 s auto-return to Pebble, watch-grade typography/controls, maximized QWERTY + popovers, SoftAP QR Wi-Fi setup, 80 MHz QSPI / instant 60 Hz touch boost, and snappy `0x51` fade transitions.
- [power-and-battery.md](power-and-battery.md) — **Power management & telemetry:** AXP2101 charging (500 mA / TS pin), DFS 240↔40 MHz + Automatic Light Sleep, on-demand IMU/Audio, 2-stage Pebble & CO5300 panel sleep, Night Mode (00:00–08:00), Wi-Fi power save, and `buddy_batlog` `/battery` dashboard.
- [architecture-and-quirks.md](architecture-and-quirks.md) — **System map & hardware quirks:** `board/`, `services/`, `ui/`, `tools/ota_server/`, verified pinout, memory budget (SRAM vs Octal PSRAM), and hard-won BSP/LVGL/MicroLink gotchas.
- [log.md](log.md) — **Chronological log:** append-only history of releases, architecture decisions, and experiments.
