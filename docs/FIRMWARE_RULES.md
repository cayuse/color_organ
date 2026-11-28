# Rules for changing this firmware

This device has to run for months without anyone touching it. Every rule here
exists because breaking it caused (or would have caused) a real failure — see
[AUDIT.md](AUDIT.md). Read this before adding a mode, a setting or a page.

## Workflow

1. Put logic that does not touch hardware in a **pure header** (`dsp.h`,
   `layout.h`, `cycler.h`, `colorutil.h`, `settings.h`, `timeutil.h`). Pure
   means: no `Arduino.h`, no globals, inputs in / outputs out.
2. Add a test for it in `tests/host/test_main.cpp`. The suite builds with
   AddressSanitizer and UndefinedBehaviorSanitizer, so an out-of-bounds index
   or a bad cast fails the run on the PC instead of rebooting the device at 3 am.
3. `pwsh tools\build.ps1` — runs the tests, compiles, and refuses to produce an
   image with warnings in our files or one that will not fit the OTA partition.
4. Flash, then read `http://<device>/status` after a minute and again after a
   day. `abnormal_resets` must stay 0, `heap_min_free` must stop falling,
   `loop_stack_min_free` should stay above ~2000.

## The chip

- **ESP32-C3: one core, no FPU.** Every `float` operation is a software call;
  `double` is roughly twice as slow again. Use `float` (and the `f` suffix:
  `sqrtf`, `0.5f`), precompute tables at boot, and prefer integer math
  (`scale8`) in per-pixel loops.
- **Loop task stack is 8 KB.** No arrays bigger than ~256 bytes on the stack.
  Big buffers are `static`/global (`g_scratch`).
- **Heap is for boot.** Allocate once in `setup()`, never in steady state. No
  `new`/`delete` cycles, no growing `String`s (`String +=` in a loop is a
  fragmentation machine). Build text with `snprintf` into a fixed buffer or
  stream it through `PageWriter`.
- **Strapping pins:** GPIO2, GPIO8, GPIO9 are sampled at reset. GPIO9 (the LED
  data pin on this PCB) low at a power-on/brownout reset = ROM download mode =
  device looks dead until power-cycled. Do not add anything that can pull it low.
- **App partition is 1,310,720 bytes** and cannot be changed over the air. The
  build script enforces headroom.

## Time and counters

- `millis()` wraps every 49.7 days. The only correct timeout test is
  `elapsed(now, start, interval)` (unsigned subtraction). Never write
  `now > deadline`, never add an interval to a timestamp and compare.
- Never use a magic timestamp (`lastX = 0`) to mean "do it now" — it stops
  working for the first N ms after boot and again after the wrap. Use a `bool`.
- Any counter that only ever goes up must either be unsigned and allowed to
  wrap harmlessly (diagnostic counters), or be reduced modulo its period every
  step (`cyclerAdvance`). Never feed an ever-growing integer into `float` math:
  a float has 24 bits of precision, so the result gets coarser every day.
- No signed counter may be incremented without bound (signed overflow is
  undefined behaviour).

## Numbers

- Never cast a `float` straight to `uint8_t`/`int`. Out-of-range and NaN are
  undefined behaviour. Use `toU8()` / `dsp::clamp01()`.
- Any value that feeds back into itself (filter state, moving average, history)
  must be checked with `finite_f()` and re-seeded if it goes bad. One NaN must
  never be able to latch the display off until the next power cycle.
- Write clamps as `if (!(x > lo))` when NaN must take the safe branch: every
  comparison with NaN is false.
- Integer division: check the divisor. On RISC-V divide-by-zero does not trap,
  it silently returns garbage.
- Index every array through a value you have just range-checked, even if it
  "can't" be out of range (`histIndex` is re-validated on every use).

## Structure

- **One task.** Everything runs in `loop()`. No extra FreeRTOS tasks, no
  interrupt handlers. That is why there are no mutexes; adding a second
  execution context means auditing every global.
- **`loop()` must keep turning.** No `delay()` over a few ms outside `setup()`,
  no `portMAX_DELAY`, no `while (!ready)` without a timeout. A 15 s watchdog
  reboots the device if the loop stalls; anything that legitimately takes
  longer (OTA) must call `feedLoopWDT()` as it makes progress.
- **HTTP handlers only change state**; the loop acts on it. Handlers never
  block, never touch flash (`settingsMarkDirty()` defers the write), and never
  call `ESP.restart()` directly.
- **Every hardware start has a matching stop and a "is it running" flag**
  (`audioStart/audioStop/audioShutdown`, `g_audioEnabled`). Start/stop
  functions are idempotent — calling them twice is always safe.
- **Every state has an exit that does not depend on the outside world.**
  Mapping mode times out; an OTA that goes silent is abandoned; a failed mic
  is retried. Ask "what if the other side never calls back?" for each new state.
- Modes are entered only through `enterMode()` / `switchMode()` /
  `requestMode()`.

## Web UI

- A request that changes anything ends with `finishRequest()`, which redirects
  navigations to the clean URL (303). Never leave an action in the address bar:
  phones reload background tabs, and the action runs again.
- Background `fetch()` calls carry `ajax=1` and get a plain `OK`.
- Parse arguments with `argLong` / `argHexColor` / `argRGB` (strict, range
  checked). Never `server.arg(x).toInt()` — it turns garbage into 0.
- The LED-mapper endpoints (`/pulse`, `/startmapping`, `/lighton`, `/next`,
  `/stopmapping`, bare `/off`) are an external contract: plain-text `OK`,
  400 with a message. Do not change their behaviour.

## Settings

- The EEPROM image layout in `settings.h` is frozen: never move or reuse an
  offset. New fields go at the next free offset, get a default in
  `settingsDefaults()`, a range check in `settingsSanitize()`, and a line in
  the round-trip and garbage tests. Bump nothing, wipe nothing — an update
  must never lose the user's settings.

## Adding a mode — checklist

1. Add it to `enum Mode` (before `MODE_COUNT`) in `config.h`; update `modeIsAudio`.
2. Put the per-pixel math in a pure header with a test that sweeps all inputs.
3. Add a `drawX()` and a `case` in `runMode()`; pace it with `frameDue()`.
4. Reset its animation state in `enterMode()`.
5. Add the page + handler in `web_ui.h`, ending in `finishRequest()`.
6. Add settings fields per the rules above.
7. `pwsh tools\build.ps1`, flash, check `/status`.
