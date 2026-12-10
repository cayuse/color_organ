# Color Organ — ESP32-C3 Audio-Reactive LED Visualizer

A real-time "color organ" that listens to ambient audio through an I2S MEMS
microphone and drives a NeoPixel LED strip in response to four frequency bands.
It auto-adapts to volume and tonal balance, exposes a WiFi web UI for live
control, persists settings to EEPROM, and supports over-the-air firmware
updates. A custom PCB (KiCad) is included.

## Hardware

- **ESP32-C3** microcontroller
- **INMP441** I2S MEMS microphone
- **WS2812 / NeoPixel** addressable LED strip (up to 500 LEDs)
- Momentary push button (mode cycling)
- Custom PCB — see the `color organ/` KiCad project

| Signal              | GPIO |
|---------------------|------|
| NeoPixel data       | 9    |
| I2S WS / LRCLK      | 7    |
| I2S SCK / BCLK      | 6    |
| I2S SD (data in)    | 10   |
| Button              | 2    |

## How it works (signal chain)

Each audio frame (256 samples @ 16 kHz) flows through:

1. **24-bit I2S capture** via DMA from the INMP441
2. **DC-blocking** first-order high-pass IIR filter
3. **Hann window** to suppress spectral leakage
4. **FFT** (arduinoFFT) → magnitude spectrum
5. **Triangular band weighting** into 4 bands — bass / low-mid / high-mid / treble
6. **Adaptive per-band auto-EQ** — each band keeps a rolling 128-sample history and
   normalizes the current energy through the **normal CDF** (z-score → `erf`), so a
   band reacts to *"how loud is this relative to what's typical for this band"*
   rather than a fixed threshold
7. **Attack / release** envelope smoothing (fast rise, slow fall)
8. **Global auto-gain** (EMA) + **perceptual gamma correction** → NeoPixel output

The net effect: the display stays lively across quiet vs. loud music and
bass-heavy vs. bright tracks with no manual tuning.

## Features

- Modes: color organ, rainbow cycler, pixel chase, single color, random-distribution organ
- **WiFi web UI** for live config (colors, pixel count, mode, brightness)
- Settings **persisted to EEPROM**
- **OTA updates** — both Arduino IDE and an in-browser web uploader
- **Built to stay up**: loop watchdog, self-recovering mic driver, non-blocking
  WiFi, crash-loop safe mode, and a health report at `/status`

## Build & flash

1. Arduino IDE 2.x (or `arduino-cli`) with **ESP32 board support 4.0.0**
   (board: *ESP32C3 Dev Module*, default 4MB partition scheme)
2. Libraries: **Adafruit NeoPixel**, **arduinoFFT**
3. Copy `secrets.h.example` → `secrets.h` and set your WiFi + OTA credentials
   (`secrets.h` is gitignored)
4. `pwsh tools\build.ps1` — runs the host tests (WSL + g++), compiles, and checks
   the image fits the OTA slot. Or just compile & upload from the IDE.
5. Flash over USB, from the IDE's network port, or by uploading
   `build\v2\color_organ.ino.bin` at `http://<device>/update`
   (user `admin`, password = `OTA_PASSWORD`). Set the pixel count in the web UI.

## Painting the strip from a PC (pixel stream mode)

`python3 tools/pixelpaint.py <device>` switches the device to pixel stream mode and
lets you type pictures (`20*red 20*green *blue`, `25*(warm warm off off)`, `@50 10*fff`);
`--demo` streams a moving rainbow. Frames and timing are handled on the PC: `;` separates frames, `~500` holds one for 500 ms, and `--loop`, `--delay` and `--file` play a sequence (`"*red ~500 ; *green ~500" --loop`). The device listens on UDP port 4210 while that mode
is selected; the packet format (start flag, run-length colour runs or raw red/green/blue/intensity pixels, end flag) is
documented at the top of `pixelstream.h`. The mode is never saved: after a restart the
device returns to the last other mode.

If pictures arrive unreliably, `python3 tools/streamtest.py <device>` measures how many
packets the WiFi link loses: it sends random frames at several speeds, compares what was
sent with what the device counted, and puts the device back in its mode afterwards.

How to write a show (frames, holds, files, generating movement): [docs/WRITING_SHOWS.md](docs/WRITING_SHOWS.md).
To find where things are on the string with the arrow keys: [docs/LEDSPAN.md](docs/LEDSPAN.md).

## Source layout

| File | What it holds |
|---|---|
| `color_organ.ino` | hardware glue: strip, I2S mic, WiFi/OTA, mode state machine, `setup`/`loop` |
| `web_ui.h` | web pages and HTTP handlers |
| `dsp.h` | audio analysis (band centers/widths and smoothing constants are at the top) |
| `layout.h`, `cycler.h`, `colorutil.h` | LED layout, cycler animations, colour math |
| `pixelstream.h` | packet format of the pixel stream mode (a PC paints the strip over UDP) |
| `settings.h` | persisted settings and their flash layout |
| `config.h`, `timeutil.h` | pins/limits/timing, wrap-safe timers and debounce |
| `tests/` | PC-side test suite for everything above except the first two |
| `docs/` | [audit of v1](docs/AUDIT.md) and the [rules for changing the firmware](docs/FIRMWARE_RULES.md) |

## Health check

`http://<device>/status` returns JSON: uptime, last reset reason, the number of
abnormal resets (crash, watchdog, brownout) since power-on, free heap and stack
low-water marks, WiFi drops, mic read errors. On a healthy device `abnormal_resets` stays 0.

## Updating the bootloader over the air

Only needed after an ESP32 core upgrade, and only if you want the bootloader to
match. There is no second copy: power loss during the ~0.3 s write means a USB
reflash. The firmware checks the image, writes it, reads it back and verifies it
before rebooting.

```
curl -u admin:<OTA_PASSWORD> -F "file=@build/v2/color_organ.ino.bootloader.bin" \n  "http://<device>/update-bootloader?confirm=FLASH-BOOTLOADER&size=<bytes>&crc=<crc32 hex>"
```

`GET /bootloader-info?len=<bytes>` returns the CRC32 of what is in flash now.

## Lineage & credit

This is the ESP32 "mini" entry in the **vTree** family of color-organ projects. The
auto-leveling approach — adapting each band to the music *statistically* instead of
hand-tuning thresholds — comes from
[@mokus0's Haskell host-control version](https://github.com/bondians/color-organ).
Its `Channel.hs` leans on the same three ideas this firmware does: asymmetric
attack/decay smoothing, a bounded sample history, and **normal-CDF normalization**
of the current level against each band's running mean and standard deviation.

This is an independent reimplementation on bare-metal ESP32-C3 — the firmware and
its embedded realization of that DSP (I2S capture, on-device FFT/band split, the
per-band CDF auto-EQ, attack/release, global auto-gain, gamma) are mine; the core
auto-leveling concept and the vTree lineage are shared.
