# MusicBox firmware v0.30

A music box for small children. Put a printed plate (with a QR code) on top of the box and tap
it: the box reads the plate with its camera and plays the folder the plate stands for. Parents
set everything up in a web page served by the box.

Custom PCB with an ESP32-S3 (16 MB flash, 8 MB PSRAM), OV5640 autofocus camera, I2S amplifier,
WS2812 LED strip, LIS3DHTR accelerometer (taps), IP5306 battery charger and an SD card for the
music. Schematic: [Schematic v1.2.2](../Schematic/SCH_ESP32-S3-CAM-WROMM-N8R8-v1.2.2_2026-11-09.json), 3D case v4.1 in [3D-Files](../3D-Files/).

## Using the box

### Plates

A plate's QR code holds `folder;palette`, for example `14;14`:

- `folder`: the folder on the SD card (`/14`)
- `palette`: LED colours when the folder has no lights of its own (FastLED palette number, wraps at 8)

A folder that contains a `stream.url` file is a web radio "virtual folder": the plate plays
that stream (needs Wi-Fi with internet).

### Taps

| Gesture | Action |
|---|---|
| Single tap on top | Read the plate and play its folder |
| Double tap on top | Stop |
| Double tap right / left | Next / previous song |
| Double tap back / front | Louder / quieter |

- Taps only work about 3 s after start-up (the camera autofocus shakes the box while it starts).
  The LED strip stays dark while the box starts and flashes white 3 times when taps work.
- Next/previous while nothing plays continues the last folder (lost after a restart or sleep).
- The Tapping tab has a test mode and sliders for the detection thresholds.

### Play modes per folder

Set on the Files tab when a folder is open ("When a plate starts this folder"):

- **Play one song / several songs**: random songs, then stop. Next/previous don't count.
- **Play continuously**: random songs until stopped.
- **Audio book**: the files play in name order, without a song limit. The box remembers the
  file and the position, saved to flash every 15 s and on stop, pause and skip, so it
  continues there even after the box was switched off. After the last file the bookmark is
  cleared and the next start is at the first file. The folder page shows "Stopped at …" with a
  **Start over** button. Picking a file on the web page starts that file from its beginning.

  Files of an audio book must sort correctly by name, so number them by part:
  `001_…_Teil_1.mp3`, `002_…_Teil_2.mp3`, …

Each folder can also have a display name (shown next to the number) and its own lights
(effects: palette, solid, gradient, breathe, flow, rainbow, sparkle).

### The USB socket

Chosen on the System tab under "USB socket":

| Mode | What happens |
|---|---|
| **Charge** (default) | The box charges. When a computer is connected, the web page shows "💻 The USB is plugged into a computer" with a button to give it the SD card. The box doesn't show up as a drive until then. |
| **SD card drive** | A connected computer gets the SD card as a USB drive by itself. |
| **Debugging** | The socket is the chip's serial/JTAG port: log messages, serial commands, flashing over USB. |

- Only the SD card is shown to the computer, never the flash with the settings.
- While the computer has the card the box can't play from it. Every tab shows
  "💻 The SD card is with the computer" with the button **Use the SD card in the box**.
- The box gets the card back when the computer ejects the drive, when the cable is unplugged,
  or with that button. Eject on the computer first: pulling the card away from a computer that
  still has it mounted can damage files and leaves the "not properly unmounted" flag set
  (Windows then asks to scan the drive).
- **Force debugging** and **Force SD card to computer** (System tab) work even when the box
  didn't notice the computer.
- Charge ↔ SD card drive switches at once; switching to or from Debugging restarts the box.
- Copying runs at about 230 KB/s (limit of the USB library in this framework, full-speed USB).
  For large amounts of music, take the SD card out and use a card reader.

### Web page

Join the box's Wi-Fi network or the same network as the box and open its IP address. Without a
known network the box opens the setup network `MusicBox-Setup`. Default password: `musicbox`
(reset over USB serial with `pw <new>` in debugging mode).

Tabs: Player, Files (upload, folders, play modes, names, lights), Tapping, Schedule (allowed
times per day with volume and light limits), Battery (IP5306 options, deep sleep), Wi-Fi,
System (password, USB socket, firmware update), Camera (last 50 acquisitions, recognition
area), Analyse (memory, tasks, restarts, sound dropouts, camera state).

### Power

- Deep sleep after the time set on the Battery tab without music, taps or an open web page
  (not while charging unless enabled, and not while a computer has the SD card).
- Tapping or moving the box wakes it.
- The camera sensor goes into standby 3 s after its last use and wakes in about 210 ms when a
  plate is read (overlapping the time the white LEDs need to settle).

## Building and flashing

Use PlatformIO Core **6.2.0** from pip (the 6.2.0-post.1 in `~/.platformio/penv` rejects the
pioarduino platform):

```
python3 -m venv pioenv && pioenv/bin/pip install platformio==6.2.0
pioenv/bin/pio run                    # build
pioenv/bin/pio run -t upload          # flash over USB (debugging mode only)
```

Set `UV_OFFLINE=1` when pypi can't be reached. The version number is `FW_VERSION` in
`platformio.ini`.

- **Over Wi-Fi**: System tab → Firmware update with `.pio/build/esp32-s3-devkitc-1/firmware.bin`,
  or `POST /api/ota` (multipart, logged in). A new firmware counts as good after 60 s; if it
  restarts earlier (crash, or a USB mode change), the box goes back to the previous one. Wait a
  minute after an update before switching the USB mode.
- **Over USB**: only in debugging mode (in Charge / SD card drive mode the serial port is gone).
  Use "Force debugging" first, or hold BOOT while plugging in.
- The web page (`src/webserver/index.html`) is gzipped into `src/webserver/web_assets.h` by
  `extra_scripts/embed_webfiles.py` at build time.

### Flash layout (16 MB)

| Partition | Offset | Size | Contents |
|---|---|---|---|
| nvs | 0x9000 | 20 KB | Wi-Fi driver data |
| otadata | 0xE000 | 8 KB | which app slot runs |
| app0 | 0x10000 | 7 MB | firmware slot 1 |
| app1 | 0x710000 | 7 MB | firmware slot 2 (OTA) |
| config | 0xE10000 | 1.9 MB | LittleFS: `/.config/settings.json`, `/folders/<path>/.name`, `.playcount`, `.lights`, `.audiobook`, `.bookmark` |
| coredump | 0xFF0000 | 64 KB | crash dump |

Music is only on the SD card (SD_MMC 4-bit 40 MHz, falls back to 1-bit). The camera log keeps
JPEG + JSON per frame in the hidden folder `/.camlog` on the card.

### Pins (board v1.2.x, `variants/v1.2.x/pins_arduino.h`)

| Function | GPIO |
|---|---|
| WS2812 strip | 1 |
| I2S DIN / BCLK / LRCLK | 39 / 40 / 41 |
| I2C SDA / SCL (LIS3DHTR, IP5306) | 42 / 44 |
| SD CLK / CMD / D0–D3 | 7 / 6 / 15, 16, 4, 5 |
| Camera XCLK / PCLK / VSYNC / HREF | 10 / 13 / 8 / 3 |
| Camera D2–D9 | 21, 48, 38, 47, 14, 12, 11, 9 |
| Camera SDA / SCL / PWDN | 17 / 18 / 46 |
| Accelerometer INT1 (deep sleep wake) | 2 |
| USB D− / D+ | 19 / 20 |

## Source overview

| Path | Contents |
|---|---|
| `src/main.cpp` | start-up, tasks, serial commands |
| `src/audio_utils/` | player task (playlists, audio books, streams, seek), MP3 length reader |
| `src/camera/` | QR reading (quirc), sensor standby, camera log |
| `src/i2c/` | tap detection (LIS3DHTR), charger (IP5306) |
| `src/led/` | LED effects, start-up dark / ready flash |
| `src/media/` | SD card, per-folder settings in flash, card lending for USB |
| `src/usb/` | USB SD card drive (TinyUSB MSC), USB modes |
| `src/power/` | deep sleep, low-memory safety restart |
| `src/schedule/` | allowed times, volume and light limits |
| `src/settings/` | settings file (JSON in flash) |
| `src/webserver/` | web page and JSON API |
| `src/wifi/` | Wi-Fi networks, setup access point |

### Serial commands (debugging mode, 115200 baud)

`play <folder>`, `stop`, `next`, `prev`, `scan`, `snap`, `blink`, `lis`, `status`, `ls`,
`vol <0-21>`, `sleep`, `memtest`, `pw <password>`, `wifi <ssid>;<password>`, `ip`,
`sum <path>`. Anything else prints the list.

### Web API (JSON)

Log in with `POST /api/login` `{"password": "…"}` (sets a cookie); `GET /api/session` tells
whether the cookie is still valid.

- Status: `GET /api/status`, `/api/analyse`, `/api/settings`; `POST /api/settings`
- Player: `POST /api/player` (`play`, `stop`, `next`, `prev`, `pause`, `seek`), `/api/volume`
- Files: `GET /api/fs/list?path=`; `POST /api/fs/mkdir`, `/api/fs/delete`, `/api/fs/stream`,
  `/api/fs/folder` (`playCount`, `name`, `audiobook`, `startOver`), `/api/fs/upload`
- USB: `GET /api/usb`; `POST /api/usb` with `{mode: "charge"|"drive"|"debug"[, force]}`,
  `{lend: true[, force]}`, `{giveBack: true[, force]}`
- Lights: `GET/POST /api/lights`, `POST /api/lights/preview`
- Camera: `GET /api/camera/log`, `/api/camera/image`; `POST /api/camera/scan` (`test`, `play`, `picture`)
- Taps: `GET /api/tap/log`, `POST /api/tap/test`
- Wi-Fi: `GET/POST /api/wifi/scan`, `POST /api/wifi/connect`, `/api/wifi/forget`
- System: `POST /api/password`, `/api/time`, `/api/sleep`; `GET/POST /api/ota`

## Things to know

- Internal RAM is the scarce resource. The USB library takes 32 KB of it, so several task
  stacks were trimmed in v0.29 (web server 10 KB, audio 12 KB, Wi-Fi 5 KB). Idle free internal
  RAM is about 35 KB; the box restarts itself when idle below 20 KB.
- Tasks whose stack is in PSRAM (QR, LEDs, taps) must never touch flash; file access goes
  through the audio task.
- HTTPS streams need mbedTLS allocations in PSRAM (set in `main.cpp`).

## Version history

| Version | Changes |
|---|---|
| 0.30 | USB modes Charge (default) / SD card drive / Debugging, one-line USB banner, force buttons, camera standby when unused, taps paused while a computer has the card |
| 0.29 | SD card as USB drive, button to take the card back, RAM savings |
| 0.28 | Audio book mode, LEDs dark at start-up and 3 flashes when ready |
| 0.27 | Faster QR reading, camera log and recognition area, OTA sleep fix, next/previous continues the last folder |
| 0.26 | Folder display names |
| 0.25 | Fast folder listing, SD card 4-bit 40 MHz |
| 0.24 | Music on the SD card, flash only for settings, firmware update over Wi-Fi |
| 0.22 | Library updates |
| 0.18 | Original version |
