# Deploy & OTA Workflow

BuddyOS supports wireless **Push OTA** (direct to the device) and **Pull OTA** (via `osvaldo` / `ota.example.com`). **Prefer OTA over USB flashing** whenever `minivaldo` is online — the user usually tests firmware changes directly on the untethered device.

## Network Identities

| Host | Role | Address |
| --- | --- | --- |
| `minivaldo` | ESP32-S3 BuddyOS device | Find live IP via `tailscale status \| grep -i minivaldo` (Tailnet `100.x.x.x` and direct LAN `192.168.x.x`) |
| `osvaldo` | Companion server (T3 Code monitor + OTA manifest + `/battery` dashboard) | Tailnet `100.64.0.1:8787` (`BUDDY_TS_OSVALDO_IP`) |
| `buddy-relay` | Messaging relay (Owner ↔ Companion), MJPEG transcoder & `companion` Pull OTA | Local `127.0.0.1:8788` (Cloudflare Tunnel `https://buddy.example.com`) + Tailnet `100.64.0.1:8788` |
| Public/Proxy publish URL | Default target for `./scripts/idf.sh publish-ota` | `https://ota.example.com` (`minivaldo`) / `https://buddy.example.com/ota/companion/` (`-p companion`) |

## Standard Release & Test Flow

> **Night Mode (00:00–08:00 Chile time, on battery):** when enabled (default ON in **Dispositivo → Modo noche 00-08h**), `minivaldo` suspends Wi-Fi and Tailscale after 30 s in Panel OFF on battery, so `tailscale status`, `/api/info`, and Push OTA will time out until you tap/pick up the device, plug in USB, or wait for 08:00. Plugging in USB keeps Wi-Fi/OTA online 24/7.

Releases run **only from `main`** (after merging the feature branch). Feature branches never bump `version.txt`, `publish-ota` or push OTA.

1. **Bump [`version.txt`](../version.txt)** (e.g., `0.3.6` → `0.4.0`). ESP-IDF embeds this into `esp_app_desc` (`PROJECT_VER`), which is checked by `/api/info` and the OTA UI.
2. **Build firmware:**
   ```bash
   ./scripts/idf.sh build          # Incremental build (or `rebuild` if sdkconfig.defaults changed)
   ```
3. **Publish to OTA server (`ota.example.com`):**
   ```bash
   ./scripts/idf.sh publish-ota "Short release notes"
   ```
   Since 0.5.6, publication first verifies the image descriptor against `build/buddy_os.elf` and archives symbols in `~/.local/state/buddy-os/symbols/<sha256>/` outside the OTA document root.
   Uploads `build/buddy_os.bin`, updates `manifest.json` (version, sha256, size, notes) so the device can also Pull OTA anytime from the **OTA** screen.
4. **Push directly to `minivaldo` (fastest way to deploy):**
   ```bash
   # 1. Discover device IP (prefer direct LAN IP if on same network, else Tailscale IP)
   tailscale status | grep -i minivaldo
   # 2. Verify device health before pushing
   curl -s --max-time 4 http://<ip>/api/info
   # 3. Stream OTA binary (flashes inactive slot ota_0/ota_1 and reboots automatically)
   ./scripts/idf.sh ota <ip>
   # 4. Verify new version, slot, and free RAM after reboot (~10 s)
   curl -s --retry 6 --retry-delay 2 --retry-connrefused http://<ip>/api/info
   ```

## On-Device HTTP Endpoints (`buddy_ota.c`, Port 80)

Started automatically once Wi-Fi connects (`on_wifi_net_change`):
- `GET /` — Minimal web UI for manual `.bin` upload, manifest URL, and Tailscale auth key.
- `GET /api/info` — JSON with `version`, `partition` (`ota_0`/`ota_1`), `wifi_ssid`, `wifi_saved`, `wifi_ip`, `tailscale_ip`, `ota_url`, `app` (build id), `ota_confirmed`, `ota_last`, `ota_quiet_boot`, `ota_wanted`, `ota_message`, `msg_url`, `msg_configured`, `msg_reachable`, `msg_unread`, `free_internal_kb`, `free_psram_kb`.
- `GET /api/pm` — Plain-text boot ID, version, panel state, counts of completed transitions and failed attempts since boot (`panel_sleeps`, `panel_wakes`, `panel_errors` in 0.5.7), sleep durations, completed recordings, LVGL timings and IDF PM locks. See [Power management](power-and-battery.md).
- `POST /api/ota` — Raw binary body streamed directly into the inactive OTA partition, then reboots.
- `POST /api/config` — Updates `ota_url`, optional `ts_auth_key`, and (when `CONFIG_BUDDY_PLUGIN_MESSAGES=y`) `msg_url` / `msg_token` (helper: `python3 tools/buddy_relay/provision_device.py <companion|minivaldo> <ip>`).

## Remote updates for `companion` (private channel, no physical access)

`companion` is not near the development machine, so it updates by itself over the internet (`CONFIG_BUDDY_OTA_REMOTE=y`, only in that profile).

```bash
./scripts/idf.sh -p companion build
./scripts/idf.sh -p companion publish-ota "Notes"   # uploads to the relay; the board is told at once
./scripts/idf.sh fleet                            # last seen, version, slot, battery, result, history
./scripts/idf.sh withdraw-ota                     # stop offering the published build
```

- **Announce:** every `/api/poll` answer carries `fw` = build id of the published image (first 16 hex of its ELF SHA-256; two builds with the same version number are still different). Publishing wakes a waiting poll.
- **Install:** `buddy_ota_auto_tick()` starts it when the board is on USB, battery >= 15 %, nobody touched it for 2 min, the avatar is on screen (no message or tour) and it has been up for 90 s. The download is quiet: the progress overlay appears only if someone touches it. The restart is quiet too: the board boots with the panel dimmed and the avatar asleep. Failed downloads retry after 5, 20 and then every 60 min. The OTA screen keeps its manual buttons.
- **Checks before switching slots:** full length, SHA-256 from the manifest, and IDF's image validation.
- **Private:** `/ota/companion/*` answers only to the board's own token (never to `minivaldo`, a web link or an anonymous request). `publish-ota` refuses to upload unless both the local and the public URL answer 401 to strangers. The relay rejects images not built with the `companion` profile. The board sends its token only to its configured relay.
- **State:** each poll sends `X-Buddy-State` (`fw, app, slot, ok, usb, bat, rssi, up, last`); the relay keeps the latest in `device_state` and every change in `fw_log`.
- `osvaldo` has to be on for the board to download, but a failed download changes nothing on the board.

## Rollback Protection

- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y` in `sdkconfig.defaults`: a new image starts unconfirmed, and any reset before it is confirmed (crash, power cut) boots the previous one.
- `minivaldo` confirms at the end of `app_main` (board, services and UI started).
- `companion` confirms only after a successful poll to the relay (`trial_task` in `buddy_ota.c`), because a build that cannot reach the relay could never be repaired remotely. It goes back after 10 min on Wi-Fi without the relay, or 20 min counting time without Wi-Fi. Night mode and the Wi-Fi QR setup stop that clock. This also applies to images pushed over the LAN.
- The build being tried is saved in NVS (`try_app`, `try_n`). A build that came back is tried again at most twice more, 1 h and 2 h after boot, and then ignored: publish a new one.
- `ota_last` in `/api/info` and `last` in `fleet`: `ok:<build>` or `rollback:<build>:<tries>`.
- What this does **not** cover: a build that reaches the relay but breaks something else (including its own updater). Try each release on the desk, or on `minivaldo`, before publishing.
- USB fallback (`./scripts/idf.sh flash-monitor`) is only needed if both slots are bad or the bootloader/partition table changes. Those two cannot be updated by OTA.
