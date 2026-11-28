# Firmware audit — v1 → v2 (2026-11-28)

Scope: the whole of `color_organ.ino` as committed (3,870 lines, one file), read
line by line against the libraries and ESP32 core actually installed
(Arduino-ESP32 4.0.0 / ESP-IDF 6.1.1, Adafruit_NeoPixel 1.15.6, arduinoFFT 2.0.4).

Result: v2 is a restructure into testable modules with every finding below
fixed. It compiles clean, passes the host test suite and is running on the
first unit — see "Not verified" at the end for what that does and does not prove.

## What the device does (capability inventory)

| Area | Behaviour |
|---|---|
| Modes | Off · Color Organ (4-band, dimming or VU, mirrored/continuous layout) · Cycler (5 styles incl. custom gradient) · Pixel Chase · Single Color · Random Color Organ (pixels reshuffled every 10 s) |
| Audio | INMP441 over I2S, 16 kHz, 256-sample frames (62 fps), DC block → Hann → FFT → triangular bands (80 / 300 / 1000 / 3500 Hz) → per-band normal-CDF auto-EQ over 2 s history → attack/release → global auto-gain |
| LEDs | WS2812 on GPIO9 via RMT, 1–500 pixels, GRB/RGB order, global brightness |
| Web UI | `/` `/colororgan` `/cycler` `/pixelchase` `/singlecolor` `/randomcolororgan`, mode switch with 1 s red feedback |
| Mapper API | `/pulse` `/startmapping` `/lighton` `/next` `/stopmapping` `/off` (plain text) |
| Persistence | 64-byte settings image in NVS ("EEPROM"), restored at boot |
| Updates | ArduinoOTA (IDE network port) and browser upload at `/update` |
| New in v2 | `/status` (JSON health), loop watchdog, crash-loop safe mode, boot/reset diagnostics |

## Findings

Severity: **C** = explains the reported failures or can hang/brick ·
**M** = will degrade or fail over long uptime · **m** = wrong but mostly harmless.

### C1 — The "disabled" button was re-enabled on every mode change → stuck red / random mode hops
`setup()` leaves the button interrupt off with the comment *"DISABLED - power
sag causing spurious triggers"*. But `reconfigureButton()` — called from
`activateModeDirect()` (every boot that restores a saved mode) and from
`checkModeSwitch()` (every mode change) — re-attached the FALLING-edge interrupt
on GPIO2 with only the weak internal pull-up. So the noise problem was live
almost all the time.

It gets worse: the ISR's debounce was 1000 ms and the red feedback is 1000 ms,
and `loop()` handled the button flag *before* finishing a pending switch. With
noise on the pin: press accepted → red → 1000 ms later the next noise edge is
accepted just before the switch completes → `switchMode()` again → the red
timer restarts. **Continuous noise = solid red forever** (it never reaches the
next mode). Occasional noise = the device hops to the next mode with a red
flash. Both match the reported symptoms exactly.

*Fix:* one compile-time switch (`BUTTON_ENABLED`, default 0) that nothing
overrides. When enabled the pin is polled and must read pressed continuously for
60 ms, with a 1.5 s lockout, and presses during the red feedback are ignored. No
interrupt at all. Tested against simulated noise.

### C2 — Any mode request during LED-mapping mode → solid red forever
`switchMode()` paints the strip red and sets `modeSwitching`, but while
`isMappingMode` is set `loop()` returns before `checkModeSwitch()`. Mapping mode
had no timeout, so if the mapper app quit without calling `/stopmapping`, the
device stayed in mapping mode indefinitely (looks "off"), and the first click on
any mode button turned it red permanently.

*Fix:* a UI mode request ends mapping mode; mapping mode times out after 10 min
without API traffic.

### C3 — Actions lived in the address bar and were replayed
Every control was a GET like `/cycler?switch=1` or `/?pixels=50`, answered with
a page. The URL stays in the address bar, so a phone waking a background tab, a
browser restoring its session or a refresh **re-ran the action**: the mode
silently switched back (with the red flash) or an old pixel count was re-applied.

*Fix:* actions answer `303 → clean URL` (Post/Redirect/Get), repeated requests
for the already-selected mode are no-ops, and responses are `no-store`.

### C4 — One stalled peripheral froze the device forever
`i2s_read(..., portMAX_DELAY)` waits forever, the NeoPixel RMT write waits
forever, and no watchdog watched the loop task. A single lost I2S/RMT interrupt
meant frozen LEDs and a dead web UI until someone pulled the plug.

*Fix:* I2S read has a 200 ms timeout, errors are counted and the driver is torn
down and rebuilt after 10 in a row; a 15 s task watchdog reboots the device if
`loop()` ever stops; long operations (OTA) feed it explicitly.

### C5 — The sketch no longer builds
The installed core (4.0.0 / IDF 6) removed the legacy `driver/i2s.h`. v1 fails
at the first include. *Fix:* ported to the `i2s_std` channel API.

### C6 — Web OTA failure paths
- A failed or aborted upload left I2S uninstalled: audio modes stayed dark until reboot.
- `handleUpdateComplete()` always answered "Update complete!" and rebooted,
  even after a failed upload (and sent a second response on top of the first).
- `/update` accepted firmware from anyone on the network with no password.
- The progress lines divided by `(size / 100)`, i.e. by zero for small chunks.

*Fix:* single success/failure path, recovery on abort, stall timeout, and HTTP
basic auth (`admin` / `OTA_PASSWORD`, the secret the IDE upload already uses).

### M1 — 2 KB arrays on an 8 KB stack
`int bandPixelIndices[500]` (declared inside the per-band loop) and
`int availablePixels[500]` each put 2,000 bytes on the loop task's stack.
*Fix:* one shared static `uint16_t` scratch buffer; the random map shrank from
2,000 to 500 bytes. `/status` reports the stack low-water mark.

### M2 — Heap churn
Every page was built by `String +=` (8–10 KB, dozens of reallocations per page
view). Changing pixel count or colour order did `delete`/`new` of the NeoPixel
object, tearing down and re-creating the RMT channel and its 4-byte-per-bit
transmit buffer (11.5 KB at 120 px, 48 KB at 500 px).
*Fix:* pages are streamed through one fixed 1 KB buffer; the strip object is
created once and resized in place. Steady state performs no heap allocation.

### M3 — Cycler animation decays, then reads past its tables
`cyclerTimeBase` (uint32, +3 per frame) was multiplied by `0.1f`. A float has 24
bits of precision, so after about 3 days at the default speed the counter no
longer converts exactly and the steps turn uneven, after a month the motion is
visibly jerky, and at the 32-bit wrap (~2 years) it jumps. Separately, `fmodf()` followed by `+ 360` can produce
exactly `360.0f`, indexing `sineTable[360]` (one past the end) and, in gradient
mode, `cyclerGradientColors[5]`.
*Fix:* integer clock that wraps at 3600 — a whole number of cycles for every
style, so the wrap is invisible — and a wrap helper that can never return the
period. Tests sweep every time value under AddressSanitizer.

### M4 — "0 means long ago" timestamps
`randomColorOrganLastReshuffle = 0` to force a reshuffle only works once
`millis()` > 10,000: after a reboot into Random Color Organ the strip stayed dark
for up to 10 s. `mappingFlashLastChange == 0` had the same flavour.
*Fix:* explicit flags.

### M5 — WiFi start-up and recovery
Boot blocked up to 10 s on WiFi with the lights off. If the router was not up
yet (power cut: the ESP boots in 2 s, the router in 2 min) OTA never bound its
socket and was never retried. `checkWiFiConnection()` called
`WiFi.disconnect()/begin()` on top of the core's own auto-reconnect, and called
`MDNS.begin()` again on every reconnect.
*Fix:* WiFi is fully non-blocking; network services start on the first
connection, whenever that is; a 60 s retry backs up the core's auto-reconnect.

### M6 — Unchecked float → integer conversions, NaN latch-up
Casting a NaN or out-of-range float to `uint8_t` is undefined behaviour, and
the auto-gain average, band levels and DC filter all feed back into themselves,
so one bad value would persist until power-off. No path produces a NaN today,
but nothing would have recovered from one.
*Fix:* saturating conversions everywhere; self-healing state, proven by a test
that poisons every state variable.

### M7 — Stale pixels
Frames were drawn without clearing, so changing repeats/layout left the old
pattern's pixels lit, and shortening the strip left the tail lit forever.
*Fix:* the frame buffer is cleared before each frame (no flicker: only `show()`
reaches the LEDs) and the old length is blanked before a resize.

### M8 — Blocking delays
`delay(100)` in Off and Single Color made the web UI ten times slower in those
modes; pixel-count/colour-order changes slept 1 s inside the HTTP handler.
*Fix:* everything is timer-gated; the loop never sleeps more than 1 ms.

### M9 — No crash visibility, no crash-loop protection
A reboot left no trace, and a mode that crashed at start-up would have
boot-looped forever with no way in.
*Fix:* reset reason and crash counters (kept in RTC memory) on the main page
and at `/status`; three crashes in a row within a minute of boot → safe mode
(LEDs off, WiFi + OTA up, saved settings untouched).

### M10 — Hostname was the same on every board
`vminiNNN` was built from the low 12 bits of `getEfuseMac()`, which are the first
bytes of the MAC — Espressif's vendor prefix — so every board from one batch
computed the same name and collided on mDNS and in the IDE's OTA port list.
*Fix:* the suffix now comes from the last two MAC bytes. **This renames existing
devices** (the first unit went from `vmini3964` to `vmini1284`).

### Minor
- m1 `frameCount` was a signed `int` incremented forever (UB after ~400 days).
- m2 `server.arg().toInt()` turned any garbage into 0 and accepted it.
- m3 `/off`'s User-Agent check never worked (request headers were never collected); removed.
- m4 Colour pickers on the organ/single/chase pages navigated to a bare "OK" page.
- m5 "Pixels" inputs on the cycler, chase and single pages did nothing (the modes use the whole strip); removed from the UI, still accepted by the API.
- m6 `randomSeed(analogRead(0))` replaced the hardware RNG with a weakly seeded software one.
- m7 Double-precision FFT plus 256 `cosf()` calls per frame on a chip with no FPU; now single precision with precomputed tables.
- m8 Settings were committed to flash inside the HTTP handler on every change (twice per mode switch); now coalesced 1.5 s after the last change.

## Pass 2 — web UI and configuration logic (2026-11-28)

Reported: changing a setting dropped the browser onto a bare "OK" page, and
"Pixels per Channel" did nothing — a ~50-light string showed only the bass band.

| # | Finding | Fix |
|---|---|---|
| U1 | **"Pixels per Channel" was silently overridden.** Whenever repeats x 4 x pixels-per-channel did not exactly equal the configured strip length, v1 replaced it with `total / (4 x repeats)`. With the strip set to 500 that is 125 pixels per band, so a 50-light string sat entirely inside the bass band, and the slider (max 60) could never reach a value that took effect. | The pattern is exactly what the sliders say: laid out from pixel 0, cut off at the end of the strip, rest dark. Slider range is 1-125. The page shows "Pattern: 4 bands x P px x R = N pixels. Strip: T" live, and a "Fit to the strip" button does the arithmetic on request. |
| U2 | **"Mirrored" colours were anchored to the far end of the strip** (first half of the repeats at the start, second half measured back from the last pixel), which only looked right when the pattern filled the strip exactly, and did nothing with 1 repeat. | Every second repeat is reversed, contiguously (a b c d \| d c b a). The default 2-repeat look is unchanged. The page says it needs 2+ repeats. |
| U3 | **VU "Mirrored" motion was full at 50 % level** (it lit `level x width` pixels from each end). | The two ends together light `level x width` pixels. |
| U4 | VU "Forward" ran the same direction in reversed blocks, so a mirrored layout was not a mirror image. | Reversed blocks fill from their other end. |
| U5 | "Motion Mode" does nothing in Dimming mode, with no indication. | Relabelled "VU Meter fill direction" with a note. |
| U6 | Saving a setting navigated away (to "OK" in v1, a full reload in v2.0). | Every setting saves in the background; a small "saved" / "not saved" / "device not reachable" indicator sits in the corner. Only mode switches and "reset colours" reload the page. |
| U7 | **The colour-order labels were crossed** ("RGB" sent `grb`). | Labels now match what they select, with a hint about which strips use which. The stored setting is untouched, so nothing changes on the strip. |
| U8 | The mapper LED was red in GRB order and green in RGB order (a workaround for U7). | Always green. |
| U9 | Pixel Chase ignored global brightness. | Scaled like every other mode. |
| U10 | Cycler styles "Theater Chase Rainbow" and "Rave Strobe Rainbow" are neither: they are the rainbow at 2x and 4x speed. | Renamed to what they do. |
| U11 | "Density / Stretch: 80" meant 8.0 colour cycles across the strip. | Shown as "Color cycles across the strip: 8.0". |
| U12 | Cycler direction buttons did not show the new state until a reload; gradient colours beyond "number of colors" looked active. | Radios; unused gradient colours are dimmed. |
| U13 | Pixel Chase had its own light theme; no page had a mobile viewport. | One theme; pages scale on phones. |
| U14 | The main page did not show which mode was running, and nothing explained that the pixel count drives every mode. | Running mode is marked; the pixel count has its own "Strip" section with an explanation. |

Layout behaviour is pinned by host tests (`layout_*` in `tests/host/test_main.cpp`).

## Left as it was — needs your decision

- **No software current limit.** At brightness 255, 120 pixels can ask for ~7 A.
  The v1 comments mention a `MAX_BRIGHT` cap that never existed. If `/status`
  shows `BROWNOUT` resets, the fix is a power budget in firmware and/or a
  bigger supply and a bulk capacitor at the strip.
- **GPIO9 is a strapping pin** and carries the LED data. If a brownout reset
  ever coincides with that line being held low the chip enters ROM download
  mode and sits there until power-cycled. Hardware fix only (pull-up on GPIO9).
- Above roughly 250 pixels a frame of analysis plus the LED write no longer
  fits in the 16 ms audio frame; the organ modes then drop audio frames (laggier,
  not broken). Not measured on hardware.
- A phone that vanishes mid-page-load can freeze the LEDs for up to ~10 s
  (TCP send timeout in the core). Below the watchdog limit; cosmetic.
- If the microphone hardware dies the organ modes go dark and retry once a
  second forever; visible as `audio_restarts` climbing in `/status`.
- The control pages are unauthenticated (anyone on the LAN can change modes).
  Only `/update` is password-protected.
- Flash is 93% full (83 KB spare in the OTA slot).

## Not verified

- v2 was flashed over the air on 2026-11-28 and runs on the first unit (500
  pixels, color organ mode): settings carried over, mic reads succeed, the web UI works, and the
  bootloader was updated in place through `/update-bootloader`. Not yet
  exercised on hardware: every mode other than color organ, mode switching, the
  mapper API, the button, and of course months of uptime.
- Root cause C1 is the best explanation of the red-screen reports from reading
  the code; `/status` (reset reason, crash counters) will confirm or refute it
  on the real device within a day of running.
