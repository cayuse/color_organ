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
- LED-mapping hooks for a companion 3D LED-mapping project

## Build & flash

1. Arduino IDE with **ESP32 board support** (board: *ESP32C3 Dev Module*)
2. Libraries: **Adafruit NeoPixel**, **arduinoFFT**
3. Copy `secrets.h.example` → `secrets.h` and set your WiFi + OTA credentials
   (`secrets.h` is gitignored)
4. Set `totalPixelCount` to match your strip (or change it later in the web UI)
5. Compile & upload

Band centers/widths, colors, and all smoothing constants are tunable near the
top of the sketch and documented inline.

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
