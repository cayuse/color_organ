# color_organ — ESP32-C3 audio-reactive LED firmware

Must run unattended for months. Correctness over cleverness.

## Before changing anything
Read `docs/FIRMWARE_RULES.md` (the rules) and skim `docs/AUDIT.md` (why they exist).

## Commands
- Linux (the Debian box, primary): `sh tools/build.sh` runs the host tests (g++ 14,
  ASan+UBSan, logged to `build/host_tests.log`) then compiles. `--skip-tests` to compile only.
  Toolchain lives in `~/.arduino15/packages/esp32/`, libraries in `~/Arduino/libraries/`;
  `arduino-cli` is in `~/.local/bin` (no sudo was needed for any of it).
- Windows: `pwsh tools\build.ps1` (host tests natively via `pip install ziglang`, UBSan; WSL g++ fallback; then
  `arduino-cli` compile; fails on warnings in our files or if the image will not
  fit the 1,310,720-byte OTA slot). Output: `build\v2\color_organ.ino.bin`.
- Tests only: `timeout 300 sh tests/run_host_tests.sh > build/host_tests.log 2>> build/v2/host_tests.log 2>&11` (under WSL on
  Windows). Always redirect its output to a file and use a timeout: gcc 12's ASan can loop
  printing "DEADLYSIGNAL" forever and has wedged WSL once.
- `build\esp32.esp32.esp32c3\` holds the last v1 binary — keep it as the rollback image.

## Layout
- Pure, host-tested logic: `dsp.h`, `bandtune.h`, `roofline.h`, `pixelstream.h`, `layout.h`, `cycler.h`, `colorutil.h`,
  `settings.h`, `timeutil.h`, `config.h`. No `Arduino.h` in these.
- Hardware glue + state machine: `color_organ.ino`. HTTP: `web_ui.h`.
- Toolchain: Arduino-ESP32 **4.0.0** (ESP-IDF 6.1). It is newer than most
  documentation: check signatures in
  `~/.arduino15/packages/esp32/` (Windows: `%LOCALAPPDATA%\Arduino15\packages\esp32\`)
  instead of trusting memory.

## Non-negotiables
- New logic goes in a pure header with a test; never only in the `.ino`.
- Timeouts via `elapsed()`; no `delay()` in `loop()` paths; nothing waits forever.
- No heap allocation after `setup()`; no `String` building; no big stack arrays.
- `float` → integer only through `toU8()` / `clamp01()`.
- State-changing HTTP requests end in `finishRequest()` (303 redirect).
- Never move an offset in the settings image.
- Never flash the device (USB or OTA) without the user's go-ahead.
