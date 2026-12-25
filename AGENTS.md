# AGENTS.md — BuddyOS Engineering Guide

This repository contains **BuddyOS**, custom firmware for the **Waveshare ESP32-S3-Touch-AMOLED-2.16** board (device hostname on Tailscale: `minivaldo`).

## Project Wiki Protocol (LLM Wiki)

This repo maintains a living Markdown wiki in [`wiki/`](wiki/index.md) so context compounds across threads:

1. **Before designing or modifying a subsystem:** read [`wiki/index.md`](wiki/index.md) and open the relevant topic page (`deploy-ota.md`, `ui-design-system.md`, `power-and-battery.md`, `architecture-and-quirks.md`).
2. **After shipping a meaningful change, decision, or release:** update the affected `wiki/*.md` page(s) to reflect the new ground truth and prepend an entry to [`wiki/log.md`](wiki/log.md) using `## [YYYY-MM-DD] <type> | <title>`.
3. Keep pages concise, factual, and grounded in the actual code; remove outdated claims instead of letting contradictions accumulate.

## Toolchain, Build & Wireless OTA Commands

- **Framework:** ESP-IDF `v5.5.5` installed at `~/esp/esp-idf`.
- **Target:** `esp32s3` (ESP32-S3R8, 16 MB QIO Flash, 8 MB Octal PSRAM).
- **UI:** LVGL 9 (`lvgl/lvgl ^9.*`).
- **Board Support Package:** `waveshare/esp32_s3_touch_amoled_2_16 ^2.0.1` + `waveshare/qmi8658`.

Always use the wrapper script so ESP-IDF is sourced properly:

```bash
./scripts/idf.sh build                    # Configure (if needed) and build
./scripts/idf.sh rebuild                  # Wipe sdkconfig + fullclean + build (required after editing sdkconfig.defaults)
./scripts/idf.sh publish-ota "Notes..."   # Publish build/buddy_os.bin + manifest to https://ota.example.com
./scripts/idf.sh ota <ip>                 # Push build/buddy_os.bin directly to minivaldo over LAN or Tailscale
./scripts/idf.sh flash                    # USB fallback: auto-detect /dev/ttyACM* or /dev/ttyUSB* and flash
./scripts/idf.sh monitor                  # Serial console (native USB Serial/JTAG)
./scripts/idf.sh flash-monitor            # USB flash and monitor
./scripts/idf.sh size                     # Binary/RAM footprint breakdown
```

### Releases Only From `main`

Version releases (bumping `version.txt`, `publish-ota`, pushing OTA to `minivaldo`) happen **only from `main`**, after the feature branch is merged. Feature branches build and test locally but never bump the version or publish.

### Preferred Deploy Flow (Wireless OTA First)

When deploying a build for the user to test on hardware, **prefer wireless OTA over USB** whenever `minivaldo` is reachable (details in [`wiki/deploy-ota.md`](wiki/deploy-ota.md)):

1. On `main`: bump [`version.txt`](version.txt) and build (`./scripts/idf.sh build` or `rebuild`).
2. Publish to the OTA server: `./scripts/idf.sh publish-ota "<release notes>"`.
3. Find the device IP via `tailscale status | grep -i minivaldo` (prefer direct LAN IP if reachable, else Tailscale IP), check `curl -s http://<ip>/api/info`, and push with `./scripts/idf.sh ota <ip>`.
4. Verify reboot into the new version/partition and free RAM via `curl -s http://<ip>/api/info`.

`companion` (profile `-p companion`) is not reachable from here once it is in use: `./scripts/idf.sh -p companion publish-ota "Notes"` publishes to its private channel and the board installs it by itself; check it with `./scripts/idf.sh fleet`. Same rule: only from `main`.

Never commit `build/`, `managed_components/`, `dependencies.lock`, or `sdkconfig` — edit `sdkconfig.defaults` instead and regenerate via `./scripts/idf.sh rebuild`.

## Verified Hardware Pinout (Waveshare Schematic)

- **Shared I²C Bus** (initialized by BSP via `driver/i2c_master.h`, retrieved via `bsp_i2c_get_handle()`):
  - `SDA`: GPIO 15, `SCL`: GPIO 14
  - Devices: CST9220 touch, AXP2101 PMU (`0x34`), QMI8658 IMU (`0x6B`), ES8311 codec, ES7210 mic ADC, PCF85063 RTC.
- **AMOLED Display (CO5300, 480×480 QSPI):**
  - `SIO0..3`: GPIO 4, 5, 6, 7 | `CLK`: GPIO 38 | `CS`: GPIO 12 | `RST`: GPIO 39
- **Touch (CST9220):** `TP_INT`: GPIO 11 (I²C shared bus)
- **Audio (ES8311 + ES7210):** `MCLK`: GPIO 42 | `BCLK/SCLK`: GPIO 9 | `LRCK/WS`: GPIO 45 | `DOUT`: GPIO 8 | `DIN`: GPIO 10 | `PA_EN`: GPIO 46
- **Buttons:** `BOOT`: GPIO 0 | `PWR`: wired to AXP2101
- **IMU (QMI8658) interrupts:** `INT1`: GPIO 17 (wake-on-motion) | `INT2`: GPIO 21 (doubles as data-ready). Not defined by the BSP.
- **Native USB:** `D-`: GPIO 19, `D+`: GPIO 20 (console is `CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`)

## Critical Architecture Rules

1. **Always share the BSP I²C master bus (`driver/i2c_master.h`):**
   - Never use the legacy `driver/i2c.h` API; it conflicts with the BSP's `i2c_master` driver at runtime.
   - Always call `bsp_i2c_get_handle()` after `bsp_display_start()` and attach new I²C devices with `i2c_master_bus_add_device()`.
2. **LVGL thread safety (IMPORTANT BSP quirk):**
   - Every LVGL API call outside LVGL event callbacks MUST be wrapped in `buddy_display_lock(timeout_ms)` / `buddy_display_unlock()` (which returns `true` on lock acquired).
   - **Do NOT call `bsp_display_lock()` directly** with `if (bsp_display_lock(...))`: in `waveshare/esp32_s3_touch_amoled_2_16` `2.0.1`, `bsp_display_lock()` returns `esp_lv_adapter_lock()` (`ESP_OK == 0`, i.e., `false`!) cast to `bool`.
   - Never do slow I²C, I²S, Wi-Fi, SoftAP, or HTTP operations inside LVGL event callbacks; offload to FreeRTOS tasks.
3. **AXP2101 TS pin & charging:**
   - Keep `ADC_CHANNEL_CTRL` bit 1 (TS pin measurement) cleared (`buddy_power.c` handles this) so charging works cleanly without an external battery thermistor.
4. **QMI8658 header quirk:**
   - Undefine `M_PI` right before `#include "qmi8658.h"` because the upstream header defines `M_PI` unconditionally.
   - The IMU mode (`buddy_imu_set_mode`) is owned by `buddy_ui.c`'s `motion_task`; don't toggle it from elsewhere. The component's `qmi8658_enable_wake_on_motion()` is incomplete (no CTRL9 command); use `BUDDY_IMU_MODE_WOM`.
5. **AMOLED 314 PPI UX guidelines (`wiki/ui-design-system.md`):**
   - Screen is 2.16" (38.8 × 38.8 mm, 480×480, `R=72 px` rounded corners). Prefer `#000000` true black backgrounds and Pebble warm porcelain/stone tokens (`buddy_ui_common.h`).
   - Keep body text `>= 18–22 px` and touch targets `>= 60 px`; place new top-level integrations in the Bento Hub (`build_bento_hub` in `buddy_ui.c`) rather than adding horizontal tab bars.
   - Keep `main/board/` hardware drivers decoupled from `main/ui/` so future BuddyOS apps/services can reuse the HAL cleanly.
6. **Internal SRAM discipline:**
   - Preserve internal SRAM (~54 KB free with 24-line internal AMOLED DMA strips) for Wi-Fi DMA + MicroLink; allocate large task stacks and telemetry buffers in Octal PSRAM.

## Directory Layout

- `main/main.c` — Boot entry point (`buddy_board_init()` → services → `buddy_ui_start()` → `buddy_ota_confirm_boot()`).
- `main/board/` — Hardware abstraction layer (`buddy_board`, `buddy_power`, `buddy_imu`, `buddy_audio` + pure-C tone synth `buddy_tone`).
- `main/services/` — Networking & telemetry services (`buddy_wifi` + QR SoftAP portal, `buddy_tailscale`, `buddy_ota`, `buddy_osvaldo`, `buddy_batlog`).
- `main/ui/` — LVGL 9 screens and widgets (`buddy_ui_common`, `buddy_ui` Bento Hub + Sistema + Wi-Fi/VPN/OTA + QWERTY/QR modals, `buddy_ui_pebble` 4-way gesture home + pure-C face model `buddy_face` and thread-finished confetti `buddy_confetti` and slow mood `buddy_mood` + IMU gesture classifier `buddy_motion` + tone voice `buddy_voice`, `buddy_ui_inbox` separated T3 Code threads + Avisos screens, `buddy_ui_diag`).
- `tools/face_sim/` — Host harness for `buddy_face.c`, `buddy_motion.c` and `buddy_voice.c` (`./tools/face_sim/run.sh`: redraw %, motion, blink stats, contact sheet, accelerometer gesture scenarios, voice WAVs).
- `main/plugins/tutorial/` — Guided tour over the real avatar (`companion` profile), fed by `buddy_ui_pebble_set_coach()`.
- `tools/tutorial_sim/` — Runs the tour on the PC with the real LVGL (`./tools/tutorial_sim/run.sh [out_dir]`: gesture checks + a sheet with every screen).
- `tools/ota_server/` — Companion `osvaldo` server (`server.py`: OTA manifest/binary host, T3 Code status API + inbox/answers/dictation/new threads, `/api/notify`, `/battery` dashboard).
- `tools/notify/` — `buddy-notify` CLI: sends a notification to minivaldo through `/api/notify` (installed in `~/.local/bin` on osvaldo).
- `tools/diag/` — `buddy-diag` CLI: timed battery tests (`start`/`report reposo|dictado`, `night`, `status`, `baseline`) from read-only companion SQLite or CSV + the device's `/api/pm`, reported through `buddy-notify`; run by T3 scheduled tasks on osvaldo.
- `wiki/` — Living LLM Wiki (`index.md`, `log.md`, and subsystem design/operations pages).
- `partitions.csv` — 16 MB OTA-ready flash table (`ota_0` 6 MB, `ota_1` 6 MB, `storage` 3.5 MB).
- `scripts/idf.sh` — Environment, port, and OTA wrapper for all `idf.py` invocations.
- `version.txt` — Firmware semantic version embedded into `esp_app_desc` and OTA manifests.
