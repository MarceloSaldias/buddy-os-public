<p>
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="assets/logo/buddyos-lockup-dark.svg">
    <source media="(prefers-color-scheme: light)" srcset="assets/logo/buddyos-lockup-light.svg">
    <img alt="BuddyOS" src="assets/logo/buddyos-lockup-dark.svg" height="68">
  </picture>
</p>

Custom firmware for the **Waveshare ESP32-S3-Touch-AMOLED-2.16** built on **ESP-IDF v5.5.5** and **LVGL 9**.

## Hardware Target

| Subsystem | Component / Interface |
| --- | --- |
| MCU | ESP32-S3R8 (Dual-core Xtensa LX7 @ 240 MHz) |
| Memory | 512 KB SRAM, 8 MB Octal PSRAM (80 MHz), 16 MB QIO Flash |
| Display | 2.16" 480 × 480 Square AMOLED (CO5300 over QSPI) |
| Touch | CST9220 capacitive touch controller (I²C) |
| PMU / Battery | X-Powers AXP2101 (I²C `0x34`) |
| 6-Axis IMU | QMI8658 accelerometer + gyroscope (I²C `0x6B`) |
| Audio | ES8311 speaker codec + ES7210 dual-microphone ADC (I²S + I²C) |
| Wireless | 2.4 GHz Wi-Fi + Bluetooth 5 (LE) |
| Official BSP | `waveshare/esp32_s3_touch_amoled_2_16` (`^2.0.1`) |

## Quick Start

All commands run through [`scripts/idf.sh`](scripts/idf.sh), which automatically loads `~/esp/esp-idf/export.sh` and detects the ESP32-S3 USB serial port (`/dev/ttyACM*` or `/dev/ttyUSB*`).

```bash
# Build firmware
./scripts/idf.sh build

# Flash over USB-C
./scripts/idf.sh flash

# Flash and open serial console (Ctrl+] to exit)
./scripts/idf.sh flash-monitor

# Check detected serial port
./scripts/idf.sh port
```

> **Linux serial permissions:** If flashing fails with `Permission denied` on `/dev/ttyACM0`, run:
> ```bash
> sudo usermod -aG dialout "$USER"
> ```
> and log out/in (or run `newgrp dialout`).

## Configuration

Server addresses in this repository are placeholders (`buddy.example.com`, `ota.example.com`, `100.64.0.1`). Replace them with your own in `profiles/*.defaults`, `main/Kconfig.projbuild`, `main/services/buddy_ota.h`, `main/services/buddy_tailscale.h`, `scripts/idf.sh` and `tools/`.

There are two device profiles, built with `./scripts/idf.sh -p <profile> build`:

| Profile | Purpose |
| --- | --- |
| `minivaldo` | Desk buddy with Tailscale, T3 Code monitoring and messages |
| `companion` | Wi-Fi only: messages, guided tour and remote self-updates |

Engineering notes live in [`wiki/`](wiki/index.md).

## Bring-up Dashboard

The initial firmware provides a 4-tab dark AMOLED diagnostic dashboard to verify every onboard peripheral:
1. **System** — Subsystem health badges, AXP2101 power/battery telemetry, internal RAM & PSRAM free memory, and AMOLED brightness slider.
2. **IMU** — Live 2D tilt bubble level + pitch, roll, accelerometer, gyroscope, and temperature readouts from QMI8658.
3. **Audio** — Real-time dual-mic VU meters (ES7210), speaker volume control, and a test chime generator (ES8311).
4. **Touch** — AMOLED color swatches and an interactive touch coordinate tracker (CST9220).

## Flash Layout (`partitions.csv`)

16 MB Flash is pre-partitioned for wireless OTA updates from day one:
- `ota_0`: 6 MB
- `ota_1`: 6 MB
- `storage`: ~3.5 MB SPIFFS/LittleFS data partition
- `nvs` + `otadata` + `phy_init`

## License

[MIT](LICENSE). The glyphs in `main/ui/fonts/` come from third-party fonts (such as Montserrat) and keep their own licenses.
