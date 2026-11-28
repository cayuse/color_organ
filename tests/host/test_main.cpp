// Host-side tests for the pure-logic modules of the color organ firmware.
// Build + run with tests/run_host_tests.sh (g++ with ASan + UBSan, so any
// out-of-bounds access, signed overflow or bad float->int cast fails the run).
//
// These cover exactly the classes of bug the audit found: array indexing,
// counter/timer wrap-around, NaN latch-up, settings corruption and long-run
// numeric drift. Add a test here whenever a pure header gains behaviour.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <random>
#include <vector>

#include "../../config.h"
#include "../../timeutil.h"
#include "../../colorutil.h"
#include "../../dsp.h"
#include "../../cycler.h"
#include "../../layout.h"
#include "../../settings.h"

// The same FFT library the firmware uses (its non-Arduino code path).
#include "arduinoFFT.h"

static int g_checks = 0;
static int g_failures = 0;
static const char *g_test = "";

#define CHECK(cond)                                                              \
  do {                                                                           \
    ++g_checks;                                                                  \
    if (!(cond)) {                                                               \
      ++g_failures;                                                              \
      if (g_failures <= 40) printf("  FAIL [%s] %s:%d: %s\n", g_test, __FILE__, __LINE__, #cond); \
    }                                                                            \
  } while (0)

#define TEST(name) static void name(); static struct name##_reg { name##_reg() { reg(#name, name); } } name##_inst; static void name()

struct TestEntry { const char *name; void (*fn)(); };
static std::vector<TestEntry> &tests() { static std::vector<TestEntry> t; return t; }
static void reg(const char *n, void (*f)()) { tests().push_back({n, f}); }

// ============================================================================ timing
TEST(elapsed_is_wrap_safe) {
  CHECK(!elapsed(100, 100, 1));
  CHECK(elapsed(101, 100, 1));
  // start just before the 49.7-day wrap, now just after it
  CHECK(!elapsed(5u, 0xFFFFFFF0u, 100));
  CHECK(elapsed(0x54u, 0xFFFFFFF0u, 100));       // exactly 100 ms later
  CHECK(elapsed(0x60u, 0xFFFFFFF0u, 100));
  // interval 0 is always due
  CHECK(elapsed(7, 7, 0));
}

TEST(debouncer_rejects_glitches_and_bounce) {
  Debouncer d;
  uint32_t t = 1000;
  // 10 seconds of 1 ms noise spikes every 7 ms: must never fire
  int fired = 0;
  for (int i = 0; i < 10000; ++i, ++t) fired += d.update((i % 7) == 0, t, 60, 1500);
  CHECK(fired == 0);
  // noisy "mostly pressed" input that never holds 60 ms continuously
  for (int i = 0; i < 10000; ++i, ++t) fired += d.update((i % 50) != 0, t, 60, 1500);
  CHECK(fired == 0);
  // release, then a real press: fires exactly once however long it is held
  for (int i = 0; i < 100; ++i, ++t) fired += d.update(false, t, 60, 1500);
  for (int i = 0; i < 5000; ++i, ++t) fired += d.update(true, t, 60, 1500);
  CHECK(fired == 1);
  // a second, separate press long after the first: fires again
  for (int i = 0; i < 100; ++i, ++t) fired += d.update(false, t, 60, 1500);
  for (int i = 0; i < 300; ++i, ++t) fired += d.update(true, t, 60, 1500);
  CHECK(fired == 2);
  // release + re-press inside the 1500 ms lockout of that press: ignored
  for (int i = 0; i < 20; ++i, ++t) fired += d.update(false, t, 60, 1500);
  for (int i = 0; i < 200; ++i, ++t) fired += d.update(true, t, 60, 1500);
  CHECK(fired == 2);
}

TEST(debouncer_works_across_millis_wrap) {
  Debouncer d;
  uint32_t t = 0xFFFFFF00u;
  int fired = 0;
  for (int i = 0; i < 50; ++i, ++t) fired += d.update(false, t, 60, 1500);
  for (int i = 0; i < 1000; ++i, ++t) fired += d.update(true, t, 60, 1500);   // crosses 0
  CHECK(fired == 1);
  for (int i = 0; i < 2000; ++i, ++t) fired += d.update(false, t, 60, 1500);
  for (int i = 0; i < 200; ++i, ++t) fired += d.update(true, t, 60, 1500);
  CHECK(fired == 2);
}

// ============================================================================ colour
TEST(toU8_saturates_and_handles_nan) {
  CHECK(toU8(-5.0f) == 0);
  CHECK(toU8(0.0f) == 0);
  CHECK(toU8(254.9f) == 254);
  CHECK(toU8(255.0f) == 255);
  CHECK(toU8(1e9f) == 255);
  CHECK(toU8(NAN) == 0);
  CHECK(toU8(INFINITY) == 255);
  CHECK(toU8(-INFINITY) == 0);
}

TEST(scale8_endpoints) {
  for (int v = 0; v < 256; ++v) {
    CHECK(scale8((uint8_t)v, 255) == v);
    CHECK(scale8((uint8_t)v, 0) == 0);
    CHECK(scale8((uint8_t)v, 128) <= v);
  }
}

TEST(hsv_roundtrip_primaries) {
  uint8_t r, g, b;
  hsvToRgb(0, 255, 255, r, g, b);   CHECK(r == 255 && g == 0 && b == 0);
  hsvToRgb(120, 255, 255, r, g, b); CHECK(r == 0 && g == 255 && b == 0);
  hsvToRgb(240, 255, 255, r, g, b); CHECK(r == 0 && g == 0 && b == 255);
  hsvToRgb(360, 255, 255, r, g, b); CHECK(r == 255 && g == 0 && b == 0);   // wraps
  hsvToRgb(65535, 255, 255, r, g, b);                                       // any value is legal
  // every RGB -> HSV must give hue < 360
  for (int R = 0; R < 256; R += 5) for (int G = 0; G < 256; G += 5) for (int B = 0; B < 256; B += 5) {
    uint16_t h; uint8_t s, v;
    rgbToHsv((uint8_t)R, (uint8_t)G, (uint8_t)B, h, s, v);
    CHECK(h < 360);
  }
}

TEST(interpolation_endpoints_and_bad_t) {
  const uint8_t a[3] = {10, 200, 30}, b[3] = {250, 5, 90};
  uint8_t o[3];
  interpolateColorRGB(a, b, 0.0f, o); CHECK(o[0] == 10 && o[1] == 200 && o[2] == 30);
  interpolateColorRGB(a, b, 1.0f, o); CHECK(o[0] == 250 && o[1] == 5 && o[2] == 90);
  interpolateColorRGB(a, b, -3.0f, o); CHECK(o[0] == 10);
  interpolateColorRGB(a, b, 9.0f, o);  CHECK(o[0] == 250);
  interpolateColorRGB(a, b, NAN, o);   CHECK(o[0] == 10);
  interpolateColorHSV(a, b, NAN, o);   // must not trip UBSan
  interpolateColorHSV(a, b, 0.5f, o);
}

// ============================================================================ cycler
TEST(cycler_timebase_wraps_seamlessly) {
  // The value after the wrap must continue the same sequence: advancing from
  // PERIOD-STEP lands on 0, and every style's phase at PERIOD equals phase at 0.
  CHECK(CYCLER_TIMEBASE_PERIOD % CYCLER_TIMEBASE_STEP == 0);
  CHECK(cyclerAdvance(CYCLER_TIMEBASE_PERIOD - CYCLER_TIMEBASE_STEP) == 0);
  // whole number of cycles per period for every style
  CHECK(fmodf(CYCLER_TIMEBASE_PERIOD * 0.1f, 360.0f) < 1e-3f);
  CHECK(fmodf(CYCLER_TIMEBASE_PERIOD * 0.2f, 360.0f) < 1e-3f);
  CHECK(fmodf(CYCLER_TIMEBASE_PERIOD * 0.4f, 360.0f) < 1e-3f);
  for (int nc = 2; nc <= 5; ++nc) {
    float cyc = CYCLER_TIMEBASE_PERIOD * 0.05f / (float)nc;
    CHECK(fabsf(cyc - roundf(cyc)) < 1e-3f);
  }
  // simulate ten years of 25 ms frames: stays in range forever
  uint16_t t = 0;
  for (uint64_t i = 0; i < 12614400000ULL / 1000; ++i) t = cyclerAdvance(t);   // sampled
  CHECK(t < CYCLER_TIMEBASE_PERIOD);
}

TEST(cycler_all_styles_all_phases_in_bounds) {
  // ASan/UBSan will flag any table over-read; this sweeps every time value.
  static const uint8_t grad[CYCLER_MAX_GRADIENT_COLORS][3] = {
    {0, 0, 128}, {0, 200, 200}, {255, 0, 0}, {0, 255, 0}, {255, 0, 255}};
  const int counts[] = {1, 2, 7, 120, 499, 500};
  for (int style = 0; style <= 5; ++style) {           // 5 = invalid style, must not crash
    for (int dir = -1; dir <= 1; dir += 2) {
      for (int nc = 0; nc <= 7; ++nc) {                // includes illegal colour counts
        if (style != 4 && nc != 2) continue;
        for (int density : {10, 80, 200, 255}) {
          for (int blend = 0; blend < 2; ++blend) {
            if (style != 4 && blend != 0) continue;
            CyclerParams p{(uint8_t)style, (uint8_t)density, (int8_t)dir, (uint8_t)nc, (uint8_t)blend, grad};
            for (int n : counts) {
              for (int t = 0; t < CYCLER_TIMEBASE_PERIOD; t += (n > 100 ? 37 : 1)) {
                uint8_t rgb[3];
                cyclerPixel(p, (uint16_t)t, 0, n, rgb);
                cyclerPixel(p, (uint16_t)t, n - 1, n, rgb);
                cyclerPixel(p, (uint16_t)t, n / 2, n, rgb);
              }
            }
          }
        }
      }
    }
  }
  CHECK(true);
}

TEST(wrapPositive_never_returns_period) {
  // The classic trap: fmodf(-tiny, 360) + 360 == 360.0f exactly.
  CHECK(wrapPositive(-1e-7f, 360.0f) < 360.0f);
  CHECK(wrapPositive(-1e-30f, 360.0f) < 360.0f);
  CHECK(wrapPositive(360.0f, 360.0f) == 0.0f);
  CHECK(wrapPositive(NAN, 360.0f) == 0.0f);
  CHECK(wrapPositive(INFINITY, 360.0f) == 0.0f);
  std::mt19937 rng(1);
  std::uniform_real_distribution<float> dist(-1e6f, 1e6f);
  for (int i = 0; i < 2000000; ++i) {
    float w = wrapPositive(dist(rng), 5.0f);
    CHECK(w >= 0.0f && w < 5.0f);
  }
}

TEST(cycler_continuity_at_wrap) {
  // Frame before the wrap and frame after must differ by no more than any two
  // neighbouring frames (i.e. no visible jump when the clock wraps).
  static const uint8_t grad[CYCLER_MAX_GRADIENT_COLORS][3] = {
    {0, 0, 128}, {0, 200, 200}, {255, 0, 0}, {0, 255, 0}, {255, 0, 255}};
  for (int style = 0; style <= 3; ++style) {
    CyclerParams p{(uint8_t)style, 80, 1, 2, GRADIENT_BLEND_RGB, grad};
    int maxStep = 0, wrapStep = 0;
    uint16_t t = 0;
    uint8_t prev[3];
    cyclerPixel(p, t, 10, 120, prev);
    for (int i = 0; i < CYCLER_TIMEBASE_PERIOD / CYCLER_TIMEBASE_STEP; ++i) {
      uint16_t nt = cyclerAdvance(t);
      uint8_t cur[3];
      cyclerPixel(p, nt, 10, 120, cur);
      int d = abs(cur[0] - prev[0]) + abs(cur[1] - prev[1]) + abs(cur[2] - prev[2]);
      if (nt < t) wrapStep = d; else if (d > maxStep) maxStep = d;
      memcpy(prev, cur, 3);
      t = nt;
    }
    CHECK(wrapStep <= maxStep + 1);
  }
}

// ============================================================================ layout
// Renders into a per-pixel record of which band colour landed where.
struct Frame {
  int n;
  int outOfRange = 0;
  std::vector<int> band;      // -1 = untouched, else band index
  std::vector<int> writes;
  explicit Frame(int count) : n(count), band(count, -1), writes(count, 0) {}
};
static const uint8_t TEST_COLORS[4][3] = {{10, 0, 0}, {20, 0, 0}, {30, 0, 0}, {40, 0, 0}};   // red = 10*(band+1)

static Frame renderFrame(int total, int ppc, int repeats, bool colorMirrored, bool motionMirrored, bool vu,
                         const float lv[4]) {
  Frame f(total > MAX_PIXELS ? MAX_PIXELS : (total < 0 ? 0 : total));
  OrganLayout L{(uint16_t)total, (uint8_t)ppc, (uint8_t)repeats, colorMirrored, motionMirrored, vu, 255, TEST_COLORS};
  renderColorOrgan(L, lv, [&](int i, uint8_t r, uint8_t, uint8_t) {
    if (i < 0 || i >= f.n) { ++f.outOfRange; return; }
    f.writes[i]++;
    f.band[i] = r / 10 - 1;
  });
  return f;
}

TEST(layout_exhaustive_bounds_and_no_double_writes) {
  // Every pixel count x repeats x channel width x 8 mode combinations: no index
  // outside [0, total), and no pixel claimed by two bands.
  const float levels[3][4] = {{1, 1, 1, 1}, {0.07f, 0.5f, 0.93f, NAN}, {0.3f, 1e9f, -4.0f, 0.999f}};
  long bad = 0, doubles = 0;
  for (int total = 1; total <= MAX_PIXELS; ++total) {
    for (int repeats = 1; repeats <= ORGAN_MAX_REPEATS; ++repeats) {
      for (int ppc = 1; ppc <= ORGAN_MAX_PPC; ppc += (total % 25 == 0 ? 1 : 11)) {
        for (int modes = 0; modes < 8; ++modes) {
          Frame f = renderFrame(total, ppc, repeats, modes & 1, modes & 2, modes & 4, levels[(total + ppc + modes) % 3]);
          bad += f.outOfRange;
          for (int w : f.writes) doubles += (w > 1);
        }
      }
    }
  }
  CHECK(bad == 0);
  CHECK(doubles == 0);
}

TEST(layout_hostile_config_is_clamped) {
  const float lv[4] = {1e30f, -1e30f, NAN, INFINITY};
  for (int total : {0, 1, 3, 500, 501, 65535}) {
    for (int repeats : {0, 1, 10, 11, 255}) {
      for (int ppc : {0, 1, 125, 126, 255}) {
        for (int modes = 0; modes < 8; ++modes) {
          Frame f = renderFrame(total, ppc, repeats, modes & 1, modes & 2, modes & 4, lv);
          CHECK(f.outOfRange == 0);
        }
      }
    }
  }
}

TEST(layout_pixels_per_channel_is_honoured_exactly) {
  // The reported bug: 500 configured pixels, 10 per channel, 1 repeat must give
  // four 10-pixel blocks at the start of the strip - not four 125-pixel blocks.
  const float full[4] = {1, 1, 1, 1};
  Frame f = renderFrame(500, 10, 1, false, false, false, full);
  for (int i = 0; i < 500; ++i) CHECK(f.band[i] == (i < 40 ? i / 10 : -1));
  // and for every width: block k of the pattern is band k%4, everything after is dark
  for (int ppc = 1; ppc <= ORGAN_MAX_PPC; ++ppc) {
    for (int repeats = 1; repeats <= ORGAN_MAX_REPEATS; ++repeats) {
      Frame g = renderFrame(500, ppc, repeats, false, false, false, full);
      int used = organPatternLength(ppc, repeats);
      for (int i = 0; i < 500; ++i) CHECK(g.band[i] == (i < used ? (i / ppc) % 4 : -1));
    }
  }
}

TEST(layout_pattern_is_cut_off_at_the_end_of_the_strip) {
  const float full[4] = {1, 1, 1, 1};
  Frame f = renderFrame(50, 15, 1, false, false, false, full);      // wants 60, strip has 50
  for (int i = 0; i < 50; ++i) CHECK(f.band[i] == i / 15);          // band 3 gets only 5 pixels
}

TEST(layout_mirrored_colours) {
  const float full[4] = {1, 1, 1, 1};
  // default: 120 px, 15/channel, 2 repeats -> a b c d d c b a
  Frame f = renderFrame(120, 15, 2, true, true, false, full);
  const int expect[8] = {0, 1, 2, 3, 3, 2, 1, 0};
  for (int i = 0; i < 120; ++i) CHECK(f.band[i] == expect[i / 15]);
  // one repeat: nothing to mirror, plain a b c d
  Frame one = renderFrame(40, 10, 1, true, false, false, full);
  for (int i = 0; i < 40; ++i) CHECK(one.band[i] == i / 10);
  // any even repeat count is symmetric about the middle of the pattern
  for (int repeats = 2; repeats <= 10; repeats += 2) {
    int used = organPatternLength(5, repeats);
    Frame m = renderFrame(used, 5, repeats, true, false, false, full);
    for (int i = 0; i < used; ++i) CHECK(m.band[i] == m.band[used - 1 - i]);
  }
}

TEST(layout_vu_meter_lights_exactly_level_times_width) {
  for (int ppc : {1, 2, 7, 10, 15, 125}) {
    for (int step = 0; step <= 20; ++step) {
      float lvl = (float)step / 20.0f;
      const float lv[4] = {lvl, lvl, lvl, lvl};
      int want = (int)(lvl * (float)ppc);
      for (int motion = 0; motion < 2; ++motion) {
        Frame f = renderFrame(4 * ppc, ppc, 1, false, motion, true, lv);
        for (int b = 0; b < 4; ++b) {
          int lit = 0;
          for (int i = b * ppc; i < (b + 1) * ppc; ++i) lit += (f.band[i] == b);
          CHECK(lit == want);                       // (v1's mirrored fill was full at 50%)
        }
        if (!motion) {                              // forward: a solid bar from the block's low end
          for (int i = 0; i < ppc; ++i) CHECK((f.band[i] == 0) == (i < want));
        } else {                                    // both ends: symmetric within a pixel
          int low = 0, high = 0;
          for (int i = 0; i < ppc && f.band[i] == 0; ++i) ++low;
          for (int i = ppc - 1; i >= 0 && f.band[i] == 0; --i) ++high;
          if (want < ppc) { CHECK(low + high == want); CHECK(low - high == 0 || low - high == 1); }
        }
      }
    }
  }
}

TEST(layout_vu_in_mirrored_layout_is_a_mirror_image) {
  const float lv[4] = {0.2f, 0.4f, 0.6f, 0.8f};
  for (int motion = 0; motion < 2; ++motion) {
    Frame f = renderFrame(80, 10, 2, true, motion, true, lv);
    if (!motion) { for (int i = 0; i < 80; ++i) CHECK(f.band[i] == f.band[79 - i]); }
    else {
      // both-ends fill puts the odd pixel at the low end, so compare lit counts per block
      for (int blk = 0; blk < 4; ++blk) {
        int a = 0, b = 0;
        for (int i = 0; i < 10; ++i) { a += (f.band[blk * 10 + i] >= 0); b += (f.band[(7 - blk) * 10 + i] >= 0); }
        CHECK(a == b);
      }
    }
  }
}

TEST(layout_zero_level) {
  const float zero[4] = {0, 0, 0, 0};
  Frame vu = renderFrame(120, 15, 2, true, true, true, zero);
  for (int i = 0; i < 120; ++i) CHECK(vu.band[i] == -1);            // VU: nothing lit
}

// ============================================================================ settings
TEST(settings_roundtrip) {
  Settings a;
  settingsDefaults(a);
  a.mode = MODE_CYCLER;
  a.brightness = 77;
  a.colorOrder = COLOR_ORDER_RGB;
  a.totalPixels = 499;
  a.cyclerDirection = -1;
  a.cyclerPixels = 321;
  a.gradientColors[4][2] = 9;
  a.chasePixels = 500;
  a.bandColor[3][1] = 42;
  uint8_t img[SETTINGS_IMAGE_SIZE];
  memset(img, 0xEE, sizeof(img));
  settingsEncode(a, img);
  Settings b;
  CHECK(settingsDecode(img, b));
  CHECK(memcmp(&a, &b, sizeof(a)) == 0);
  // legacy bytes this firmware does not own are preserved
  CHECK(img[SO_CYCLER + 1] == 0xEE);
  CHECK(img[SO_SINGLE + 3] == 0xEE);
  CHECK(img[SO_RANDOM_LEGACY] == 0xEE && img[SO_RANDOM_LEGACY + 1] == 0xEE);
  CHECK(img[47] == 0xEE);
}

TEST(settings_v1_image_is_read_correctly) {
  // A hand-built image exactly as the v1 firmware wrote it.
  uint8_t img[SETTINGS_IMAGE_SIZE] = {0};
  img[0] = 0xCE; img[1] = 0xAB;          // magic 0xABCE little endian
  img[2] = 1;                            // color organ
  img[3] = 200;                          // brightness
  img[4] = 1;                            // RGB order
  img[5] = 1; img[6] = 2; img[7] = 3;    // band 0 colour
  img[17] = 20; img[18] = 3; img[19] = 1; img[20] = 1; img[21] = 0;
  img[22] = 100; img[24] = 0x2C; img[25] = 0x01;   // cycler speed, pixels 300
  img[26] = 4; img[27] = 150; img[28] = 0xFF;      // style, density, direction -1
  img[29] = 5; img[30] = 12;
  img[31] = 9;                           // gradient colour 0 red
  img[46] = 1;                           // blend RGB
  img[48] = 7; img[49] = 8; img[50] = 9; img[52] = 0xF4; img[53] = 0x01;   // single, pixels 500
  img[56] = 25; img[57] = 4; img[58] = 5; img[59] = 6; img[60] = 10; img[61] = 0;
  img[62] = 0x78; img[63] = 0x00;        // 120 pixels
  Settings s;
  CHECK(settingsDecode(img, s));
  CHECK(s.mode == MODE_COLOR_ORGAN && s.brightness == 200 && s.colorOrder == COLOR_ORDER_RGB);
  CHECK(s.bandColor[0][0] == 1 && s.bandColor[0][1] == 2 && s.bandColor[0][2] == 3);
  CHECK(s.organPixelsPerChannel == 20 && s.organRepeats == 3);
  CHECK(s.organColorMode == COLOR_CONTINUOUS && s.organVisualMode == VISUAL_VU && s.organMotionMode == MOTION_FORWARD);
  CHECK(s.cyclerSpeed == 100 && s.cyclerPixels == 300 && s.cyclerStyle == 4 && s.cyclerDensity == 150);
  CHECK(s.cyclerDirection == -1 && s.gradientNumColors == 5 && s.gradientPixelsPerSegment == 12);
  CHECK(s.gradientColors[0][0] == 9 && s.gradientBlendMode == GRADIENT_BLEND_RGB);
  CHECK(s.singleColor[0] == 7 && s.singleColor[2] == 9 && s.singlePixels == 500);
  CHECK(s.chaseSpeed == 25 && s.chaseColor[1] == 5 && s.chasePixels == 10);
  CHECK(s.totalPixels == 120);
}

static bool settingsInRange(const Settings &s) {
  return s.mode < MODE_COUNT && s.colorOrder <= 1 && s.totalPixels >= 1 && s.totalPixels <= MAX_PIXELS &&
         s.organPixelsPerChannel >= 1 && s.organPixelsPerChannel <= ORGAN_MAX_PPC && s.organRepeats >= 1 && s.organRepeats <= ORGAN_MAX_REPEATS &&
         s.organColorMode <= 1 && s.organVisualMode <= 1 && s.organMotionMode <= 1 &&
         s.cyclerSpeed >= 25 && s.cyclerSpeed <= 150 && s.cyclerPixels >= 1 && s.cyclerPixels <= MAX_PIXELS &&
         s.cyclerStyle <= 4 && s.cyclerDensity >= 10 && s.cyclerDensity <= 200 &&
         (s.cyclerDirection == 1 || s.cyclerDirection == -1) &&
         s.gradientNumColors >= 2 && s.gradientNumColors <= 5 && s.gradientPixelsPerSegment <= 20 &&
         s.gradientBlendMode <= 1 && s.singlePixels >= 1 && s.singlePixels <= MAX_PIXELS &&
         s.chaseSpeed >= 25 && s.chaseSpeed <= 150 && s.chasePixels >= 1 && s.chasePixels <= MAX_PIXELS;
}

TEST(settings_garbage_never_yields_out_of_range_values) {
  std::mt19937 rng(12345);
  uint8_t img[SETTINGS_IMAGE_SIZE];
  for (int iter = 0; iter < 200000; ++iter) {
    for (auto &b : img) b = (uint8_t)rng();
    img[0] = 0xCE; img[1] = 0xAB;      // valid magic, random everything else
    Settings s;
    CHECK(settingsDecode(img, s));
    CHECK(settingsInRange(s));
  }
  // erased flash (all 0xFF) and all zero: no magic -> defaults
  Settings s;
  memset(img, 0xFF, sizeof(img)); CHECK(!settingsDecode(img, s)); CHECK(settingsInRange(s));
  memset(img, 0x00, sizeof(img)); CHECK(!settingsDecode(img, s)); CHECK(settingsInRange(s));
  CHECK(s.totalPixels == DEFAULT_PIXELS && s.mode == MODE_OFF);
}

TEST(mode_helpers) {
  CHECK(modeIsAudio(MODE_COLOR_ORGAN) && modeIsAudio(MODE_RANDOM_COLOR_ORGAN));
  CHECK(!modeIsAudio(MODE_OFF) && !modeIsAudio(MODE_CYCLER) && !modeIsAudio(200));
  Mode m = MODE_OFF;
  for (int i = 0; i < MODE_COUNT; ++i) { CHECK(m < MODE_COUNT); m = modeNext(m); }
  CHECK(m == MODE_OFF);
  CHECK(modeNext(250) == MODE_OFF);
}

// ============================================================================ DSP
struct Analyzer {
  dsp::Tables tables;
  dsp::DcBlocker dc;
  dsp::BandState bands;
  float re[dsp::N_SAMPLES], im[dsp::N_SAMPLES];
  int32_t raw[dsp::N_SAMPLES];
  ArduinoFFT<float> fft;
  double phase = 0;
  Analyzer() : fft(re, im, dsp::N_SAMPLES, (float)dsp::SAMPLE_RATE) {
    dsp::initTables(tables);
    bands.reset();
  }
  // amplitude is a fraction of full scale (24-bit)
  void fillSine(float freq, float amplitude, float dcOffset = 0.0f) {
    for (int i = 0; i < dsp::N_SAMPLES; ++i) {
      double v = dcOffset + amplitude * sin(phase);
      phase += 2.0 * M_PI * freq / dsp::SAMPLE_RATE;
      if (v > 0.999) v = 0.999;
      if (v < -0.999) v = -0.999;
      int32_t s24 = (int32_t)(v * 8388607.0);
      raw[i] = (int32_t)((uint32_t)s24 << 8);
    }
  }
  void frame(int samples, float energy[4], float scaled[4]) {
    dsp::prepareFrame(raw, samples, dc, tables, re, im);
    fft.compute(FFTDirection::Forward);
    dsp::magnitudes(re, im);
    dsp::bandEnergies(re, tables, energy);
    dsp::updateBandLevels(bands, energy);
    dsp::applyAutoGain(bands, scaled);
  }
};

TEST(dsp_tables_are_sane) {
  dsp::Tables t;
  dsp::initTables(t);
  CHECK(fabsf(t.hann[0]) < 1e-6f && fabsf(t.hann[dsp::N_SAMPLES - 1]) < 1e-5f);
  CHECK(fabsf(t.hann[dsp::N_SAMPLES / 2] - 1.0f) < 1e-3f);
  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    CHECK(t.weightSum[b] > 0.0f);          // every band has at least one FFT bin
    CHECK(t.weight[b][0] == 0.0f);         // DC never contributes
    for (int k = 0; k < dsp::N_BINS; ++k) CHECK(t.weight[b][k] >= 0.0f && t.weight[b][k] <= 1.0f);
  }
}

TEST(dsp_tone_lands_in_the_right_band) {
  const float freqs[4] = {80.0f, 300.0f, 1000.0f, 3500.0f};
  for (int b = 0; b < 4; ++b) {
    Analyzer a;
    float e[4], s[4];
    for (int f = 0; f < 20; ++f) { a.fillSine(freqs[b], 0.25f); a.frame(dsp::N_SAMPLES, e, s); }
    int best = 0;
    for (int i = 1; i < 4; ++i) if (e[i] > e[best]) best = i;
    CHECK(best == b);
  }
}

TEST(dsp_dc_offset_is_removed) {
  Analyzer a;
  float e[4], s[4];
  for (int f = 0; f < 400; ++f) { a.fillSine(1000.0f, 0.0f, 0.5f); a.frame(dsp::N_SAMPLES, e, s); }
  for (int b = 0; b < 4; ++b) CHECK(e[b] < 1e-3f);    // a pure DC input is silence
}

TEST(dsp_silence_goes_dark_and_beat_lights_up) {
  Analyzer a;
  float e[4], s[4];
  for (int f = 0; f < 600; ++f) { memset(a.raw, 0, sizeof(a.raw)); a.frame(dsp::N_SAMPLES, e, s); }
  for (int b = 0; b < 4; ++b) CHECK(s[b] < 0.01f);
  // quiet bed with a loud bass hit: bass band must respond strongly
  float peak = 0;
  for (int f = 0; f < 600; ++f) {
    bool hit = (f % 30) < 3;
    a.fillSine(80.0f, hit ? 0.5f : 0.01f);
    a.frame(dsp::N_SAMPLES, e, s);
    if (f > 300 && s[0] > peak) peak = s[0];
  }
  CHECK(peak > 0.5f);
}

TEST(dsp_outputs_always_in_range_under_random_audio) {
  Analyzer a;
  std::mt19937 rng(7);
  float e[4], s[4];
  for (int f = 0; f < 20000; ++f) {
    // random loudness per frame from silence to hard clipping, random short reads
    float amp = (rng() % 4 == 0) ? 0.0f : (float)(rng() % 1000) / 500.0f;
    for (int i = 0; i < dsp::N_SAMPLES; ++i) {
      float v = amp * ((float)(rng() & 0xFFFF) / 32768.0f - 1.0f);
      if (v > 1) v = 1;
      if (v < -1) v = -1;
      a.raw[i] = (int32_t)((uint32_t)(int32_t)(v * 8388607.0f) << 8);
    }
    int samples = (rng() % 50 == 0) ? (int)(rng() % 300) - 20 : dsp::N_SAMPLES;   // includes <0 and >N
    a.frame(samples, e, s);
    for (int b = 0; b < 4; ++b) {
      CHECK(std::isfinite(e[b]) && e[b] >= 0.0f);
      CHECK(std::isfinite(s[b]) && s[b] >= 0.0f && s[b] <= 1.0f);
      CHECK(a.bands.histIndex[b] < dsp::HISTORY_LEN && a.bands.histCount[b] <= dsp::HISTORY_LEN);
    }
    CHECK(std::isfinite(a.bands.levelMeanEMA));
  }
}

TEST(dsp_recovers_from_poisoned_state) {
  // If RAM is ever corrupted (or a future bug injects a NaN) the analyser must
  // heal on its own instead of going dark until the next power cycle.
  Analyzer a;
  float e[4], s[4];
  for (int f = 0; f < 200; ++f) { a.fillSine(300.0f, 0.2f); a.frame(dsp::N_SAMPLES, e, s); }
  a.dc.prevX = NAN; a.dc.prevY = INFINITY;
  a.bands.levelMeanEMA = NAN;
  for (int b = 0; b < 4; ++b) { a.bands.level[b] = NAN; a.bands.histIndex[b] = 60000; }
  for (int f = 0; f < 400; ++f) {
    bool hit = (f % 20) < 2;
    a.fillSine(300.0f, hit ? 0.5f : 0.02f);
    a.frame(dsp::N_SAMPLES, e, s);
    for (int b = 0; b < 4; ++b) CHECK(std::isfinite(s[b]) && s[b] >= 0.0f && s[b] <= 1.0f);
  }
  CHECK(std::isfinite(a.bands.levelMeanEMA) && std::isfinite(a.dc.prevY));
  float nanE[4] = {NAN, INFINITY, -1.0f, 1e30f};
  dsp::updateBandLevels(a.bands, nanE);
  dsp::applyAutoGain(a.bands, s);
  for (int b = 0; b < 4; ++b) CHECK(std::isfinite(s[b]) && s[b] >= 0.0f && s[b] <= 1.0f);
}

TEST(dsp_long_run_stability) {
  // ~3 hours of simulated audio (700k frames). State must stay bounded and the
  // display must still react at the end exactly as it did at the start.
  Analyzer a;
  float e[4], s[4];
  float earlyPeak = 0, latePeak = 0;
  const int frames = 700000;
  for (int f = 0; f < frames; ++f) {
    bool hit = (f % 31) < 3;
    a.fillSine(80.0f, hit ? 0.4f : 0.02f);
    a.frame(dsp::N_SAMPLES, e, s);
    if (f > 500 && f < 5000 && s[0] > earlyPeak) earlyPeak = s[0];
    if (f > frames - 5000 && s[0] > latePeak) latePeak = s[0];
  }
  CHECK(earlyPeak > 0.5f);
  CHECK(fabsf(earlyPeak - latePeak) < 0.05f);
  CHECK(std::isfinite(a.dc.prevX) && std::isfinite(a.dc.prevY) && fabsf(a.dc.prevY) < 4.0f);
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  for (auto &t : tests()) {
    g_test = t.name;
    int before = g_failures;
    clock_t t0 = clock();
    t.fn();
    double secs = (double)(clock() - t0) / CLOCKS_PER_SEC;
    printf("%s %-52s %6.1fs\n", (g_failures == before) ? "ok  " : "FAIL", t.name, secs);
  }
  printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures ? 1 : 0;
}
