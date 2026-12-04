// roofline.h - "string of lights" shows for a roofline. Pure C++ / host-testable.
//
// Every look is a pick from four independent axes, the way the commercial
// smart strings (Hue Festavia, Trimlight, Jellyfish, the 8-function Chinese
// controller) are built underneath:
//   source        what colour each bulb is          (single, blocks, scattered, gradient, mirrored, rainbow)
//   colour motion how those colours change in time  (fixed, step, slide, drift, breathe, reshuffle)
//   bright motion what brightness travels over them (steady, wave, comet, paint, stacker, breathe, pulse, sequential, firework)
//   overlay       per-bulb sparkle on top           (none, twinkle, sparkle, glisten, candle, snowfall, lightning)
// plus a direction (forward, backward, middle-out, out-to-middle), a palette of
// up to 5 colours, bulbs-per-colour, dark gaps, bulb spacing (light every k-th
// pixel to imitate a sparse C9 string), a speed and an overlay amount.
// `copies` runs the travelling brightness motions (comet, paint, stacker,
// sequential, firework charge) as that many evenly spaced copies, each moving
// at the same bulbs-per-second as a single one would, so a long string does
// not wait on one pattern crossing all of it.
//
// Colour motion "step" never changes a lit bulb's colour on a clock of its own
// when the brightness motion has a cycle (stepSynced()): the palette steps
// with that cycle instead - each comet and each stacker block carries its own
// colour, paint and firework change while dark, breathe at its dimmest point,
// pulse on the flash, sequential's bright block repaints as it passes, and
// each wave crest carries its own colour (a bulb changes in the trough, which
// then dips to black).
// "Reshuffle" follows the same rule: a scattered bulb is re-rolled (always to
// a different colour) only while it is dark, in its wave trough, on the pulse
// flash, or as sequential's bright block arrives. Breathe dips to black too
// when colours change with it. Steady has nothing to hide a change in, so it
// keeps reshuffle's own clock - unless the sparkle overlay is on: then a bulb
// is re-rolled exactly when it flashes white.
//
// A "show" is a built-in list of such picks (using the user's palette) that is
// rotated through every dwell interval.
//
// Rules this file keeps (see docs/FIRMWARE_RULES.md):
//   * integer math only in per-pixel code (the C3 has no FPU); the one sine
//     table is filled at reset();
//   * every animation clock is a 16-bit phase that wraps exactly once per
//     cycle, or a millisecond accumulator reduced modulo its period, so
//     nothing drifts or degrades over months;
//   * the frame interval is clamped (DT_MAX_MS): a stall never jumps the show;
//   * every pixel index is derived from range-checked values; totalPixels is
//     clamped to 1..MAX_PIXELS; the per-pixel buffers live in State (global).
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "colorutil.h"
#include "config.h"

namespace roofline {

constexpr int      MAX_COLORS = 5;
constexpr uint32_t DT_MAX_MS  = 100;
constexpr int      MAX_FLAKES = 8;
constexpr int      MAX_COPIES = 16;
constexpr uint8_t  PICK_ROLLED = 0x80;   // State::pick flag: already re-rolled during this dark spell
constexpr int      LAP_MOD    = 60;      // a multiple of every palette size 1..MAX_COLORS

enum Source : uint8_t       { SRC_SINGLE, SRC_BLOCKS, SRC_SCATTERED, SRC_GRADIENT, SRC_MIRRORED, SRC_RAINBOW, SRC_COUNT };
enum ColorMotion : uint8_t  { CM_FIXED, CM_STEP, CM_SLIDE, CM_DRIFT, CM_BREATHE, CM_RESHUFFLE, CM_COUNT };
enum BrightMotion : uint8_t { BM_STEADY, BM_WAVE, BM_COMET, BM_PAINT, BM_STACKER, BM_BREATHE, BM_PULSE, BM_SEQUENTIAL, BM_FIREWORK, BM_COUNT };
enum Direction : uint8_t    { DIR_FORWARD, DIR_BACKWARD, DIR_MIDDLE_OUT, DIR_OUT_TO_MIDDLE, DIR_COUNT };
enum Overlay : uint8_t      { OV_NONE, OV_TWINKLE, OV_SPARKLE, OV_GLISTEN, OV_CANDLE, OV_SNOWFALL, OV_LIGHTNING, OV_COUNT };

struct Config {
  uint16_t totalPixels;              // 1..MAX_PIXELS
  uint8_t  source, colorMotion, brightMotion, direction, overlay;
  uint8_t  numColors;                // 1..MAX_COLORS
  uint8_t  color[MAX_COLORS][3];
  uint8_t  dots;                     // 1..90   bulbs per colour (blocks)
  uint8_t  gap;                      // 0..20   dark bulbs between colours
  uint8_t  spacing;                  // 1..12   every spacing-th pixel is a bulb
  uint8_t  speed;                    // 1..100
  uint8_t  amount;                   // 0..100  overlay density / strength
  uint8_t  brightness;               // 0..255  global
  uint8_t  copies;                   // 1..MAX_COPIES  evenly spaced copies of the travelling motion
};

// Clamp every field into its legal range. Safe on any bit pattern.
static inline void sanitize(Config &c) {
  if (c.totalPixels < 1) c.totalPixels = 1;
  if (c.totalPixels > MAX_PIXELS) c.totalPixels = MAX_PIXELS;
  if (c.source >= SRC_COUNT) c.source = SRC_BLOCKS;
  if (c.colorMotion >= CM_COUNT) c.colorMotion = CM_FIXED;
  if (c.brightMotion >= BM_COUNT) c.brightMotion = BM_STEADY;
  if (c.direction >= DIR_COUNT) c.direction = DIR_FORWARD;
  if (c.overlay >= OV_COUNT) c.overlay = OV_NONE;
  if (c.numColors < 1) c.numColors = 1;
  if (c.numColors > MAX_COLORS) c.numColors = MAX_COLORS;
  if (c.dots < 1) c.dots = 1;
  if (c.dots > 90) c.dots = 90;
  if (c.gap > 20) c.gap = 20;
  if (c.spacing < 1) c.spacing = 1;
  if (c.spacing > 12) c.spacing = 12;
  if (c.speed < 1) c.speed = 1;
  if (c.speed > 100) c.speed = 100;
  if (c.amount > 100) c.amount = 100;
  if (c.copies < 1) c.copies = 1;
  if (c.copies > MAX_COPIES) c.copies = MAX_COPIES;
}

struct State {
  uint8_t  sine[256];                // 0..255, filled once
  uint8_t  ov[MAX_PIXELS];           // per-bulb overlay state (phase, countdown, flicker level)
  uint8_t  pick[MAX_PIXELS];         // scattered: palette index per bulb (low 7 bits) + PICK_ROLLED
  uint32_t rng;
  uint32_t phase32;                  // brightness motion clock, Q16.16 cycles (top 16 bits = phase)
  uint32_t phase2_32;                // colour motion clock (drift / breathe)
  uint16_t phase;                    // = phase32 >> 16, 65536 = one cycle
  uint16_t phase2;
  uint32_t stepMs;                   // colour step accumulator
  uint32_t slideMs;                  // colour slide accumulator
  uint32_t reshuffleMs;
  uint16_t colorOffset;              // palette rotation (STEP on its own clock)
  uint8_t  lap;                      // brightness cycles completed, modulo LAP_MOD (STEP synced to the motion)
  uint16_t slide;                    // pixel shift (SLIDE), reduced modulo the pattern length
  uint16_t hue;                      // 0..359 drift offset
  uint16_t stacked;                  // STACKER: pixels stacked at the far end
  uint32_t flyPos;                   // STACKER: flying block position, Q8 pixels
  uint16_t flake[MAX_FLAKES];        // SNOWFALL: positions, Q4 pixels (0..N*16)
  uint32_t spawnAcc;                 // SPARKLE: fractional spawns carried over
  uint32_t lightningMs;              // LIGHTNING: countdown to the next bolt, then bolt timeline
  bool     lightningOn;
  // show
  uint8_t  scene;
  uint32_t dwellMs;

  uint32_t random() {                // xorshift32, never 0
    uint32_t x = rng ? rng : 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    rng = x;
    return x;
  }
  // Give scattered bulb i a different palette colour (of nc). i must be in range.
  void reroll(int i, int nc) {
    if (nc < 2) return;
    pick[i] = (uint8_t)(((int)(pick[i] & 0x7F) % nc + 1 + (int)(random() % (uint32_t)(nc - 1))) % nc);
  }
  void resetAnimation() {
    phase = 0; phase2 = 0; phase32 = 0; phase2_32 = 0;
    stepMs = 0; slideMs = 0; reshuffleMs = 0;
    colorOffset = 0; lap = 0; slide = 0; hue = 0;
    stacked = 0; flyPos = 0;
    for (int i = 0; i < MAX_FLAKES; ++i) flake[i] = (uint16_t)(random() % (MAX_PIXELS * 16u));
    spawnAcc = 0;
    lightningMs = 3000; lightningOn = false;
    for (int i = 0; i < MAX_PIXELS; ++i) ov[i] = (uint8_t)random();
  }
  void reset(uint32_t seed) {
    rng = seed ? seed : 1u;
    for (int i = 0; i < 256; ++i) {
      float s = sinf((float)i * 6.28318530718f / 256.0f);
      sine[i] = toU8((s + 1.0f) * 127.5f);
    }
    for (int i = 0; i < MAX_PIXELS; ++i) pick[i] = (uint8_t)(random() % MAX_COLORS);
    scene = 0; dwellMs = 0;
    resetAnimation();
  }
};

// ---------------------------------------------------------------- small helpers
static inline uint32_t clampDt(uint32_t dt) { return dt < 1 ? 1 : (dt > DT_MAX_MS ? DT_MAX_MS : dt); }
// Advance a Q16.16 cycle clock by dtMs of a periodMs cycle; returns the 16-bit phase.
static inline uint16_t advance(uint32_t &clock, uint32_t dtMs, uint32_t periodMs) {
  if (periodMs < 1) periodMs = 1;
  if (dtMs > DT_MAX_MS) dtMs = DT_MAX_MS;
  clock += (dtMs << 24) / periodMs;                 // (dt * 2^32 / period) >> 8 ... scaled so 2^32 = 256 cycles
  return (uint16_t)(clock >> 8);                    // 2^24 per cycle -> 16-bit phase
}
static inline uint8_t tri(uint16_t phase) {          // triangle 0..255..0 over one cycle
  uint16_t p = (uint16_t)(phase >> 7);                // 0..511
  return (uint8_t)(p < 256 ? p : 511 - p);
}
static inline uint8_t lerp8(uint8_t a, uint8_t b, uint8_t t) {
  return (uint8_t)(((uint16_t)a * (uint16_t)(255 - t) + (uint16_t)b * (uint16_t)t + 127u) / 255u);
}
// hue 0..1535 (6 sextants of 256), full saturation
static inline void hueToRgb(uint16_t hue, uint8_t &r, uint8_t &g, uint8_t &b) {
  hue = (uint16_t)(hue % 1536u);
  uint8_t sextant = (uint8_t)(hue >> 8), f = (uint8_t)(hue & 255u);
  switch (sextant) {
    case 0:  r = 255; g = f;   b = 0;   break;
    case 1:  r = (uint8_t)(255 - f); g = 255; b = 0; break;
    case 2:  r = 0;   g = 255; b = f;   break;
    case 3:  r = 0;   g = (uint8_t)(255 - f); b = 255; break;
    case 4:  r = f;   g = 0;   b = 255; break;
    default: r = 255; g = 0;   b = (uint8_t)(255 - f); break;
  }
}
// speed 1..100 -> milliseconds, scaled so 50 gives `atFifty`
static inline uint32_t speedMs(uint8_t speed, uint32_t atFifty) {
  if (speed < 1) speed = 1;
  return (atFifty * 50u) / speed;
}
// Effective position 0..n-1 of pixel i under a direction.
static inline int effPos(int i, int n, uint8_t dir) {
  switch (dir) {
    case DIR_BACKWARD:      return n - 1 - i;
    case DIR_MIDDLE_OUT:    { int d = 2 * i - (n - 1); if (d < 0) d = -d; return d; }         // 0..n-1
    case DIR_OUT_TO_MIDDLE: { int d = 2 * i - (n - 1); if (d < 0) d = -d; return n - 1 - d; }
    default:                return i;
  }
}

// True when colour motion STEP follows this brightness motion's cycle instead
// of its own clock (steady has no moment to hide a change in).
static inline bool stepSynced(uint8_t brightMotion) {
  switch (brightMotion) {
    case BM_WAVE: case BM_COMET: case BM_PAINT: case BM_STACKER: case BM_BREATHE:
    case BM_PULSE: case BM_SEQUENTIAL: case BM_FIREWORK: return true;
    default: return false;
  }
}

// ---------------------------------------------------------------- the frame
// One frame: advances every clock by dtMs and emits every pixel through
// setPixel(int index, uint8_t r, uint8_t g, uint8_t b).
template <class SetPixel>
static inline void step(State &s, Config c, uint32_t dtMs, SetPixel &&setPixel) {
  sanitize(c);
  const uint32_t dt = clampDt(dtMs);
  const int n = c.totalPixels;
  const int nc = c.numColors;

  // ---- palette for this frame (colour motion that acts on the palette)
  uint8_t pal[MAX_COLORS][3];
  memcpy(pal, c.color, sizeof(pal));
  const bool synced = (c.colorMotion == CM_STEP) && stepSynced(c.brightMotion);
  const bool rollSynced = (c.colorMotion == CM_RESHUFFLE) && stepSynced(c.brightMotion);
  const bool rollOnSparkle = (c.colorMotion == CM_RESHUFFLE) && !rollSynced && (c.overlay == OV_SPARKLE);
  const bool hideChange = synced || rollSynced;       // wave and breathe dip to black to cover the change
  if (s.lap >= LAP_MOD) s.lap = 0;
  if (c.colorMotion == CM_STEP && !synced) {
    s.stepMs += dt;
    const uint32_t period = speedMs(c.speed, 1000);
    while (s.stepMs >= period) { s.stepMs -= period; s.colorOffset = (uint16_t)((s.colorOffset + 1u) % (uint16_t)nc); }
  } else if (c.colorMotion == CM_SLIDE) {
    s.slideMs += dt;
    const uint32_t period = speedMs(c.speed, 40);               // ms per pixel
    const uint16_t patternLen = (uint16_t)((c.source == SRC_BLOCKS) ? (nc * (c.dots + c.gap)) : n);
    while (s.slideMs >= period) { s.slideMs -= period; s.slide = (uint16_t)((s.slide + 1u) % patternLen); }
    s.slide = (uint16_t)(s.slide % patternLen);                 // pattern length may have changed
  } else if (c.colorMotion == CM_DRIFT) {
    s.phase2 = advance(s.phase2_32, dt, speedMs(c.speed, 12000));
    s.hue = (uint16_t)(((uint32_t)s.phase2 * 1536u) >> 16);   // 0..1535
    for (int k = 0; k < nc; ++k) {                              // rotate each palette colour's hue
      uint16_t h; uint8_t sat, val;
      rgbToHsv(pal[k][0], pal[k][1], pal[k][2], h, sat, val);
      hsvToRgb((uint16_t)(h + (uint16_t)((s.hue * 360u) / 1536u)), sat, val, pal[k][0], pal[k][1], pal[k][2]);
    }
  } else if (c.colorMotion == CM_BREATHE) {
    s.phase2 = advance(s.phase2_32, dt, speedMs(c.speed, 6000));
    const uint8_t t = tri(s.phase2);
    for (int k = 0; k < nc; ++k) {
      const int k2 = (k + 1) % nc;
      for (int ch = 0; ch < 3; ++ch) pal[k][ch] = lerp8(c.color[k][ch], c.color[k2][ch], t);
    }
  } else if (c.colorMotion == CM_RESHUFFLE && !rollSynced && !rollOnSparkle) {
    s.reshuffleMs += dt;
    const uint32_t period = speedMs(c.speed, 4000) / (uint32_t)n + 1u;   // whole string re-rolled per period
    int guard = 64;
    while (s.reshuffleMs >= period && guard-- > 0) {
      s.reshuffleMs -= period;
      s.reroll((int)(s.random() % (uint32_t)n), nc);
    }
    if (s.reshuffleMs >= period) s.reshuffleMs = 0;
  }

  // ---- brightness motion clocks
  uint32_t period;
  switch (c.brightMotion) {
    case BM_WAVE:       period = speedMs(c.speed, 1000); break;
    case BM_COMET:      period = speedMs(c.speed, 4000); break;
    case BM_PAINT:      period = speedMs(c.speed, 6000); break;
    case BM_BREATHE:    period = speedMs(c.speed, 4000); break;
    case BM_PULSE:      period = speedMs(c.speed, 1000); break;
    case BM_SEQUENTIAL: period = speedMs(c.speed, 3000); break;
    case BM_FIREWORK:   period = speedMs(c.speed, 5000); break;
    default:            period = 1000; break;
  }
  // Copies: the travelling motions run in `copies` segments of `seg` pixels.
  // The segments are aligned to the far end (`pad` pixels are cut off the
  // first one), so every stack lands on a whole segment end. With one copy
  // seg == n and pad == 0: exactly the single-pattern behaviour.
  const int copies = ((int)c.copies > n) ? n : (int)c.copies;                  // 1..n
  const int seg = (n + copies - 1) / copies;                                   // 1..n
  const int pad = seg * copies - n;                                            // 0..copies-1
  const bool train = copies > 1;
  const int unit = (int)c.dots + (int)c.gap;                                   // one colour's run, in pixels
  const int nUnits = (n + unit - 1) / unit;
  const int unitCopies = (copies > nUnits) ? nUnits : copies;
  const int segUnits = (nUnits + unitCopies - 1) / unitCopies;                 // sequential: units per copy, 1..nUnits
  if (train) {                                                                 // same bulbs per second as a single copy
    if (c.brightMotion == BM_COMET || c.brightMotion == BM_PAINT) period = period * (uint32_t)seg / (uint32_t)n;
    else if (c.brightMotion == BM_SEQUENTIAL) period = period * (uint32_t)segUnits / (uint32_t)nUnits;
  }
  const uint16_t prevPhase = s.phase;
  s.phase = advance(s.phase32, dt, period);
  if (c.brightMotion != BM_STACKER && s.phase < prevPhase) s.lap = (uint8_t)((s.lap + 1) % LAP_MOD);   // a cycle ended
  int tail = (n / 8 < 3) ? 3 : n / 8;                                         // comet tail
  if (train && tail > seg) tail = seg;
  const int cometSpan = train ? seg : n + tail;                                // one copy: head runs off the end; more: they wrap
  const int cometHead = (int)(((uint32_t)s.phase * (uint32_t)cometSpan) >> 16);
  const int paintFill = (int)(((uint32_t)s.phase * (uint32_t)(2 * seg)) >> 16);  // 0..2*seg
  const int activeUnit = (int)(((uint32_t)s.phase * (uint32_t)segUnits) >> 16);
  if (c.brightMotion == BM_STACKER) {
    const int block = (int)c.dots;
    const uint32_t v = ((uint32_t)c.speed * 64u * dt) / 100u;                 // Q8 px per frame: 2.5 px/s per speed unit
    s.flyPos += v ? v : 1u;
    if (s.stacked >= seg) { s.stacked = 0; s.flyPos = 0; s.lap = (uint8_t)((s.lap + 1) % LAP_MOD); }
    const int limit = seg - (int)s.stacked - block;
    if ((int)(s.flyPos >> 8) >= limit) {
      s.stacked = (uint16_t)(s.stacked + block);
      if (s.stacked > seg) s.stacked = (uint16_t)seg;
      s.flyPos = 0;
    }
  } else {
    s.stacked = 0; s.flyPos = 0;
  }
  const uint8_t globalBreathe = hideChange ? s.sine[s.phase >> 8] : (uint8_t)(40 + ((uint16_t)s.sine[s.phase >> 8] * 215u) / 255u);
  // reshuffle in step with the motion: what happened this frame
  const int waveAdvance = (int)(((s.phase >> 8) - (prevPhase >> 8)) & 255u);   // sine-table steps the wave moved
  const bool pulseStarted = (c.brightMotion == BM_PULSE) && (s.phase < prevPhase);
  const int prevActiveUnit = (int)(((uint32_t)prevPhase * (uint32_t)segUnits) >> 16);
  const bool pulseOn = (s.phase < 6554);                                       // first 10 % of the cycle
  // palette rotation shared by the whole string; the per-traveller motions refine it per pixel
  int rotBase = 0;
  if (synced) rotBase = (int)s.lap + ((c.brightMotion == BM_BREATHE && s.phase >= 0xC000u) ? 1 : 0);   // sine is lowest at 3/4 cycle
  else if (c.colorMotion == CM_STEP) rotBase = (int)s.colorOffset;
  // firework: 0..40 % a white charge runs, 40..50 % burst, 50..100 % fade
  const uint32_t fw = s.phase;
  const int chargePos = (int)((fw * 5u / 2u * (uint32_t)seg) >> 16);          // 0..seg during the first 40 %

  // ---- overlay clocks
  const bool twinkly = (c.overlay == OV_TWINKLE || c.overlay == OV_GLISTEN);
  const uint8_t ovInc = (uint8_t)(twinkly ? ((dt * (c.overlay == OV_GLISTEN ? 24u : 8u)) / 100u + 1u) : 0);
  int sparkles = 0;
  if (c.overlay == OV_SPARKLE) {
    // each bulb flashes about (amount %) times per second
    s.spawnAcc += (uint32_t)n * (uint32_t)c.amount * dt;
    sparkles = (int)(s.spawnAcc / 100000u);
    s.spawnAcc %= 100000u;
    if (sparkles > 32) sparkles = 32;
    for (int k = 0; k < sparkles; ++k) {
      const int at = (int)(s.random() % (uint32_t)n);
      s.ov[at] = 255;                                                          // full white this frame...
      if (rollOnSparkle) s.reroll(at, nc);                                     // ...so it fades back to a new colour
    }
  }
  if (c.overlay == OV_SNOWFALL) {
    const int flakes = 1 + (int)c.amount * (MAX_FLAKES - 1) / 100;
    const uint32_t v = (16u * dt * 50u) / speedMs(c.speed, 1000);          // Q4 px per frame: 1 px per 20 ms at speed 50
    for (int k = 0; k < flakes; ++k) {
      uint32_t p = (uint32_t)s.flake[k] + (v ? v : 1u);
      if (p >= (uint32_t)n * 16u) p -= (uint32_t)n * 16u;
      s.flake[k] = (uint16_t)p;
    }
  }
  if (c.overlay == OV_LIGHTNING) {
    if (!s.lightningOn) {
      if (s.lightningMs > dt) s.lightningMs -= dt;
      else { s.lightningOn = true; s.lightningMs = 0; }
    } else {
      s.lightningMs += dt;
      if (s.lightningMs > 300) {                                                // bolt over: next in 2..20 s (more with amount)
        s.lightningOn = false;
        s.lightningMs = 2000 + s.random() % (uint32_t)(1000 + (100 - c.amount) * 180);
      }
    }
  }
  const bool bolt = c.overlay == OV_LIGHTNING && s.lightningOn &&
                    (s.lightningMs < 40 || (s.lightningMs >= 100 && s.lightningMs < 180));

  // ---- per pixel
  for (int i = 0; i < n; ++i) {
    const int p = effPos(i, n, c.direction);
    const int pl = (p + pad) % seg;                                          // position inside its copy
    uint8_t r = 0, g = 0, b = 0;

    // reshuffle: re-roll this bulb where the motion covers it (bulbs that are dark are re-rolled further down)
    if (rollSynced) {
      bool roll = pulseStarted;
      if (c.brightMotion == BM_WAVE) {
        const int waveLen = (2 * unit * nc < 8) ? 8 : 2 * unit * nc;
        const int idx = ((p * 256) / waveLen + (int)(s.phase >> 8)) & 255;
        roll = ((idx - 192) & 255) < waveAdvance;                              // its trough (sine index 192) passed this frame
      } else if (c.brightMotion == BM_SEQUENTIAL) {
        roll = (activeUnit != prevActiveUnit) && ((p / unit) % segUnits == activeUnit);   // the bright block just arrived
      }
      if (roll) s.reroll(i, nc);
    }

    // palette rotation for this bulb: which traveller it belongs to
    int rotRaw = rotBase;
    if (synced) {
      if (c.brightMotion == BM_COMET && train) {
        // the comet whose head is in copy k on lap L was in copy k-1 on lap L-1: L - k names it for its whole run
        int k = (p + pad) / seg;
        if (cometHead - pl < 0) ++k;                                           // this is the tail of the comet ahead
        rotRaw = rotBase + LAP_MOD - (k % LAP_MOD);
      } else if (c.brightMotion == BM_STACKER) {
        const int block = (int)c.dots;
        const int landed = (pl >= seg - (int)s.stacked) ? (seg - 1 - pl) / block : (int)s.stacked / block;   // else: the block in flight
        rotRaw = rotBase + landed;
      } else if (c.brightMotion == BM_WAVE) {
        // same position as the brightness below; the sine is lowest at 192, so count the troughs that have passed
        const int waveLen = (2 * unit * nc < 8) ? 8 : 2 * unit * nc;
        rotRaw = rotBase + (((p * 256) / waveLen + (int)(s.phase >> 8) + 64) >> 8);
      } else if (c.brightMotion == BM_SEQUENTIAL) {
        if ((p / unit) % segUnits <= activeUnit) rotRaw = rotBase + 1;         // the bright block has been here this lap
      }
    }
    const int rot = rotRaw % nc;                                               // rotRaw >= 0

    // colour source
    const int q = (c.colorMotion == CM_SLIDE) ? (p + (int)s.slide) : p;      // slid position
    switch (c.source) {
      case SRC_SINGLE: {
        const uint8_t *col = pal[(0 + rot) % nc];
        r = col[0]; g = col[1]; b = col[2];
        break;
      }
      case SRC_SCATTERED: {
        const uint8_t *col = pal[((int)(s.pick[i] & 0x7F) + (int)rot) % nc];
        r = col[0]; g = col[1]; b = col[2];
        break;
      }
      case SRC_GRADIENT:
      case SRC_MIRRORED: {
        int pos = (c.source == SRC_MIRRORED) ? effPos(i, n, DIR_MIDDLE_OUT) : i;
        if (c.colorMotion == CM_SLIDE) pos = (pos + (int)s.slide) % n;
        // position 0..n-1 across (nc) stops laid end to end (the last wraps to the first)
        const uint32_t span = (uint32_t)pos * (uint32_t)nc * 256u / (uint32_t)n;   // 0..nc*256
        const int k = (int)(span >> 8) % nc, k2 = (k + 1 + (int)rot) % nc;
        const uint8_t t = (uint8_t)(span & 255u);
        const uint8_t *a = pal[(k + (int)rot) % nc], *bb = pal[k2];
        r = lerp8(a[0], bb[0], t); g = lerp8(a[1], bb[1], t); b = lerp8(a[2], bb[2], t);
        break;
      }
      case SRC_RAINBOW: {
        int pos = (c.colorMotion == CM_SLIDE) ? (p + (int)s.slide) % n : p;
        uint32_t h = ((uint32_t)pos * 1536u) / (uint32_t)n;
        if (c.colorMotion == CM_DRIFT) h += s.hue;
        if (c.colorMotion == CM_STEP) h += (uint32_t)rot * 1536u / (uint32_t)nc;
        hueToRgb((uint16_t)(h % 1536u), r, g, b);
        break;
      }
      case SRC_BLOCKS:
      default: {
        const int inUnit = q % unit;
        if (inUnit < (int)c.dots) {
          const uint8_t *col = pal[((q / unit) + (int)rot) % nc];
          r = col[0]; g = col[1]; b = col[2];
        }
        break;
      }
    }

    // brightness motion -> scale 0..255 (white = override colour)
    uint8_t scale = 255;
    bool white = false;
    switch (c.brightMotion) {
      case BM_WAVE: {
        const int waveLen = (2 * unit * nc < 8) ? 8 : 2 * unit * nc;
        const uint8_t idx = (uint8_t)(((p * 256) / waveLen + (s.phase >> 8)) & 255);
        // stepping colours: the trough goes fully dark so the change is hidden in it
        scale = hideChange ? s.sine[idx] : (uint8_t)(30 + ((uint16_t)s.sine[idx] * 225u) / 255u);
        break;
      }
      case BM_COMET: {
        int d = cometHead - pl;
        if (train && d < 0) d += seg;
        if (d < 0 || d >= tail) scale = 0;
        else { const int k = tail - d; scale = (uint8_t)((k * k * 255) / (tail * tail)); }
        break;
      }
      case BM_PAINT:
        scale = (uint8_t)((paintFill < seg) ? ((pl < paintFill) ? 255 : 0) : ((pl < paintFill - seg) ? 0 : 255));
        break;
      case BM_STACKER: {
        const int fly = (int)(s.flyPos >> 8);
        const bool lit = (pl >= seg - (int)s.stacked) || (pl >= fly && pl < fly + (int)c.dots);
        scale = (uint8_t)(lit ? 255 : 0);
        break;
      }
      case BM_BREATHE:    scale = globalBreathe; break;
      case BM_PULSE:      scale = (uint8_t)(pulseOn ? 255 : 60); break;
      case BM_SEQUENTIAL: scale = (uint8_t)(((p / unit) % segUnits == activeUnit) ? 255 : 50); break;
      case BM_FIREWORK: {
        if (fw < 26214u) {                                                      // charge
          const int d = chargePos - pl;
          if (d >= 0 && d < 3) { white = true; scale = (uint8_t)(255 - d * 80); } else scale = 0;
        } else if (fw < 32768u) {
          scale = 255;                                                          // burst
        } else {
          const uint32_t f = (65535u - fw) * 255u / 32768u;                     // 255..0
          scale = (uint8_t)((f * f) / 255u);
        }
        break;
      }
      default: break;
    }

    // dark: it comes back a different colour. Once per dark spell, or two rolls could land on the old colour.
    // (Wave is re-rolled at its trough above: at high speed a frame can step over its few black bulbs.)
    if (rollSynced && !white && c.brightMotion != BM_WAVE) {
      if (scale != 0) s.pick[i] = (uint8_t)(s.pick[i] & 0x7F);
      else if (!(s.pick[i] & PICK_ROLLED)) { s.reroll(i, nc); s.pick[i] = (uint8_t)(s.pick[i] | PICK_ROLLED); }
    }

    // overlay
    uint8_t ovMul = 255;
    bool ovWhite = false;
    switch (c.overlay) {
      case OV_TWINKLE: {
        const uint8_t h = (uint8_t)((uint32_t)i * 2654435761u >> 24);        // per-bulb hash
        if (h % 100 < c.amount) {
          s.ov[i] = (uint8_t)(s.ov[i] + ovInc + (h & 3));
          ovMul = (uint8_t)(64 + ((uint16_t)tri((uint16_t)(s.ov[i] << 8)) * 191u) / 255u);
        }
        break;
      }
      case OV_GLISTEN: {
        const uint8_t h = (uint8_t)((uint32_t)i * 2654435761u >> 24);
        s.ov[i] = (uint8_t)(s.ov[i] + ovInc + (h & 7));
        ovMul = (uint8_t)(150 + ((uint16_t)tri((uint16_t)(s.ov[i] << 8)) * 105u) / 255u);
        break;
      }
      case OV_SPARKLE:
        if (s.ov[i]) {
          ovWhite = true; ovMul = s.ov[i];
          s.ov[i] = (uint8_t)((s.ov[i] > dt * 2) ? s.ov[i] - dt * 2 : 0);    // ~120 ms flash
        }
        break;
      case OV_CANDLE: {
        int v = (int)s.ov[i] + (int)(s.random() % 17u) - 8;
        if (v < 110) v = 110;
        if (v > 255) v = 255;
        s.ov[i] = (uint8_t)v;
        ovMul = s.ov[i];
        break;
      }
      case OV_SNOWFALL: {
        const int flakes = 1 + (int)c.amount * (MAX_FLAKES - 1) / 100;
        for (int k = 0; k < flakes; ++k) {
          const int fp = (int)(s.flake[k] >> 4);
          const int d = (c.direction == DIR_BACKWARD) ? (p - fp) : (fp - p);  // flakes move with the direction
          if (d == 0) { ovWhite = true; ovMul = 255; }
          else if (d == 1 && !ovWhite) { ovWhite = true; ovMul = 100; }
        }
        break;
      }
      case OV_LIGHTNING:
        if (bolt) { ovWhite = true; ovMul = 255; }
        break;
      default: break;
    }

    // compose
    if (white) { r = g = b = 255; }
    r = scale8(r, scale); g = scale8(g, scale); b = scale8(b, scale);
    if (ovWhite) {                                                               // white sparkle over the colour
      r = (uint8_t)(r + scale8((uint8_t)(255 - r), ovMul));
      g = (uint8_t)(g + scale8((uint8_t)(255 - g), ovMul));
      b = (uint8_t)(b + scale8((uint8_t)(255 - b), ovMul));
    } else if (ovMul != 255) {
      r = scale8(r, ovMul); g = scale8(g, ovMul); b = scale8(b, ovMul);
    }
    if (c.spacing > 1 && (i % c.spacing) != 0) { r = g = b = 0; }
    setPixel(i, scale8(r, c.brightness), scale8(g, c.brightness), scale8(b, c.brightness));
  }
}

// ---------------------------------------------------------------- the show
// Built-in scenes: picks on the four axes that use the user's palette, dots,
// gap and spacing. Rotated through by showAdvance().
struct Scene { const char *name; uint8_t source, colorMotion, brightMotion, direction, overlay, speed, amount; };
constexpr int SCENE_COUNT = 14;
static const Scene SCENES[SCENE_COUNT] = {
  { "Candy cane",       SRC_BLOCKS,    CM_SLIDE,     BM_STEADY,     DIR_FORWARD,       OV_NONE,      25,  0  },
  { "Twinkle",          SRC_BLOCKS,    CM_FIXED,     BM_STEADY,     DIR_FORWARD,       OV_TWINKLE,   50,  60 },
  { "Comet",            SRC_BLOCKS,    CM_FIXED,     BM_COMET,      DIR_MIDDLE_OUT,    OV_SPARKLE,   50,  10 },
  { "Waves",            SRC_GRADIENT,  CM_DRIFT,     BM_WAVE,       DIR_FORWARD,       OV_NONE,      40,  0  },
  { "Paint",            SRC_BLOCKS,    CM_STEP,      BM_PAINT,      DIR_FORWARD,       OV_NONE,      50,  0  },
  { "Stacker",          SRC_BLOCKS,    CM_STEP,      BM_STACKER,    DIR_FORWARD,       OV_NONE,      60,  0  },
  { "Breathe",          SRC_MIRRORED,  CM_BREATHE,   BM_BREATHE,    DIR_FORWARD,       OV_NONE,      30,  0  },
  { "Sparkle",          SRC_SCATTERED, CM_RESHUFFLE, BM_STEADY,     DIR_FORWARD,       OV_SPARKLE,   50,  30 },
  { "Firework",         SRC_SINGLE,    CM_STEP,      BM_FIREWORK,   DIR_FORWARD,       OV_NONE,      50,  0  },
  { "Snowfall",         SRC_BLOCKS,    CM_FIXED,     BM_STEADY,     DIR_FORWARD,       OV_SNOWFALL,  40,  50 },
  { "Rainbow",          SRC_RAINBOW,   CM_SLIDE,     BM_STEADY,     DIR_FORWARD,       OV_NONE,      40,  0  },
  { "Sequential",       SRC_BLOCKS,    CM_FIXED,     BM_SEQUENTIAL, DIR_FORWARD,       OV_GLISTEN,   50,  30 },
  { "Candle",           SRC_SINGLE,    CM_FIXED,     BM_STEADY,     DIR_FORWARD,       OV_CANDLE,    50,  100},
  { "Storm",            SRC_SCATTERED, CM_FIXED,     BM_WAVE,       DIR_OUT_TO_MIDDLE, OV_LIGHTNING, 20,  50 },
};

// Fill `out` with scene `index` on top of the user's palette/geometry in `user`.
static inline void sceneConfig(int index, const Config &user, Config &out) {
  if (index < 0 || index >= SCENE_COUNT) index = 0;
  out = user;
  const Scene &sc = SCENES[index];
  out.source = sc.source;
  out.colorMotion = sc.colorMotion;
  out.brightMotion = sc.brightMotion;
  out.direction = sc.direction;
  out.overlay = sc.overlay;
  out.speed = sc.speed;
  out.amount = sc.amount;
  sanitize(out);
}

// Advance the show clock; returns the scene to display. Disabled scenes
// (bit clear in `mask`) are skipped; an empty mask shows scene 0.
static inline int showAdvance(State &s, uint16_t mask, uint32_t dwellMs, uint32_t dtMs) {
  if (mask == 0) mask = 1;
  if (dwellMs < 1000) dwellMs = 1000;
  if (s.scene >= SCENE_COUNT) s.scene = 0;
  s.dwellMs += clampDt(dtMs);
  bool changed = false;
  if (s.dwellMs >= dwellMs) {
    s.dwellMs = 0;
    for (int k = 1; k <= SCENE_COUNT; ++k) {
      const int cand = (s.scene + k) % SCENE_COUNT;
      if (mask & (uint16_t)(1u << cand)) { s.scene = (uint8_t)cand; changed = true; break; }
    }
  }
  if (!(mask & (uint16_t)(1u << s.scene))) {                   // current scene got disabled
    for (int k = 0; k < SCENE_COUNT; ++k) if (mask & (uint16_t)(1u << k)) { s.scene = (uint8_t)k; changed = true; break; }
  }
  if (changed) s.resetAnimation();
  return s.scene;
}

}  // namespace roofline
