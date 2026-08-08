# Project context

ESP32-S3 firmware for a desk-side Codex usage monitor on a **Waveshare ESP32-S3-Touch-AMOLED-2.16** board (480×480 square AMOLED). Connects to a host daemon over BLE; daemon polls Anthropic API for usage data.

This file is for future Codex sessions to bootstrap quickly. Read this first.

## Hardware (critical pins)

- Display: **CO5300** AMOLED via QSPI (CS=12, SCLK=38, SDIO0..3=4..7, RST=2)
- Touch: **CST9220** via I2C (SDA=15, SCL=14, INT=11, addr=0x5A)
- PMU: **AXP2101** on same I2C bus (addr=0x34) — battery, USB VBUS, PWR button IRQ
- IMU: **QMI8658** on same I2C bus (addr=0x6B) — accelerometer for auto-rotation
- Mic ADC: **ES7210** on same I2C bus (addr=0x40), I2S (BCLK=9, LRCK=45, DIN=10, MCLK=16)
- Buttons: GPIO 0 (left → enter/hold Chat voice), GPIO 18 (right → Shift+Tab/mode-toggle), AXP PKEY (middle → cycle screens; Chat exits to Splash)

## Architecture

```text
main.cpp        — setup(), loop(), button polling (left→Chat voice, right→Shift+Tab, mid→cycle), rotation flash
display_cfg.h   — pin defines, extern object decls
ui.{h,cpp}      — multi-screen UI; Chat is the main DeskPet voice screen
splash.{h,cpp}  — DeskPet MP4 animation screen using compressed indexed frames
deskpet_anim.{h,cpp} — DeskPet animation decoder/player
imu.{h,cpp}     — accelerometer-driven rotation tracker (returns 0..3)
power.{h,cpp}   — AXP2101 wrapper (battery %, charging, VBUS, PWR button)
touch.{h,cpp}   — minimal tap detector → ui_toggle_splash() (Usage/Splash) or ble_clear_bonds() (BT reset zone)
ble.{h,cpp}     — NimBLE peripheral: custom data service + HID keyboard
voice.{h,cpp}   — ES7210 + I2S PCM capture; Ask-page left button streams audio over BLE
data.h          — UsageData struct
icons.h         — icon arrays. Battery (5×) are RGB565A8 with alpha; rest are raw RGB565.
logo.h          — 80×80 RGB565 logo
font_*.c        — pre-compiled LVGL 9 bitmap fonts (Tiempos 56, Styrene 48/28/24/20, Mono 32)
deskpet_animations.h — generated from logo/DeskPet-mp4/*.mp4, do not hand-edit
```

## Build / flash

```bash
pio run -d firmware                                       # build
pio run -d firmware -t upload --upload-port /dev/ttyACM0  # flash (binary path uses USB JTAG)
```

`/home/hermann/.platformio/penv/bin/pio` if `pio` isn't on PATH.

Device shows up as `/dev/ttyACM0` (Espressif USB JTAG/serial debug unit). No boot-mode gymnastics needed — direct flash works.

## QA your own UI changes — don't ask the user

The firmware ships a `screenshot` serial command that dumps the LVGL framebuffer over `/dev/ttyACM0`. `./screenshot.sh out.png /dev/ttyACM0` captures a 480×480 PNG. **Use this on every UI iteration** — Read the PNG with the Read tool, verify the change visually, iterate.

The boot screen is `SCREEN_SPLASH` and only advances on a physical button press, so a fresh flash will sit on the splash. To screenshot the screen you're actually editing without asking the user to press a button, **temporarily change the default boot screen** in `main.cpp` (search for `ui_show_screen(SCREEN_SPLASH);`) to `SCREEN_USAGE` / `SCREEN_CONTROLLER` / `SCREEN_BLUETOOTH`, do your iteration, then revert before committing.

## Critical gotchas

1. **CO5300 cannot rotate.** Its MADCTL only supports axis flips, not column/row exchange. Rotation is done by **CPU pixel remapping in `my_flush_cb`** in main.cpp. We use **PARTIAL render mode with strip rotation** (small 480×40 strips, fast). On rotation change → AMOLED brightness flash → force redraw.
2. **OPI PSRAM** required: `board_build.arduino.memory_type = qio_opi` in platformio.ini. Without this, `MALLOC_CAP_SPIRAM` returns NULL and the screen is black.
3. **pioarduino platform required.** GFX Library for Arduino needs Arduino Core 3.x (`esp32-hal-periman.h`), not the 2.x that standard `espressif32` ships. We pin `pioarduino/platform-espressif32` 55.03.38-1.
4. **LVGL 9 font patching.** `lv_font_conv` outputs LVGL 8 format. Must remove `#if LVGL_VERSION_MAJOR >= 8` guards, drop `.cache` field, add `.release_glyph`, `.kerning`, `.static_bitmap`, `.fallback`, `.user_data`. Without patching, fonts render invisible.
5. **Touch reading must be centralized.** CST9220's `getPoint()` does a full I2C transaction. Calling it from multiple places consumed each other's data and broke input. `touch_read()` is called once per loop in main.cpp; both LVGL `my_touch_cb` and `touch.cpp` read from shared `touch_pressed/touch_x/touch_y` state.
6. **CO5300 needs even-aligned flush regions.** `rounder_cb` enforces this.
7. **Touch `setSwapXY(true)` and `setMirrorXY(true, false)`** are the empirically-correct values for default rotation 0. IMU rotation logic doesn't change touch mapping (it does CPU-side rotation of the rendered pixels, so LVGL still thinks the display is portrait at 0°).
8. **LVGL RGB565A8 is planar.** `w*h` RGB565 pixels followed by `w*h` alpha bytes; `data_size = w*h*3`, `stride = w*2`. Use `init_icon_dsc_rgb565a8()` for icons that overlap non-uniform backgrounds (e.g. battery over splash). Lucide source PNGs are black-on-transparent — converter must tint to white or icons render invisible. See `tools/png_to_lvgl.js`.

## Icons

`tools/png_to_lvgl.js <input.png> <symbol> [W_MACRO] [H_MACRO] [--tint=RRGGBB | --no-tint]` converts an alpha PNG to RGB565A8. Default tint is white (`0xFFFFFF`) — necessary for Lucide PNGs. Splice output into `firmware/src/icons.h` and use `init_icon_dsc_rgb565a8()` in ui.cpp. Currently only the 5 battery icons use this format; the rest are still raw RGB565 baked over the panel background, fine because they live inside opaque zones.

## DeskPet animations

DeskPet animations are sourced from MP4 files under `logo/DeskPet-mp4/`.
The current catalog is:

- `01-idle.mp4`
- `02-happy.mp4`
- `03-sleepy.mp4`
- `04-curious.mp4`
- `05-angry.mp4`
- `06-love.mp4`
- `07-charging.mp4`
- `08-low-battery.mp4`
- `09-speaking.mp4`
- `10-listening.mp4`
- `11-transcribing.mp4`

Pipeline:

```bash
python3 tools/generate_deskpet_animations.py  # → firmware/src/deskpet_animations.h
```

The generator samples each MP4 into 320×320 frames, quantizes each animation
to a 64-color RGB565 palette, and RLE-encodes indexed pixels as `(run, index)`
byte pairs. `deskpet_anim.cpp` decodes frames into PSRAM canvas buffers.

## User profile / preferences

See `~/.Codex/projects/.../memory/` files for persistent context (user is an embedded-beginner senior dev, brand-conscious, prefers iterative UI refinement, dislikes me authoring my own art when third-party assets are intended). Always read those memory files at session start.

## Recent session highlights

- Migrated from Panlee SC01 Plus (480×320 IPS) to Waveshare 2.16" AMOLED (480×480 square). Full hardware/library swap.
- Added IMU auto-rotation, battery indicator, USB-state-aware screen switching.
- Added splash screen with scraped pixel-art animations and 3-button physical input layout.
- Fonts and icons re-scaled ~1.9× for the higher-DPI panel.
- All UI margins widened to 20px to clear the rounded display corners.
- Battery icons converted to RGB565A8 alpha so they blend cleanly over the splash animations.

## Daemon / host side

Bash daemon (`daemon/Codex-usage-daemon.sh`) reads OAuth token, polls Anthropic API, sends JSON over BLE GATT. Run with `systemctl --user start Codex-usage-daemon`. The unit file's `ExecStart` is the absolute path to the script — repoint it when switching between the worktree and the main checkout.

**macOS launchd gotcha:** the active LaunchAgent currently runs `~/.clawdmeter-daemon/.venv/bin/python ~/.clawdmeter-daemon/claude_usage_daemon.py`, not the checkout copy at `daemon/claude_usage_daemon.py`. When changing daemon behavior on this Mac, update/sync `~/.clawdmeter-daemon/claude_usage_daemon.py`, install dependencies into `~/.clawdmeter-daemon/.venv`, and restart `com.user.claude-usage-daemon`.

**Discovery & resilience:**

- Connects by name (`"Codex Controller"`) on first run, caches resolved MAC at `~/.config/Codex-usage-monitor/ble-address`. ESP32 BLE addresses are factory-burned per-chip, so swapping any board invalidates the cache.
- On connect failure: cache is dropped AND device is removed from bluez (`bluetoothctl remove`) so the next scan won't re-pick a dead MAC. Multi-candidate scans pick `head -1` and let the failure cycle converge.
- `POLL_INTERVAL=60`, `TICK=5`. Inner loop wakes every 5s to detect disconnects fast; polls Anthropic when 60s elapsed OR when ESP fires a refresh request.

**GATT characteristics on service `4c41555a-...0001`:**

- `...0002` RX — daemon writes JSON usage payload here.
- `...0003` TX — firmware notifies ack/nack (daemon doesn't subscribe).
- `...0004` REQ — firmware fires `0x01` notify in `onSubscribe` if `has_received_data` is false. Daemon subscribes via `setsid bash -c "stdbuf -oL dbus-monitor … | awk …"`; awk drops a flag file the inner loop picks up. See the `feedback_dbus_monitor_pipe` memory for the three subtle gotchas (pipe buffering, busctl-exits race, `wait` blocking on pipeline jobs).
- Voice commands use the same REQ notify characteristic: `0x50` start (`sample_rate`, `channels`), `0x51` PCM16 chunks, `0x52` end, `0x53` abort. The daemon wraps PCM as WAV, transcribes with `voice_control.py`, then passes the transcript through the existing natural-language lamp control path. Runtime copies still live under `~/.clawdmeter-daemon`.

## GPT-Live DeskPet movement

- When the user explicitly asks DeskPet to nod, shake its head, or return to center during Codex voice chat, run `~/.clawdmeter-daemon/deskpetctl nod`, `shake`, or `center` respectively.
- Add `--intensity gentle` for a subtle response and `--repetitions 2` only when the user asks for emphasis. Never loop movements indefinitely.
- The CLI talks to the already-connected daemon through `~/.clawdmeter-daemon/deskpet.sock`; do not start a second Bleak connection.
- BLE RX motion packets are `[0x60, action, intensity, repetitions]`. Firmware processes them through the non-blocking `motion_tick()` state machine.
- Servo signals default to GPIO1 (pan) and GPIO3 (tilt), the otherwise-unused TF pads. Servos require an independent 5V/2A-3A supply with common ground. Never use GPIO18 or power the servos from 3.3V.
