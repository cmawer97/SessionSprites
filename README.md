# SessionSprites

SessionSprites is a tiny desk display for up to four concurrent Codex CLI and Claude Code sessions. It runs on an ESP32-2432S028R “Cheap Yellow Display” (CYD) and shows each session on a black adaptive tile with its source, project, short ID, state, age, and animated ASCII emoji.

The display talks directly to each coding machine over the local network. There is no always-running host process, cloud service, MQTT broker, database, Docker container, or inbound firewall rule.

```text
Codex / Claude lifecycle hook
             |
             v
      host/bridge.py  --authenticated HTTP-->  ESP32 display
```

Only the provider name, session ID, working-directory basename, state, timestamp, and available quota percentages are sent. Prompts, responses, tool calls, transcript paths, and file contents are discarded.

## Features

- Adaptive layouts for one to four sessions: full screen, two columns, one-plus-two, or a 2×2 grid
- Playful animated state faces: thinking, celebrating, blinking, acknowledging, sleeping, and error reactions
- Bright blue Codex/ChatGPT characters and bright orange Claude characters on an always-black background
- Non-blocking pop-in and wave/shrink removal transitions
- Tap for detail view; long-press an attention tile to acknowledge it locally
- Automatic Wi-Fi reconnection, stale-session cleanup, and backlight sleep when empty; tap to wake it for 10 seconds
- ChatGPT and Claude subscription quota bars when their documented local interfaces expose them
- Authenticated direct events and optional authenticated over-the-air firmware updates
- Mock mode for developing the UI without hooks or Wi-Fi
- One standard-library Python client for Windows, macOS, and Linux

## Hardware

The tested device is a two-USB ESP32-2432S028R with:

- original dual-core ESP32-WROOM-32, 4 MB flash, no PSRAM
- 2.8-inch 320×240 TFT in landscape orientation
- ST7789 display controller using SPI mode 3
- XPT2046 resistive touch controller
- CH340 USB-to-serial interface
- 2.4 GHz Wi-Fi

CYD boards also ship with ILI9341 displays. Both firmware environments are included:

- `cyd-st7789` — default and confirmed on the tested two-USB board
- `cyd-ili9341` — try this if the ST7789 build produces a white, inverted, or badly coloured screen

Flashing replaces the firmware currently on the board, including NMMiner/NerdMiner. A USB data cable is required for the first flash.

## Repository layout

```text
firmware/                 PlatformIO Arduino firmware
  include/config.example.h  safe configuration template
  src/main.cpp              display, touch, Wi-Fi, HTTP, and OTA code
host/bridge.py            portable hook client and installer
host/test_bridge.py       focused standard-library test
hooks/                    manual Codex and Claude configuration examples
```

## 1. Clone the repository

```bash
git clone https://github.com/cmawer97/SessionSprites.git
cd SessionSprites
```

Python 3.10 or newer is required on each coding machine. The hook client has no third-party Python dependencies.

## 2. Configure the firmware

Create the ignored local configuration.

Windows PowerShell:

```powershell
Copy-Item firmware\include\config.example.h firmware\include\codex_status_config.h
python -c "import secrets; print(secrets.token_hex(24))"
```

macOS or Linux:

```bash
cp firmware/include/config.example.h firmware/include/codex_status_config.h
python3 -c 'import secrets; print(secrets.token_hex(24))'
```

Edit `firmware/include/codex_status_config.h` and set:

```cpp
#define MOCK_MODE false
#define WIFI_SSID "your-2.4-ghz-wifi"
#define WIFI_PASSWORD "your-wifi-password"
#define DEVICE_HOSTNAME "session-sprites"
#define EVENT_PORT 8765
#define EVENT_TOKEN "paste-the-random-token-here"
#define OTA_PASSWORD "a-separate-strong-password"
```

`EVENT_TOKEN` is shared with the hook clients and should contain at least 40 random characters. `OTA_PASSWORD` is independent; leave it empty to disable OTA updates.

The local configuration is ignored by Git. Never put real credentials in `config.example.h`.

## 3. Install PlatformIO and build

If PlatformIO is not already installed, keep it inside this checkout.

Windows PowerShell:

```powershell
py -3 -m venv .venv
& .\.venv\Scripts\python.exe -m pip install platformio
$env:PLATFORMIO_CORE_DIR = "$PWD\.platformio"
& .\.venv\Scripts\platformio.exe run -d firmware -e cyd-st7789 -e cyd-ili9341
```

macOS or Linux:

```bash
python3 -m venv .venv
. .venv/bin/activate
python -m pip install platformio
export PLATFORMIO_CORE_DIR="$PWD/.platformio"
platformio run -d firmware -e cyd-st7789 -e cyd-ili9341
```

The project pins Espressif32 7.0.1, LovyanGFX 1.2.21, and ArduinoJson 7.4.3. PlatformIO downloads them into the ignored project cache on the first build.

## 4. Flash through USB

Connect the CYD using its USB-to-serial data port, then list detected ports:

```powershell
& .\.venv\Scripts\platformio.exe device list
```

```bash
platformio device list
```

Flash the default ST7789 build. Omit `--upload-port` if only one serial device is connected.

Windows example:

```powershell
& .\.venv\Scripts\platformio.exe run -d firmware -e cyd-st7789 -t upload --upload-port COM5
```

macOS/Linux example:

```bash
platformio run -d firmware -e cyd-st7789 -t upload --upload-port /dev/ttyUSB0
```

Use the port reported on your machine; macOS commonly uses `/dev/cu.usbserial-*` and Linux commonly uses `/dev/ttyUSB*`.

If the upload cannot enter the bootloader:

1. Hold **BOOT**.
2. Press and release **RESET**.
3. Start the upload command.
4. Release **BOOT** when writing begins.
5. Press **RESET** once after flashing if the application does not start automatically.

Monitor boot diagnostics at 115200 baud:

```powershell
& .\.venv\Scripts\platformio.exe device monitor --baud 115200
```

On Linux, serial access may require membership in the distribution’s `dialout` or `uucp` group.

## 5. Configure every coding machine

The board prints its IP address and event URL over serial. Clients can use that IP or the mDNS name `session-sprites.local`.

Run the interactive client setup on every Windows, macOS, or Linux machine that runs Codex or Claude:

```powershell
python host\bridge.py configure
```

```bash
python3 host/bridge.py configure
```

Enter:

- the board IP or `session-sprites.local`
- port `8765`
- the same `EVENT_TOKEN` used by the firmware

This writes ignored `host/client_config.json`. Copy the token between machines privately; do not commit that file.

All machines and the display must be on the same LAN, with wireless client isolation disabled. The ESP32 only supports 2.4 GHz Wi-Fi, though clients may be on another band of the same LAN. Hook traffic is outbound from each computer, so no PC or Mac inbound-firewall exception is required. Do not expose port 8765 to the internet.

If `.local` discovery is unreliable, use the numeric IP and reserve it in the router’s DHCP settings.

Run the client test:

```powershell
python host\test_bridge.py
```

```bash
python3 host/test_bridge.py
```

The test covers lifecycle normalization, simultaneous IDs, bearer authentication, private-content redaction, quota parsing, cancellation monitoring, and non-destructive hook merging.

## 6. Enable Codex hooks

Install the lifecycle hooks globally so Codex sessions in every repository are tracked:

```powershell
python host\bridge.py install codex
```

```bash
python3 host/bridge.py install codex
```

The installer atomically merges hooks into `~/.codex/hooks.json` and preserves unrelated entries. Start a new Codex session, run `/hooks`, inspect the generated absolute command, and trust it.

| Codex event | Display action |
| --- | --- |
| `SessionStart` | idle |
| `UserPromptSubmit` | working |
| `PermissionRequest` | attention |
| `PostToolUse` | working |
| `Stop` | done |
| `SessionEnd` | remove |

Codex can defer `SessionEnd` after `/quit`. The happy `done` character therefore remains visible for `DONE_VISIBLE_SECONDS` (15 seconds by default), while an explicit `SessionEnd` starts its removal animation immediately.

Codex does not currently expose a cancellation lifecycle hook. After `UserPromptSubmit`, the client starts a detached helper which tails the hook's `transcript_path` for the current CLI's small `turn_aborted` or `task_complete` metadata record. An aborted turn returns to `idle`; a completed turn is left to the normal `Stop` hook. The helper reads bounded lines, ignores prompts and responses, and exits when that exact `turn_id` finishes. Codex documents `transcript_path` but warns that its JSONL format is not stable; this fallback is verified against Codex CLI 0.144.4 and fails harmlessly if the format changes.

On session start, stop, prompt submission, and cancellation, the client asks the installed `codex app-server` for available ChatGPT quota windows and sends only their percentages and durations. Some account plans expose only one weekly window; the display shows whichever windows Codex returns. API-key-only sessions do not expose ChatGPT subscription allowance through this interface. Codex `/status` and `/usage` remain authoritative.

The equivalent manual configuration is in [`hooks/codex-hooks.json`](hooks/codex-hooks.json).

## 7. Enable Claude Code hooks

Run on each machine that uses Claude Code:

```powershell
python host\bridge.py install claude
```

```bash
python3 host/bridge.py install claude
```

The installer atomically merges lifecycle hooks into `~/.claude/settings.json`. When no status line exists, it also installs one that forwards Claude’s documented five-hour and seven-day quota percentages after they become available:

```text
[Sonnet] | ctx 18% | 5h 24% | 7d 41%
```

An existing status line is preserved. To replace it deliberately:

```bash
python3 host/bridge.py install claude --replace-statusline
```

Claude mappings also include permission notifications as `attention`, `PostToolBatch` as `working`, and `StopFailure` as `error`. The manual configuration is in [`hooks/claude-settings.json`](hooks/claude-settings.json).

Hook emission has a one-second connection timeout, catches all errors, prints `{}`, and exits successfully. Codex cancellation monitoring is launched independently of the display response, so a slow or unavailable display will not interrupt Codex or leave the helper unstarted.

## Using the display

| State | Character animation | Meaning |
| --- | --- | --- |
| idle | relieved face | session open, waiting for input |
| working | thinking face | assistant is processing |
| attention | hugging face | permission or user action needed |
| done | randomized smile, grin, wink, salute, halo, or sunglasses | turn completed |
| error | screaming face | turn failed |
| offline/stale | sleeping face | network or freshness problem |

- Tap a tile to open or close its detail view.
- Long-press an attention tile for about 0.8 seconds to switch it to the cheerful `ACK` animation locally.
- `idle` and `done` tiles dismiss after `DONE_VISIBLE_SECONDS` (15 seconds by default).
- When the last tile disappears, the LCD clears and its backlight switches off. Wi-Fi, touch, events, and OTA remain active so the next event wakes it.
- Tap the sleeping screen to show the empty-session and network status for 10 seconds. Another tap restarts the timer; a session event replaces it immediately.
- The empty screen also shows up to the three most recently reported subscription-usage cards, newest first. Values are cached in RAM and labelled with their age; hooks and Claude’s status line refresh them when the provider exposes new usage.

Each terminal supplies its own session ID, so multiple sessions on the same or different computers occupy separate tiles. The newest four are retained.

## Mock mode and smoke test

Leave `MOCK_MODE true` in a fresh example configuration to test the screen without Wi-Fi. It renders four black tiles showing working, attention, done, and error animations in both provider colours plus mock quota bars.

Before relying on live sessions:

1. Confirm the mock 2×2 grid is landscape, borderless, black, and has blue Codex and orange Claude faces.
2. Tap every tile and verify detail view opens and closes.
3. Verify the thinking bubbles, happy bounce, attention blink, and error shake animate without whole-screen flicker.
4. Long-press the attention tile and verify its face changes to the `ACK` animation.
5. Set `MOCK_MODE false`, rebuild, and confirm serial prints a Wi-Fi address and `/event` URL.
6. Start one to four coding sessions and verify new faces pop in before settling into the active animation.
7. End them and verify each face waves and shrinks before the layout contracts; the final tile should clear and the backlight should switch off.
8. After a quota-bearing event, tap the sleeping screen and verify one to three usage cards resize as full, split, or one-plus-two layouts, remain lit for 10 seconds, then clear and sleep again.
9. Disconnect and restore Wi-Fi to verify the black offline banner and automatic reconnection.

## OTA updates

OTA is available after the first USB flash when `OTA_PASSWORD` is non-empty. Build the firmware normally, then run Espressif’s OTA uploader from the PlatformIO package cache.

Windows PowerShell:

```powershell
$otaPassword = (Select-String firmware\include\codex_status_config.h -Pattern '^#define OTA_PASSWORD "(.+)"$').Matches.Groups[1].Value
& .\.venv\Scripts\python.exe .platformio\packages\framework-arduinoespressif32\tools\espota.py -i session-sprites.local -p 3232 -a $otaPassword -f firmware\.pio\build\cyd-st7789\firmware.bin
```

macOS/Linux:

```bash
ota_password=$(sed -n 's/^#define OTA_PASSWORD "\(.*\)"/\1/p' firmware/include/codex_status_config.h)
python .platformio/packages/framework-arduinoespressif32/tools/espota.py -i session-sprites.local -p 3232 -a "$ota_password" -f firmware/.pio/build/cyd-st7789/firmware.bin
```

Use the board’s IP if mDNS is unavailable. OTA is password-authenticated and reboots the board after upload.

## Hardware tuning

All hardware knobs are explicit in `firmware/include/codex_status_config.h`:

- `TFT_ROTATION`, `TFT_INVERT`, `TFT_RGB_ORDER`, `TFT_SPI_MODE`
- `DISPLAY_BRIGHTNESS`, `DONE_VISIBLE_SECONDS`, `SESSION_STALE_MINUTES`
- `TOUCH_X_MIN/MAX`, `TOUCH_Y_MIN/MAX`, `TOUCH_ROTATION_OFFSET`
- `TOUCH_DEBUG`, `TOUCH_LONG_PRESS_MS`

The confirmed defaults are display rotation 3, ST7789 SPI mode 3, touch rotation offset 4, X bounds 200–3700, and Y bounds 240–3800.

### Troubleshooting

| Symptom | What to try |
| --- | --- |
| White, inverted, or corrupt display | Build `cyd-ili9341`; otherwise change one of `TFT_INVERT`, `TFT_RGB_ORDER`, or `TFT_SPI_MODE` at a time |
| Display is upside down | Change `TFT_ROTATION` by 2 and recalibrate touch rotation |
| Touch is mirrored or axes are swapped | Try `TOUCH_ROTATION_OFFSET` values 0–7 |
| Touch direction is right but misses edges | Enable `TOUCH_DEBUG` and tune the four raw bounds in small steps |
| No serial port appears | Try the other USB connector/cable and confirm it is a data cable; install a CH340 driver if the OS lacks one |
| Upload cannot connect | Use the BOOT/RESET sequence above and close any serial monitor using the port |
| Hooks run but no tile appears | Verify the board IP, port, token, LAN isolation, and serial diagnostics; prefer the IP over `.local` on slow Windows networks |
| A happy face remains briefly after `/quit` | This is the configured `DONE_VISIBLE_SECONDS` grace period, not transcript activity |

To calibrate touch, set `TOUCH_DEBUG true`, rebuild, and watch serial while touching all four corners and the centre. Keep `TFT_ROTATION` fixed while adjusting the touch values.

## Protocol and security boundaries

The ESP32 accepts authenticated `POST /event` requests on port 8765. It incrementally reads at most 3072 HTTP bytes, parses at most 2048 JSON bytes, validates every field and length, stores at most four sessions and three recent subscription-usage records, and uses local receipt time for displayed age and stale cleanup. Usage values are not persisted across a reboot.

Example state event:

```json
{"id":"session-id","source":"codex","project":"project-name","state":"working","updated":1234567890,"limits":[{"label":"1w","used":12,"minutes":10080}]}
```

Example removal event:

```json
{"id":"session-id","source":"codex","remove":true,"updated":1234567890}
```

Events use plain HTTP plus a shared bearer token and are intended only for a trusted LAN. Do not port-forward the event or OTA ports. The ESP32 has no PSRAM and the firmware allocates no full-screen double buffer.

## References

- [Codex hooks](https://learn.chatgpt.com/docs/hooks)
- [Codex app-server account and rate-limit RPCs](https://learn.chatgpt.com/docs/app-server)
- [Claude Code hooks](https://code.claude.com/docs/en/hooks)
- [Claude Code status-line quota fields](https://code.claude.com/docs/en/statusline)
- [PlatformIO Core installation](https://docs.platformio.org/en/latest/core/installation/index.html)
- [ESP32 Cheap Yellow Display community examples](https://github.com/witnessmenow/ESP32-Cheap-Yellow-Display)
- [CYD hardware reference](https://esp3d.io/esp3d-tft/version_1x/hardware/esp32/sunton-28-2432/)
- [NMMiner](https://github.com/NMminer1024/NMMiner)

## License

SessionSprites is available under the [MIT License](LICENSE).
