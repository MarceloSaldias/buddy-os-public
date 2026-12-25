# UI Design System (BuddyOS UI v3)

## Physical Display Constraints (Critical)

- **Panel:** Waveshare 2.16" square AMOLED (`CO5300` QSPI), `480 × 480 px`.
- **Physical size:** **38.8 × 38.8 mm** (~Apple Watch Ultra size) → **314 PPI** (`~12.4 px/mm`).
- **Rounded bezel corners:** `R ≈ 72 px`. Corner elements near `(0..45, 0..45)` or `(435..480, 435..480)` get physically clipped.
- **Why v1 felt tiny:** `12–14 px` text is ~1.0 mm tall and `36 px` rows are ~2.9 mm tall. Never use fonts smaller than `16 px` (`18 px` minimum for real body/metadata) or touch targets smaller than `56–64 px` (`~5 mm`).

## Palette (Pebble Warm Porcelain & Stone — Low-APL True Black)

Defined in [`main/ui/buddy_ui_common.h`](../main/ui/buddy_ui_common.h):
- `COL_BG`: `#000000` (true black AMOLED — maximizes battery & contrast)
- `COL_SURFACE`: `#141311` | `COL_SURFACE_HI`: `#211F1B` | `COL_BORDER`: `#2E2B25`
- `COL_ACCENT` / `COL_TEXT`: `#F4F0E6` (warm porcelain) | `COL_ACCENT_SOFT`: `#D8D0BF`
- `COL_OK`: `#98C7B3` (sage) | `COL_WARN`: `#E09668` (terracotta) | `COL_ERR`: `#E88574` (coral)
- `COL_MUTED`: `#8E897F` | `COL_DIM`: `#585650`

## Brand & Logo Assets (`assets/logo/`)

Vector identity built from the 2.16" AMOLED squircle bezel (`R ≈ 15%`), the `FACE_REACT_HOLA` tilted smiling Pebble eyes with warm terracotta cheeks, and three greeting rays (`#E09668` / `#98C7B3`):

- [`assets/logo/buddyos-icon.svg`](../assets/logo/buddyos-icon.svg) — Primary square icon (`128×128`, true black + `#2E2B25` bezel; favicons, dark surfaces).
- [`assets/logo/buddyos-icon-light.svg`](../assets/logo/buddyos-icon-light.svg) — Light-surface icon (`#141311` stone fill + higher-contrast `#6FA38D` sage ray).
- [`assets/logo/buddyos-icon-mono.svg`](../assets/logo/buddyos-icon-mono.svg) — Single-color `currentColor` mark with transparent eye cutouts.
- [`assets/logo/buddyos-lockup-dark.svg`](../assets/logo/buddyos-lockup-dark.svg) & [`assets/logo/buddyos-lockup-light.svg`](../assets/logo/buddyos-lockup-light.svg) — Horizontal `BuddyOS` wordmark lockups (`442×128`, Montserrat 800/500).

## Typography Scale (`sdkconfig.defaults` + `buddy_ui_common.h`)

| Token | Font | Physical Height | Usage |
| --- | --- | --- | --- |
| `UI_FONT_CAPTION` | `montserrat_16` | ~1.3 mm | Tight badge labels, radial short labels, chart footers only |
| `UI_FONT_SMALL` | `montserrat_18` | ~1.5 mm | Subtitles, metadata, IP addresses, Pebble sub-line |
| `UI_FONT_BODY` | `montserrat_22` | ~1.8 mm | List rows, buttons, keyboard keys, Pebble whisper |
| `UI_FONT_TITLE` | `montserrat_24` | ~1.9 mm | Card headings, radial hub title |
| `UI_FONT_HEADING` | `montserrat_28` | ~2.3 mm | Full-screen page titles |
| `UI_FONT_BIG` | `montserrat_32` | ~2.6 mm | Stepper `−` / `+` glyphs, large callouts |
| `UI_FONT_HERO` | `montserrat_40` | ~3.2 mm | Hero metrics (Battery %, FPS, OTA %) |

## Navigation Architecture: 4-Way Pebble Gestures + Bento Hub 1-Tap (UI v3)

No persistent triple-bar chrome (header + sub-tabs + navbar). Every screen uses the full `480 × 480` canvas:

1. **Home (`UI_SCR_PEBBLE`)** — Full-screen expressive Pebble face ([`buddy_ui_pebble.c`](../main/ui/buddy_ui_pebble.c)):
   - **4 cardinal swipes:** `↑` Bento Hub, `→` **T3 Code**, `↓` **Avisos**, `←` **Sistema** (horizontal swipes ignore rub gestures via `press_flips < 2`).
   - **Ambient edge cues (hidden when idle so Pebble stays pure `#000000`):** top pill `LV_SYMBOL_BELL N` when `osv->notes > 0` (tapping top zone `y ≤ 72` also opens Avisos); left vertical edge bar (`5×48 px`, terracotta/sage/stone) when T3 has waiting/active/inbox items; subtle bottom stone handle bar for Hub.
   - **Contextual bottom taps:** offline → Wi-Fi, needs QR → Tailscale, `NOTIFY` → Avisos, `WORKING/QUESTION/DONE/ERROR` → T3 Code, OTA ready → OTA, idle → Bento Hub.
2. **Bento Hub (`UI_SCR_HUB`, replaces the 2-step Radial Menu)** — 1-tap scrollable dashboard (`60 Hz` scroll boost, topbar with `LV_SYMBOL_HOME` return + battery/clock; swipe-down also returns to Pebble):
   - **Hero row (`104 px`):** live **T3 Code** card + sibling porcelain **`+ Voz`** button (`112×104 px`, jumps straight to project picker → Dictar).
   - **Integrations row (`104 px`):** **Avisos** card (live count badge + latest notification title) + **Osvaldo** card (`CPU % · RAM %`, opens Sistema).
   - **`SISTEMA` section:** 2×2 big tiles (`86 px`) for **Control**, **Wi-Fi**, **VPN**, **OTA** + full-width **Diagnostico** tile (`74 px`). Future Osvaldo integrations plug naturally into the upper Bento rows.
   - **`companion` hub:** **Cómo usarme** (guided tour), Mensajes + QR.
   - **Guided tour (`plugins/tutorial`):** an overlay on the real Pebble view (not a page). Transparent areas let touches reach the avatar; `buddy_ui_pebble_set_coach()` reports gestures and suspends navigation. Every step can be skipped ("Saltar") or left ("Salir"), and it goes away after 3 min untouched.
3. **Module Pages & Smart Back-Stack** — Built with `buddy_ui_create_page_shell()`: curved-safe top bar (`68 × 50 px` `‹` Back pill + `28 px` title) + vertically scrollable body (`UI_CONTENT_PAD_B = 44 px` bottom clearance above curved corners). Back (`on_back_smart`) returns to Pebble if entered by direct swipe, or to Hub/Sistema if entered from there.
   - **Auto-return to Pebble (`60 s`):** any menu/module page idle for `UI_SHELL_RETURN_PEBBLE_MS` (60 s) returns silently to Pebble (`auto_return_pebble`, no greet bounce) so Pebble proceeds normally to idle sleep / Panel OFF. Guarded while Dictar/recording, Wi-Fi QR, Tailscale QR, QWERTY, OTA, or live Diag (FPS/IMU/Audio) are open (guarded views still fall back to dim at `90 s` on battery).
   - **Controls:** `74–88 px` list rows, `60–66 px` action buttons, `78 × 42 px` switches (`buddy_ui_create_big_switch`), and `74 × 62 px` `−` / `+` steppers instead of thin sliders.
   - **Diagnostics (`buddy_ui_diag.c`)** — Uses a `2 × 3` big-tile launcher (`116 px` tall tiles) drilling into full-screen System, Battery, IMU, Audio, Touch, and FPS views (IMU/Mic/FPS hardware only runs while inside its respective detail view).

## Wi-Fi Page (`build_wifi_page`)

- Status card → `Buscar` + `QR Setup` action row → **GUARDADAS n/8** list → **CERCANAS** scan list.
- Saved rows (`76 px`): tap connects with the stored password; the connected network shows `LV_SYMBOL_OK` + `COL_OK` border, the one being attempted `COL_WARN`. Forget is a `64 × 60 px` trash button with **two-tap confirm** (first tap expands it to a red `Olvidar?`, second forgets; any list rebuild disarms it).
- Nearby rows mark saved SSIDs with `LV_SYMBOL_OK` next to the dBm and connect without opening the keyboard.

## Separated T3 Code, Avisos & Sistema Pages (`buddy_ui_inbox.c` + `buddy_ui.c`)

- **T3 Code (`UI_SCR_T3`, `build_t3_page` + `buddy_ui_t3_build`):** dedicated threads container with 5 sub-pages (`t3_main_page`, `detail_page`, `voice_page`, `proj_page` project picker for new threads, and `t3_scope_page` project filter).
  - Topbar has `+` (new thread by voice) and `⚙` (opens **Proyectos** scope sub-page with "Todos los proyectos" + 16 project toggles, keeping them out of the daily thread list).
  - Main page shows live `PENDIENTES n` + `● m activos` header, **T3-only rows** (`kind != BUDDY_INBOX_NOTIFY`, `86 px`, urgent kinds get colored borders), and `+ Nuevo thread por voz`.
  - Detail page ("Thread"): kind chip (`PREGUNTA`, `APROBACION`, `LOGIN`, `FALLO`, `TERMINADO`), wrapped title, meta, step-by-step question/approval answering (`Cargando pregunta...` → option buttons / `Aprobar`/`Rechazar` → `Enviando...` → `✓ Respondido`), last agent message (plain ASCII, ≤ 160 chars), and `Dictar mensaje` / `Responder por voz` (opens **Dictar** page: `132 px` mic button, level bar, review card with `Repetir` / `Enviar`). Rebuilds triggered from a button's own click go through `lv_async_call`.
- **Avisos (`UI_SCR_NOTIFY`, `buddy_ui_notify_build`):** dedicated `buddy-notify` screen (`n_main_page` + `n_detail_page`), showing **`BUDDY_INBOX_NOTIFY` items only**.
  - Topbar includes **`Limpiar`** (shown when count > 0, calls `buddy_osvaldo_notify_dismiss_all()`).
  - Each row (`86 px`) pairs a tappable notification card (opens detail for full text + `Descartar`) with a sibling `64 × 86 px` **`✕` 1-tap dismiss button** right on the row.
- **Sistema (`UI_SCR_SYSTEM`, `build_system_page`):** consolidates `osvaldo` host health (`Online`, `CPU / RAM / ACTIVOS`), **Estilo del avatar** picker (`UI_SCR_AVATAR`: 10 distinct styles persisted in `buddy_ui/avatar_style` — `Clásico`, `Gatito`, `Mochi`, `Ciber`, `Pixel`, `Conejito`, `Búho`, `Alien`, `Osito`, `Fantasmita`; defaults to `Clásico`), quick controls (Brillo, Volumen, Alertas de audio, Voz del avatar, Modo noche 00-08h, Probar sonido), 2×2 shortcuts to Wi-Fi / VPN / OTA / Diag, and free RAM.
- Both `UI_SCR_T3` and `UI_SCR_NOTIFY` activate `buddy_osvaldo_set_inbox_wanted(true)` while visible; ages tick locally between fetches and labels use `buddy_ui_set_text_if_changed()` to avoid redundant invalidations.

## Pebble Face Personality (`buddy_face`)

The face is split in two: [`buddy_face.c`](../main/ui/buddy_face.c) is pure C (no LVGL, no ESP-IDF) and computes **what** to show; [`buddy_ui_pebble.c`](../main/ui/buddy_ui_pebble.c) decides **when** and applies the integer geometry to LVGL objects (only touching objects whose box changed).

- **Layers → one `face_pose_t`:** a slow **mood** (`buddy_mood_t`, see below) tints the calm faces, an **expression** (`face_expr_t`, target pose blended at `dt × 7.5`), short **reactions** (`face_react_t`, < 2.5 s clips layered on a copy of the pose, max 3 at once) and **life** (`face_life_t`: random blinks every 2–6 s with ~18% double blinks, slower when tired/bored, plus random idle saccades). No fixed loops: the old `6.2 s` blink and `7.6 s` gaze cycle are gone.
- **Pieces per eye:** porcelain rounded rect + three pure-black masks: rotated **brow** (focus, anger, sadness), flat **lower lid** (annoyed, suspicious squint; added in this change) and **cheek** ellipse (smile arch). Brow hides while smiling (`smile ≥ 0.3`).
- **Expressions:** `idle, listen, offline, working, question, done, sleep` + `sorpresa, molesto, triste, sospecha, pensando, contento, orgulloso, cansado, asustado, aburrido, impaciente, cargando`. Palettes add `TIRED` (`B4AC9E/857F74`) and `CHARGE` sage (`EEF6F1/A9D2C0`).
- **Working animation (`FACE_EXPR_WORKING`):** friendly relaxed eyes (no slanted brow, jitter, or sweat drop) behind low **reading glasses** (`glasses_lens[2]` + arched `lv_arc` bridge, subtle sage tint, warm frame at `effort > 0.72`) that slide down with an ease-out-back settle when a run starts and follow gaze at ~25% parallax. Below the eyes (`y=294..362`), **1 to 4 independent code panes** scale with `osv_running` (`196`, `162×2`, `124×3`, `94×4 px`), each typing colored lines with a blinking cursor; eyes track the currently focused pane with stepped reading saccades (highlighting its border) and periodically peek curiously *over* the top rim of the glasses (`1.7 s` every `8.4–10.5 s`). CPU/RAM bars remain in the footer.
- **Triggers:**
  - Touch: tap → `hola`, double tap (< 0.35 s) → wink, tap on an eye → `ay`, 4 taps in 2 s → `molesto` 6 s + head shake, hold 0.8 s still → pat (`caricia` + `contento`), rub left-right (4 direction flips in 1 s) → giggle, waking it from frozen sleep → 30% chance of a startle (`asustado`). Bottom-zone taps and swipe-up keep their navigation actions.
  - Time: idle 20 s → `aburrido`, one yawn at 38 s, sleep at 45 s; idle micro-behaviours every 9–19 s (sigh, thinking glance, suspicious side-eye, double blink). **Sleepy schedule** (local 23:00–07:00 or mood energy < 0.35): bored turns into `cansado` at 12 s, yawn at 20 s, sleep at 25 s. First wake between 07:00 and 11:00 → "buenos dias" (once per day).
  - Osvaldo: question event → `pop`; question waiting ≥ 2 min → `impaciente` ("esperando hace N min", age from the server's `question_age_s` when available); run start or another thread joining → 1.8 s `pensando`; done after a run ≥ 5 min → `orgulloso` ("N min de pega, bien ahi", duration from `done_run_s`); **error event** (run `failed`/`interrupted`, not `cancelled`) → mood `PEBBLE_MOOD_ERROR` for 8 s: `triste` + sigh, coral status dot, "uf, se cayo un thread" + thread title, screen wakes (no chime yet).
  - Motion (IMU, [`buddy_motion.c`](../main/ui/buddy_motion.c)): **tilt** → the eyes slide "downhill" (gaze blended over the expression's own, relative to a rest orientation that adapts with τ 8 s, so it recenters after a while; ~20° = full gaze; a tilt ≥ 0.3 counts as activity); **shake** (≥ ~0.9 g sustained ~0.5 s) → `mareo` reaction (eyes orbit in opposite ways, 2.8 s, "todo da vueltas"), 3 shakes in 30 s → `molesto` "ya po, me mareo"; **pick-up** (≥ 15° or a clear move after ≥ 2.5 s at rest) → wakes it with `pop` + `sorpresa` "uy, hola" if asleep, a `hola` (max every 20 s) if awake; **face down** ~1 s → sleeps at once (even mid-run), panel off 5 s later; turning it back over wakes it like a pick-up. Both in Stage 1 DIM sleep and with the panel off, QMI8658 runs in wake-on-motion (`WOM`, INT1 → GPIO17) with no 21 Hz I²C polling; an interrupt wakes `motion_task`, which samples ~1.2 s (extending up to 3 s while a face-down flip settles in Stage 1 DIM) and only wakes Pebble/panel for a confirmed pick-up, shake, turn-over, or face-down.
  - System: USB plugged → wake + `cargando` 4 s; battery ≤ 15% on battery → `cansado`; offline ≥ 90 s (outage clock survives reconnect attempts) → `triste`; Wi-Fi back after ≥ 10 s offline → `contento` "volvi a internet"; new OTA → `sorpresa`. System overrides only fire on the calm idle face.
- **Slow mood (`buddy_mood.c`, pure C):** `energy` drains while the face is awake on battery (2× at night, ~15 h from 0.8 to 0.3) and refills in ~2 h asleep or on USB; `humor` is nudged by events (done/proud/pat/giggle up, error/annoyed/poke/long outage down) and settles to 0.55 with τ ≈ 3 h; `affection` moves with touch (pat, giggle, wink up; poke, annoyed down), τ ≈ 24 h. Shaking lowers humor/affection a little, being picked up raises them. Effects: humor lifts or droops the idle face (`face_apply_mood`) and changes micro-behaviour odds; low energy makes lids heavy, blinks slower, the sleepy schedule kick in and `cansado` below 0.2; low affection (< 0.3) gets annoyed after 3 taps, startle odds = `0.45 × (1 − affection)`. Persisted as NVS blob `buddy_mood/mood` by `buddy_ui.c`'s telemetry task (outside the display lock, every 10 min if it moved > 0.02 and right before the panel turns off); time spent powered off is credited as rest once the clock syncs.
- **Tone voice (`buddy_voice.c` + `board/buddy_tone.c`, pure C):** short animalese-style chirps for moments the user caused and a few events, never idle micro-behaviours: tap `hola`, double tap `guino`, eye poke `ay`, rub `risa`, pat `caricia` (warbly purr), too many taps / shaken 3× `molesto`, shake `mareo`, woken by a pick-up `sorpresa`, startle `susto`, morning `buenos_dias`, failed thread `triste` (only with alerts on). Humor raises the pitch (±9%), low energy slows (up to 1.3×) and lowers it, every clip jitters ±3% pitch / ±10% length. Clips are 130 ms–1.2 s at ~55% of the alert chime level. Rules: silent at night (23–07) and when Dispositivo → **Voz de Pebble** is off (NVS `buddy_audio/voice_en`, default on); token bucket of 5 clips refilling 1 per 15 s, ≥ 1.2 s apart; dropped while a chime plays or is queued.
- **Whisper texts** stay ASCII (no tildes/enye in Montserrat). A reaction's text (`oh!`, `;)`, `jaja`, `ay!`, `no no`, `aaahm`, `uff`, `:)`, `todo da vueltas`) replaces only the main line for its duration; sub-line and CPU/RAM bars keep their layout.
- **Thread-finished confetti (`buddy_confetti.c`, pure C, "estallido"):** on the `done` event, after a 0.2 s wake delay, 32 pieces (6–10 × 11–16 px, Pebble palette `F4F0E6 98C7B3 F7D9BD E09668 E88574 F6BC8D`) burst from the done check (240, 118), fall with gravity + drag, sway and "flip" by shrinking their height (no LVGL rotation), fading out over their last 0.4 s; gone in ~3.2 s. Proud runs (≥ 5 min) get two bursts of 24, 1.2 s apart (~4.3 s). Battery ≤ 15 % halves the pieces; threads finishing within 20 s of the last burst get the face celebration without confetti. Pieces are a pool of `CONFETTI_MAX` (48) theme-less `lv_obj`s created hidden at build (the simulation, draw cache and pool pointers, ~4.5 KB, live in a PSRAM `pebble_confetti_t`, never in `s_peb`'s internal BSS), **above** the eyes (behind them, the black cheek masks would punch holes in the confetti) and below the whisper labels. It requests a 16 ms simulation and refresh period via the Pebble timer and `buddy_ui_anim_boost()` for the burst and stops if the panel sleeps, the device is put face down or Pebble is hidden. `face_sim` measures `done + confetti` at max 21.7 % / p95 20.9 % of the screen per frame, the same as the `hola` reaction alone.
- **Redraw budget (host-measured, `tools/face_sim/run.sh`):** idle face ~9–10% of the screen per frame (11–13% with the mood tint); brows/lids 13–18%; any cheek-smile pose (`done`, `hola`, `contento`, `risa`, `caricia`) ~20–22%, the same as the pre-existing done celebration. Eye centres move ≤ 7 px/frame at 30 Hz (same as the old working scan); the `≤ 2 px/frame` rule above applies to 60 Hz page motion, not the face.
- **Tuning workflow:** `./tools/face_sim/run.sh [out_dir]` builds `buddy_face.c` with host `gcc`, prints redraw %, per-frame jump and blink stats for every expression/reaction, renders every voice clip at three moods to WAV + `voice.html` (`voice_sim.c`, the device synthesizer), runs the motion classifier scenarios (`motion_sim.c`: still, desk bumps, tilts, pick-up, shake, walking, face down/up, stand, WoM resume; fails the script on a regression), and writes `face_sheet.html` (contact sheet drawn from the exact integer geometry LVGL receives). The interactive proposal simulator lives outside the repo (research page, 2026-12-03).

## Text Input: Maximized QWERTY + SoftAP QR Setup

- **On-screen QWERTY (`s_ui.pw_modal`):** Custom 3-mode keymaps (`s_kb_map_lc`, `s_kb_map_uc`, `s_kb_map_sp`) with **10 / 9 / 9 / 3** columns instead of LVGL's cramped 12-column default. Spans `472 × 292 px` (`y = 132..424`), giving `~45–50 × 68 px` keys with `montserrat_22`, `LV_BUTTONMATRIX_CTRL_HIDDEN` corner spacers on Row 4, eye show/hide toggle, and `lv_keyboard_set_popovers(kb, true)`.
- **QR Phone Setup (`s_ui.qr_modal` + `buddy_wifi_portal_*`):** Triggered from Wi-Fi (`QR Setup`) or inside the QWERTY header (`QR`). Starts temporary open SoftAP `BuddyOS-Setup` (`WIFI_MODE_APSTA`) + HTTP portal (`port 80` + captive DNS on UDP 53 when OTA server isn't running, falling back to `port 8080` if port 80 is busy).
  - Step 1 QR: `WIFI:T:nopass;S:BuddyOS-Setup;;` (phone joins in 1 tap).
  - Step 2 QR (auto-switches on `WIFI_EVENT_AP_STACONNECTED`): direct portal URL (`http://192.168.4.1/` or `:8080`).
  - Stops SoftAP and restores `WIFI_MODE_STA` + Wi-Fi power save immediately on submit or close.

## Motion, 80 MHz QSPI & Hardware `0x51` Fade Transitions (`v0.4.8`)

- **CO5300 QSPI bus & scheduling:** `buddy_board.c` initializes the CO5300 QSPI panel directly at **80 MHz** write-only half-duplex (double the BSP default 40 MHz) with **24-line double-buffered internal DMA strips** (`23 KB` each, 20 strips per full frame, `< 32 KB` ESP32-S3 SPI DMA max), and boosts LVGL's `"swdraw"` threads to **FreeRTOS priority 6** (`CONFIG_LV_DRAW_THREAD_PRIO=4` in Kconfig + runtime `vTaskPrioritySet(..., 6)` matching `esp_lv_adapter`) so Wi-Fi/Tailscale/telemetry workers do not preempt rendering.
- **No hardware TE pin on Waveshare PCB:** Verified against the Waveshare 2.16" schematic: `{0x35, 0x00}` enables TE internally on CO5300, but `LCD_TE` is left unconnected (unlike the 2.06" board), so `TEAR_AVOID_MODE_NONE` is used.
- **Page & modal transitions (Hardware Dip-to-Black `0x51`):** Full-screen switches (`Pebble ↔ Hub/T3/Avisos/Sistema/Modules`, `Diag Menu ↔ Sub-pages`, `QWERTY` & `QR` modals) ramp CO5300 panel brightness `0x51` down to `0` (`45 ms`, `ease_out`), swap pages and wait for `LV_EVENT_REFR_READY` while the AMOLED panel is completely dark (zero visible tearing, zero extra render cost), then ramp `0x51` back up (`75 ms`, `ease_in` for perceptual gamma smoothness).
- **60 Hz adaptive boost + instant touch wake (`buddy_ui_anim_boost`):** Idle UI runs at power-friendly **30 Hz (`33 ms`)**, automatically boosting to **240 MHz CPU + 60 Hz (`16 ms`)** immediately on global `LV_EVENT_PRESSED` (`lv_indev_add_event_cb`, 450 ms request), during transitions, vertical scrolling (`LV_EVENT_SCROLL` on every `buddy_ui_create_page_shell` body), and compact in-place micro-animations:
  - **Stepper bars & switches:** `140 ms` `LV_ANIM_ON` brightness/volume bar fills (`~2.7%` of screen) and native `lv_switch` glide (`~1.4%`).
  - **Pebble face:** Spring-physics eyes (`~10%` of screen at rest, up to ~22% during smile poses) + cheerful wake bounce (`buddy_ui_pebble_wake(true)`). See *Pebble Face Personality* above.
- **On-device timing (v0.5.5)** uses the existing Diag display callback for all screens. Only LVGL refreshes submitting pixels count. `/api/pm` groups normal, boosted, confetti and benchmark refreshes separately. `total_us`, `max_us` and `over_budget` measure REFR_START through REFR_READY against the active display timer period (33/16/1 ms). This includes layout and flush waits. Final asynchronous DMA and panel scanout can continue afterwards. `fps_x10` measures completed intervals over the last continuous half-second window or longer. Check `age_ms` for staleness. Group/period changes and gaps over half a second reset the window.
- **Unattended work on battery** dims at 60 s and turns the panel off at 180 s. The screen stays dim for an unanswered question. See [Power management](power-and-battery.md).
- **LVGL built-in font glyph rule:** `lv_font_montserrat_*` only covers ASCII `0x20..0x7E` plus FontAwesome symbols (`LV_SYMBOL_*`). Never put raw UTF-8 `·` (`U+00B7`) or em-dash `—` in standard `UI_FONT_*` labels. For Spanish user content (e.g., `CONFIG_BUDDY_PLUGIN_MESSAGES` and Pebble message alerts), use `UI_FONT_ES_{SMALL,BODY,TITLE,HEADING}` (`main/ui/fonts/buddy_fonts.h`), which cover ASCII + Latin-1 (`á é í ó ú ü ñ Ñ ¡ ¿`) + `♥` (`U+2665`) and fall back cleanly to `lv_font_montserrat_*` for `LV_SYMBOL_*`.
