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
#include "../../bandtune.h"
#include "../../roofline.h"
#include "../../pixelstream.h"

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
  a.bandColor[3][1] = 42;
  a.organBandMode = BANDS_FIXED;
  a.organLayoutRandom = 1;
  a.roofOverlay = roofline::OV_SNOWFALL; a.roofColor[4][1] = 33; a.roofShowMask = 0x2A5; a.roofShowDwellS = 77;
  a.roofCopies = 7;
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
  CHECK(img[SO_ORGAN_BANDS] == BANDS_FIXED);
  CHECK(img[SO_ORGAN_LAYOUT] == 1);
  CHECK(img[SO_ROOF_COPIES] == 7);
  CHECK(img[SO_ROOF + 4] == roofline::OV_SNOWFALL && img[SO_ROOF + 11 + 13] == 33 && img[SO_ROOF_SHOW] == 77);
  // an image written by 2.0.x never touched byte 64: whatever is there (0x00
  // on a fresh blob, 0xFF on erased flash) must come up as the new default
  img[SO_ORGAN_BANDS] = 0xFF; CHECK(settingsDecode(img, b)); CHECK(b.organBandMode == BANDS_ADAPTIVE);
  img[SO_ORGAN_BANDS] = 0x00; CHECK(settingsDecode(img, b)); CHECK(b.organBandMode == BANDS_ADAPTIVE);
  // likewise byte 95, which 2.2 and older never wrote: one copy
  img[SO_ROOF_COPIES] = 0xFF; CHECK(settingsDecode(img, b)); CHECK(b.roofCopies == 1);
  img[SO_ROOF_COPIES] = 0x00; CHECK(settingsDecode(img, b)); CHECK(b.roofCopies == 1);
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
  CHECK(img[56] == 25 && img[57] == 4);                 // legacy chase bytes are left alone
  CHECK(s.totalPixels == 120);
  CHECK(s.organBandMode == BANDS_ADAPTIVE);
  CHECK(s.roofSource == roofline::SRC_BLOCKS && s.roofShowMask == 0x3FFF && s.roofShowDwellS == 30);   // v2.2 defaults
  CHECK(s.roofCopies == 1);
}

static bool settingsInRange(const Settings &s) {
  return s.mode < MODE_COUNT && s.colorOrder <= 1 && s.totalPixels >= 1 && s.totalPixels <= MAX_PIXELS &&
         s.organPixelsPerChannel >= 1 && s.organPixelsPerChannel <= ORGAN_MAX_PPC && s.organRepeats >= 1 && s.organRepeats <= ORGAN_MAX_REPEATS &&
         s.organColorMode <= 1 && s.organVisualMode <= 1 && s.organMotionMode <= 1 && s.organBandMode <= 1 &&
         s.cyclerSpeed >= 25 && s.cyclerSpeed <= 150 && s.cyclerPixels >= 1 && s.cyclerPixels <= MAX_PIXELS &&
         s.cyclerStyle <= 4 && s.cyclerDensity >= 10 && s.cyclerDensity <= 200 &&
         (s.cyclerDirection == 1 || s.cyclerDirection == -1) &&
         s.gradientNumColors >= 2 && s.gradientNumColors <= 5 && s.gradientPixelsPerSegment <= 20 &&
         s.gradientBlendMode <= 1 && s.singlePixels >= 1 && s.singlePixels <= MAX_PIXELS &&
         modeExists(s.mode) && s.organLayoutRandom <= 1 &&
         s.roofSource < roofline::SRC_COUNT && s.roofColorMotion < roofline::CM_COUNT && s.roofBrightMotion < roofline::BM_COUNT &&
         s.roofDirection < roofline::DIR_COUNT && s.roofOverlay < roofline::OV_COUNT &&
         s.roofNumColors >= 1 && s.roofNumColors <= roofline::MAX_COLORS && s.roofDots >= 1 && s.roofDots <= 90 &&
         s.roofGap <= 20 && s.roofSpacing >= 1 && s.roofSpacing <= 12 && s.roofSpeed >= 1 && s.roofSpeed <= 100 &&
         s.roofCopies >= 1 && s.roofCopies <= roofline::MAX_COPIES &&
         s.roofAmount <= 100 && s.roofShowDwellS >= 5 && s.roofShowDwellS <= 240 &&
         s.roofShowMask != 0 && s.roofShowMask < (1u << roofline::SCENE_COUNT);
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

// ============================================================================ roofline
struct RoofFrame {
  uint8_t px[MAX_PIXELS][3];
  int n = 0, writes = 0, bad = 0;
  void clear(int count) { n = count; writes = 0; bad = 0; memset(px, 0, sizeof(px)); }
  void set(int i, uint8_t r, uint8_t g, uint8_t b) {
    ++writes;
    if (i < 0 || i >= n) { ++bad; return; }
    px[i][0] = r; px[i][1] = g; px[i][2] = b;
  }
  bool lit(int i) const { return px[i][0] | px[i][1] | px[i][2]; }
  int litCount() const { int c = 0; for (int i = 0; i < n; ++i) if (lit(i)) ++c; return c; }
};
static RoofFrame g_frame;
static void roofDefaults(roofline::Config &c, int n) {
  Settings s;
  settingsDefaults(s);
  s.totalPixels = (uint16_t)n;
  settingsRoofConfig(s, c);
  c.brightness = 255;
  c.overlay = roofline::OV_NONE;
}
static void roofStep(roofline::State &st, const roofline::Config &c, uint32_t dt) {
  roofline::Config cc = c;
  roofline::sanitize(cc);
  g_frame.clear(cc.totalPixels);
  roofline::step(st, c, dt, [](int i, uint8_t r, uint8_t g, uint8_t b) { g_frame.set(i, r, g, b); });
}

TEST(roofline_every_combination_writes_every_pixel_once) {
  // Every source x colour motion x brightness motion x direction x overlay at
  // several strip lengths: exactly one write per pixel, all in range, under
  // the sanitizers. Also with hostile values and a huge frame interval.
  static roofline::State st;
  st.reset(7);
  const int lengths[5] = {1, 2, 7, 64, 500};
  for (int L = 0; L < 5; ++L) {
    for (int src = 0; src < roofline::SRC_COUNT; ++src)
    for (int cm = 0; cm < roofline::CM_COUNT; ++cm)
    for (int bm = 0; bm < roofline::BM_COUNT; ++bm)
    for (int dir = 0; dir < roofline::DIR_COUNT; ++dir)
    for (int ov = 0; ov < roofline::OV_COUNT; ++ov) {
      roofline::Config c;
      roofDefaults(c, lengths[L]);
      c.source = (uint8_t)src; c.colorMotion = (uint8_t)cm; c.brightMotion = (uint8_t)bm;
      c.direction = (uint8_t)dir; c.overlay = (uint8_t)ov;
      c.numColors = (uint8_t)(1 + (src + cm) % 5); c.dots = (uint8_t)(1 + bm * 7); c.gap = (uint8_t)(dir * 3);
      c.spacing = (uint8_t)(1 + ov); c.speed = (uint8_t)(1 + src * 19); c.amount = (uint8_t)(ov * 16);
      c.copies = (uint8_t)(1 + (src * 5 + cm * 3 + dir) % roofline::MAX_COPIES);
      st.resetAnimation();
      for (int f = 0; f < 3; ++f) {
        roofStep(st, c, (f == 2) ? 100000u : 20u);
        CHECK(g_frame.bad == 0 && g_frame.writes == lengths[L]);
      }
    }
  }
  // garbage config: sanitised, still one write per pixel
  roofline::Config c;
  memset(&c, 0xFF, sizeof(c));
  roofStep(st, c, 0);
  CHECK(g_frame.bad == 0 && g_frame.writes == MAX_PIXELS);
  memset(&c, 0, sizeof(c));
  roofStep(st, c, 20);
  CHECK(g_frame.bad == 0 && g_frame.writes == 1);
}

TEST(roofline_blocks_gap_spacing_and_slide_are_exact) {
  static roofline::State st;
  st.reset(1);
  roofline::Config c;
  roofDefaults(c, 24);
  c.source = roofline::SRC_BLOCKS; c.numColors = 2; c.dots = 3; c.gap = 1;    // red red red . green green green .
  memcpy(c.color[0], "\xff\x00\x00", 3); memcpy(c.color[1], "\x00\xff\x00", 3);
  roofStep(st, c, 20);
  for (int i = 0; i < 24; ++i) {
    int u = i % 8;
    if (u < 3) CHECK(g_frame.px[i][0] == 255 && g_frame.px[i][1] == 0);
    else if (u == 3 || u == 7) CHECK(!g_frame.lit(i));
    else CHECK(g_frame.px[i][1] == 255 && g_frame.px[i][0] == 0);
  }
  // spacing 3: only every third pixel may be lit
  c.spacing = 3;
  roofStep(st, c, 20);
  for (int i = 0; i < 24; ++i) if (i % 3) CHECK(!g_frame.lit(i));
  CHECK(g_frame.lit(0) && g_frame.lit(6));
  c.spacing = 1;
  // slide: after one pixel-period the pattern has moved one pixel (forward = toward lower index)
  c.colorMotion = roofline::CM_SLIDE; c.speed = 50;    // 40 ms per pixel
  st.resetAnimation();
  roofStep(st, c, 1);
  uint8_t before[24][3]; memcpy(before, g_frame.px, sizeof(before));
  roofStep(st, c, 40);
  for (int i = 0; i < 23; ++i) CHECK(memcmp(g_frame.px[i], before[i + 1], 3) == 0);
  // backward direction mirrors the forward frame exactly (pattern length divides the strip)
  c.colorMotion = roofline::CM_FIXED;
  c.direction = roofline::DIR_FORWARD; roofStep(st, c, 20);
  memcpy(before, g_frame.px, sizeof(before));
  c.direction = roofline::DIR_BACKWARD; roofStep(st, c, 20);
  for (int i = 0; i < 24; ++i) CHECK(memcmp(g_frame.px[i], before[23 - i], 3) == 0);
  // global brightness scales everything
  c.direction = roofline::DIR_FORWARD; c.brightness = 128; roofStep(st, c, 20);
  CHECK(g_frame.px[0][0] == 128);
}

TEST(roofline_colour_step_and_single) {
  static roofline::State st;
  st.reset(1);
  roofline::Config c;
  roofDefaults(c, 10);
  c.source = roofline::SRC_SINGLE; c.numColors = 3; c.colorMotion = roofline::CM_STEP; c.speed = 50;   // 1000 ms per step
  memcpy(c.color[0], "\xff\x00\x00", 3); memcpy(c.color[1], "\x00\xff\x00", 3); memcpy(c.color[2], "\x00\x00\xff", 3);
  roofStep(st, c, 20);
  CHECK(g_frame.px[0][0] == 255 && g_frame.px[9][0] == 255);
  for (int f = 0; f < 50; ++f) roofStep(st, c, 20);          // 1000 ms more
  CHECK(g_frame.px[0][1] == 255 && g_frame.px[0][0] == 0);
  for (int f = 0; f < 100; ++f) roofStep(st, c, 20);         // 2000 ms: blue then back to red
  CHECK(g_frame.px[0][0] == 255);
}

TEST(roofline_comet_travels_and_paint_fills) {
  static roofline::State st;
  st.reset(3);
  roofline::Config c;
  roofDefaults(c, 100);
  c.source = roofline::SRC_SINGLE; c.brightMotion = roofline::BM_COMET; c.speed = 50;   // 4 s per pass
  st.resetAnimation();
  int firstLit = -1, lastSeen = -1;
  bool everyPixelLitOnce = true;
  static bool seen[100]; memset(seen, 0, sizeof(seen));
  for (int f = 0; f < 200; ++f) {                            // one full pass
    roofStep(st, c, 20);
    int lo = -1, hi = -1;
    for (int i = 0; i < 100; ++i) if (g_frame.lit(i)) { if (lo < 0) lo = i; hi = i; seen[i] = true; }
    if (lo >= 0) { if (firstLit < 0) firstLit = hi; CHECK(hi >= lastSeen - 1); lastSeen = hi; CHECK(hi - lo < 13); }
  }
  for (int i = 0; i < 100; ++i) if (!seen[i]) everyPixelLitOnce = false;
  CHECK(everyPixelLitOnce);
  // middle-out: symmetric about the centre
  c.direction = roofline::DIR_MIDDLE_OUT;
  st.resetAnimation();
  for (int f = 0; f < 30; ++f) roofStep(st, c, 20);
  for (int i = 0; i < 50; ++i) CHECK(g_frame.lit(i) == g_frame.lit(99 - i));
  // paint: the lit region grows from the start, then clears
  c.direction = roofline::DIR_FORWARD; c.brightMotion = roofline::BM_PAINT;   // 6 s per cycle
  st.resetAnimation();
  int prev = 0;
  for (int f = 0; f < 150; ++f) { roofStep(st, c, 20); int k = g_frame.litCount(); CHECK(k >= prev); prev = k; }
  CHECK(prev >= 99);
  roofStep(st, c, 20); prev = g_frame.litCount();          // the first frame of the clearing half
  for (int f = 0; f < 149; ++f) { roofStep(st, c, 20); int k = g_frame.litCount(); CHECK(k <= prev); prev = k; }
  CHECK(prev <= 1);
  // stacker ends up full, then clears
  c.brightMotion = roofline::BM_STACKER; c.dots = 10; c.speed = 100;
  st.resetAnimation();
  int maxLit = 0;
  for (int f = 0; f < 3000; ++f) { roofStep(st, c, 20); int k = g_frame.litCount(); if (k > maxLit) maxLit = k; }
  CHECK(maxLit == 100);
}

TEST(roofline_copies_run_evenly_spaced) {
  static roofline::State st;
  st.reset(11);
  roofline::Config c;
  roofDefaults(c, 200);
  c.source = roofline::SRC_SINGLE; c.speed = 50; c.dots = 5; c.gap = 0;
  c.copies = 4;                                             // 4 segments of 50
  // comet: 4 identical comets 50 apart, moving at the single comet's 50 px/s
  c.brightMotion = roofline::BM_COMET;
  st.resetAnimation();
  int head0 = -1;
  for (int f = 0; f < 120; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < 200; ++i) CHECK(g_frame.lit(i) == g_frame.lit((i + 50) % 200));
    for (int i = 0; i < 200; ++i) CHECK(g_frame.px[i][0] == g_frame.px[(i + 50) % 200][0]);
    int k = g_frame.litCount();
    CHECK(k % 4 == 0 && k >= 4 * 20 && k <= 4 * 25);        // tail 200/8 = 25 each (its dimmest bulbs round to dark)
    if (f == 9) { for (int i = 0; i < 50; ++i) if (g_frame.px[i][0] == 255) head0 = i; }
    if (f == 29) { int h = -1; for (int i = 0; i < 50; ++i) if (g_frame.px[i][0] == 255) h = i; CHECK(head0 >= 0 && h == head0 + 20); }
  }
  // paint: every segment fills together, in a quarter of the single-copy time
  c.brightMotion = roofline::BM_PAINT;                      // 6 s * 50/200 = 1.5 s per cycle
  st.resetAnimation();
  int prev = 0;
  for (int f = 0; f < 37; ++f) {
    roofStep(st, c, 20);
    int k = g_frame.litCount(); CHECK(k >= prev && k % 4 == 0); prev = k;
    for (int i = 0; i < 150; ++i) CHECK(g_frame.lit(i) == g_frame.lit(i + 50));
  }
  CHECK(prev >= 4 * 48);
  // stacker: four stacks grow at the segment ends and fill the string
  c.brightMotion = roofline::BM_STACKER; c.dots = 10; c.speed = 100;
  st.resetAnimation();
  int maxLit = 0;
  for (int f = 0; f < 400; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < 150; ++i) CHECK(g_frame.lit(i) == g_frame.lit(i + 50));
    int k = g_frame.litCount(); if (k > maxLit) maxLit = k;
  }
  CHECK(maxLit == 200);                                     // the single copy needs ~3000 frames for 100 px
  // sequential: 40 blocks of 5, every 10th lit, stepping together
  c.brightMotion = roofline::BM_SEQUENTIAL; c.dots = 5; c.speed = 50;
  st.resetAnimation();
  bool seenUnit[10] = {false};
  for (int f = 0; f < 40; ++f) {                            // 3 s * 10/40 = 750 ms per cycle
    roofStep(st, c, 20);
    int bright = 0, active = -1;
    for (int i = 0; i < 200; ++i) if (g_frame.px[i][0] == 255) { ++bright; if (active < 0) active = i / 5; }
    CHECK(bright == 4 * 5 && active >= 0 && active < 10);
    for (int i = 0; i < 150; ++i) CHECK(g_frame.px[i][0] == g_frame.px[i + 50][0]);
    seenUnit[active] = true;
  }
  for (int k = 0; k < 10; ++k) CHECK(seenUnit[k]);
  // a length the copies do not divide: the short segment is the first one,
  // so every stack still completes; more copies than pixels is clamped
  roofDefaults(c, 103);
  c.source = roofline::SRC_SINGLE; c.brightMotion = roofline::BM_STACKER; c.dots = 4; c.speed = 100; c.copies = 4;   // seg 26, pad 1
  st.resetAnimation();
  maxLit = 0;
  for (int f = 0; f < 400; ++f) { roofStep(st, c, 20); int k = g_frame.litCount(); if (k > maxLit) maxLit = k; }
  CHECK(maxLit == 103);
  roofDefaults(c, 3);
  c.brightMotion = roofline::BM_COMET; c.copies = 16;
  for (int f = 0; f < 50; ++f) { roofStep(st, c, 20); CHECK(g_frame.bad == 0 && g_frame.writes == 3 && g_frame.litCount() == 3); }
}

// Which palette colour a bulb shows with a pure red/green/blue palette:
// 0..2, -1 dark, 3 white/mixed.
static int roofIdent(int i) {
  const uint8_t *q = g_frame.px[i];
  const int lit = (q[0] ? 1 : 0) + (q[1] ? 1 : 0) + (q[2] ? 1 : 0);
  if (lit == 0) return -1;
  if (lit > 1) return 3;
  return q[0] ? 0 : (q[1] ? 1 : 2);
}
static uint8_t roofLevel(int i) {
  const uint8_t *q = g_frame.px[i];
  return (uint8_t)(q[0] | q[1] | q[2]);
}

TEST(roofline_colour_step_follows_the_brightness_motion) {
  // Colour motion "step" with a cyclic brightness motion: a bulb never changes
  // colour while it is lit, except where the motion itself hides the change.
  static roofline::State st;
  st.reset(13);
  roofline::Config c;
  static int prev[200];
  const int N = 200;
  auto setup = [&](uint8_t bm, uint8_t copies) {
    roofDefaults(c, N);
    c.source = roofline::SRC_SINGLE; c.colorMotion = roofline::CM_STEP; c.brightMotion = bm;
    c.numColors = 3; c.speed = 50; c.dots = 5; c.gap = 0; c.copies = copies;
    memcpy(c.color[0], "\xFF\x00\x00", 3); memcpy(c.color[1], "\x00\xFF\x00", 3); memcpy(c.color[2], "\x00\x00\xFF", 3);
    st.resetAnimation();
    for (int i = 0; i < N; ++i) prev[i] = -1;
  };
  // comet, paint, firework (one copy and four): no change while lit, yet the colours do rotate
  const uint8_t dark[3] = { roofline::BM_COMET, roofline::BM_PAINT, roofline::BM_FIREWORK };
  for (int m = 0; m < 3; ++m) for (int copies = 1; copies <= 4; copies += 3) {
    setup(dark[m], (uint8_t)copies);
    bool seen[3] = {false, false, false};
    for (int f = 0; f < 1500; ++f) {                         // 30 s
      roofStep(st, c, 20);
      for (int i = 0; i < N; ++i) {
        const int id = roofIdent(i);
        if (id >= 0 && id < 3) seen[id] = true;
        if (id >= 0 && id < 3 && prev[i] >= 0 && prev[i] < 3) CHECK(id == prev[i]);
        prev[i] = id;
      }
    }
    CHECK(seen[0] && seen[1] && seen[2]);
  }
  // four comets: each has one colour along its whole length, neighbours differ, and it keeps it as it travels
  setup(roofline::BM_COMET, 4);
  for (int f = 0; f < 600; ++f) {
    roofStep(st, c, 20);
    int runs = 0, distinct = 0; bool has[3] = {false, false, false};
    for (int i = 0; i < N; ++i) {
      const int id = roofIdent(i);
      if (id < 0) continue;
      if (i > 0 && roofIdent(i - 1) >= 0) CHECK(id == roofIdent(i - 1));   // tails are 25 of 50: runs are separated by dark
      else ++runs;
      has[id] = true;
    }
    for (int k = 0; k < 3; ++k) if (has[k]) ++distinct;
    CHECK(runs >= 4 && runs <= 5 && distinct == 3);
  }
  // stacker: blocks keep the colour they flew in with; nothing changes while lit until the full stack clears
  setup(roofline::BM_STACKER, 4);
  c.speed = 100;
  int prevLit = 0; bool mixedStack = false;
  for (int f = 0; f < 1200; ++f) {
    roofStep(st, c, 20);
    const int litNow = g_frame.litCount();
    const bool cleared = litNow < prevLit - 20;
    for (int i = 0; i < N; ++i) {
      const int id = roofIdent(i);
      // (the first bulbs of a copy are where the next block appears right behind the one that just left)
      if (!cleared && i % 50 >= 10 && id >= 0 && prev[i] >= 0) CHECK(id == prev[i]);
      prev[i] = id;
    }
    if (roofIdent(199) >= 0 && roofIdent(194) >= 0 && roofIdent(199) != roofIdent(194)) mixedStack = true;
    prevLit = litNow;
  }
  CHECK(mixedStack);
  // sequential: a bulb changes colour only as the bright block arrives on it
  setup(roofline::BM_SEQUENTIAL, 4);
  int changes = 0;
  for (int f = 0; f < 600; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < N; ++i) {
      const int id = roofIdent(i);
      CHECK(id >= 0 && id < 3);
      if (prev[i] >= 0 && id != prev[i]) { ++changes; CHECK(roofLevel(i) == 255); }
      prev[i] = id;
    }
  }
  CHECK(changes > 100);
  // breathe: at the dimmest point; pulse: on the flash
  setup(roofline::BM_BREATHE, 1);
  changes = 0;
  for (int f = 0; f < 1500; ++f) {
    roofStep(st, c, 20);
    const int id = roofIdent(0);
    if (prev[0] >= 0 && id != prev[0]) { ++changes; CHECK(roofLevel(0) <= 42); }
    for (int i = 1; i < N; ++i) CHECK(roofIdent(i) == id);
    prev[0] = id;
  }
  CHECK(changes >= 6);
  setup(roofline::BM_PULSE, 1);
  changes = 0;
  for (int f = 0; f < 500; ++f) {
    roofStep(st, c, 20);
    const int id = roofIdent(0);
    if (prev[0] >= 0 && id != prev[0]) { ++changes; CHECK(roofLevel(0) == 255); }
    prev[0] = id;
  }
  CHECK(changes >= 8);
  // steady keeps its own clock (covered by roofline_colour_step_and_single)
  CHECK(!roofline::stepSynced(roofline::BM_STEADY));
  // wave: every bulb changes in its own trough, and neighbouring crests differ
  setup(roofline::BM_WAVE, 1);
  changes = 0;
  int darkSeen = 0;
  for (int f = 0; f < 500; ++f) {
    roofStep(st, c, 20);
    bool has[3] = {false, false, false};
    for (int i = 0; i < N; ++i) {
      const int id = roofIdent(i);
      CHECK(id < 3);
      if (id < 0) { ++darkSeen; continue; }                  // the trough is black; prev keeps the last colour shown
      has[id] = true;
      if (prev[i] >= 0 && id != prev[i]) { ++changes; CHECK(roofLevel(i) <= 4); }
      if (i > 0 && roofIdent(i - 1) >= 0 && id != roofIdent(i - 1)) CHECK(roofLevel(i) <= 4 && roofLevel(i - 1) <= 4);
      prev[i] = id;
    }
    CHECK(has[0] && has[1] && has[2]);
  }
  CHECK(changes > 1000 && darkSeen > 1000);
  // without stepping colours the wave keeps its dim floor
  c.colorMotion = roofline::CM_FIXED;
  for (int f = 0; f < 100; ++f) { roofStep(st, c, 20); CHECK(g_frame.litCount() == N); }
  CHECK(roofline::LAP_MOD % 1 == 0 && roofline::LAP_MOD % 2 == 0 && roofline::LAP_MOD % 3 == 0 &&
        roofline::LAP_MOD % 4 == 0 && roofline::LAP_MOD % 5 == 0);
}

TEST(roofline_reshuffle_follows_the_brightness_motion) {
  // Scattered + reshuffle: a bulb never changes colour while lit (except on
  // the pulse flash / under sequential's bright block), and it does come back
  // a different colour every time the motion has covered it.
  static roofline::State st;
  st.reset(17);
  roofline::Config c;
  const int N = 200;
  static int prev[200], last[200];
  auto setup = [&](uint8_t bm) {
    roofDefaults(c, N);
    c.source = roofline::SRC_SCATTERED; c.colorMotion = roofline::CM_RESHUFFLE; c.brightMotion = bm;
    c.numColors = 3; c.speed = 50; c.dots = 5; c.gap = 0; c.copies = 4;
    memcpy(c.color[0], "\xFF\x00\x00", 3); memcpy(c.color[1], "\x00\xFF\x00", 3); memcpy(c.color[2], "\x00\x00\xFF", 3);
    st.resetAnimation();
    for (int i = 0; i < N; ++i) { prev[i] = -1; last[i] = -1; }
  };
  const uint8_t dark[5] = { roofline::BM_WAVE, roofline::BM_COMET, roofline::BM_PAINT, roofline::BM_FIREWORK, roofline::BM_BREATHE };
  const int minChanges[5] = { N * 8, N * 4, N * 2, N, N };          // in 10 s: wave 1 s, comet 1 s, paint 1.5 s, firework 5 s, breathe 4 s
  for (int m = 0; m < 5; ++m) {
    setup(dark[m]);
    int changes = 0, returns = 0;
    for (int f = 0; f < 500; ++f) {
      roofStep(st, c, 20);
      for (int i = 0; i < N; ++i) {
        const int id = roofIdent(i);
        CHECK(id <= 3);
        if (id >= 0 && id < 3) {
          if (prev[i] >= 0 && prev[i] < 3) CHECK(id == prev[i]);          // lit in both frames: same colour
          else if (last[i] >= 0) { ++returns; if (id != last[i]) ++changes; }
          last[i] = id;
        }
        prev[i] = id;
      }
    }
    CHECK(changes >= minChanges[m]);
    CHECK(changes == returns);                                      // every time it comes back: a different colour
  }
  // pulse: on the flash; sequential: under the bright block; both for every bulb
  const uint8_t lit[2] = { roofline::BM_PULSE, roofline::BM_SEQUENTIAL };
  for (int m = 0; m < 2; ++m) {
    setup(lit[m]);
    int changes = 0;
    for (int f = 0; f < 500; ++f) {
      roofStep(st, c, 20);
      for (int i = 0; i < N; ++i) {
        const int id = roofIdent(i);
        CHECK(id >= 0 && id < 3);
        if (prev[i] >= 0 && id != prev[i]) { ++changes; CHECK(roofLevel(i) == 255); }
        prev[i] = id;
      }
    }
    CHECK(changes >= N * 8);
  }
  // steady keeps reshuffle's own clock (whole string per 4 s), always to a different colour
  setup(roofline::BM_STEADY);
  int changes = 0;
  for (int f = 0; f < 500; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < N; ++i) { const int id = roofIdent(i); if (prev[i] >= 0 && id != prev[i]) ++changes; prev[i] = id; }
  }
  CHECK(changes >= N * 2 && changes <= N * 3);
  // steady + sparkle: a bulb changes only under its own white flash (two flashes
  // back to back can land on the old colour again, so not every flash shows a change)
  setup(roofline::BM_STEADY);
  c.overlay = roofline::OV_SPARKLE; c.amount = 30;
  static bool flashed[200];
  for (int i = 0; i < N; ++i) flashed[i] = false;
  changes = 0;
  int flashes = 0;
  for (int f = 0; f < 1000; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < N; ++i) {
      const uint8_t *q = g_frame.px[i];
      if (q[0] == 255 && q[1] == 255 && q[2] == 255) { if (!flashed[i]) ++flashes; flashed[i] = true; continue; }
      const int id = roofIdent(i);
      if (id < 0 || id >= 3) continue;                       // still fading back from white
      if (last[i] >= 0 && id != last[i]) { ++changes; CHECK(flashed[i]); }
      flashed[i] = false; last[i] = id;
    }
  }
  CHECK(changes > N * 3 && changes <= flashes);
  c.overlay = roofline::OV_NONE;
  // one colour: nothing to re-roll, nothing breaks
  c.numColors = 1; c.brightMotion = roofline::BM_WAVE;
  for (int f = 0; f < 50; ++f) { roofStep(st, c, 20); CHECK(g_frame.bad == 0 && g_frame.writes == N); }
}

TEST(roofline_overlays_stay_within_bounds) {
  static roofline::State st;
  st.reset(5);
  roofline::Config c;
  roofDefaults(c, 200);
  c.source = roofline::SRC_SINGLE; memcpy(c.color[0], "\x80\x40\x20", 3);
  // twinkle: never brighter than the colour, never darker than ~25 %
  c.overlay = roofline::OV_TWINKLE; c.amount = 100;
  for (int f = 0; f < 400; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < 200; ++i) { CHECK(g_frame.px[i][0] <= 128 && g_frame.px[i][0] >= 31); }
  }
  // sparkle with amount 0 never flashes once the start-up flashes have decayed
  c.overlay = roofline::OV_SPARKLE; c.amount = 0;
  for (int f = 0; f < 50; ++f) roofStep(st, c, 20);
  for (int i = 0; i < 200; ++i) CHECK(g_frame.px[i][0] == 128 && g_frame.px[i][2] == 32);
  // sparkle with amount 100: flashes appear (white-ish) and nothing is ever dimmer than the base
  c.amount = 100;
  int flashes = 0;
  for (int f = 0; f < 100; ++f) {
    roofStep(st, c, 20);
    for (int i = 0; i < 200; ++i) { CHECK(g_frame.px[i][0] >= 128); if (g_frame.px[i][2] > 32) ++flashes; }
  }
  CHECK(flashes > 100);
  // snowfall: at most a few white pixels, moving
  c.overlay = roofline::OV_SNOWFALL; c.amount = 0;    // one flake
  for (int f = 0; f < 10; ++f) roofStep(st, c, 20);
  int whites = 0;
  for (int i = 0; i < 200; ++i) if (g_frame.px[i][2] == 255) ++whites;
  CHECK(whites == 1);
}

TEST(roofline_show_rotates_through_enabled_scenes) {
  static roofline::State st;
  st.reset(9);
  roofline::Config user, c;
  roofDefaults(user, 50);
  for (int i = 0; i < roofline::SCENE_COUNT; ++i) {
    roofline::sceneConfig(i, user, c);
    CHECK(c.source < roofline::SRC_COUNT && c.colorMotion < roofline::CM_COUNT && c.brightMotion < roofline::BM_COUNT);
    CHECK(c.direction < roofline::DIR_COUNT && c.overlay < roofline::OV_COUNT && c.speed >= 1 && c.speed <= 100);
    CHECK(roofline::SCENES[i].name != nullptr);
    for (int f = 0; f < 5; ++f) { roofStep(st, c, 20); CHECK(g_frame.bad == 0 && g_frame.writes == 50); }
  }
  // mask with scenes 1 and 4: starts on an enabled one, alternates every dwell
  st.reset(9);
  const uint16_t mask = (1u << 1) | (1u << 4);
  int sc = roofline::showAdvance(st, mask, 5000, 20);
  CHECK(sc == 1);
  for (int f = 0; f < 248; ++f) sc = roofline::showAdvance(st, mask, 5000, 20);   // 4980 ms in
  CHECK(sc == 1);
  sc = roofline::showAdvance(st, mask, 5000, 20);                                   // 5000 ms: switch
  CHECK(sc == 4);
  for (int f = 0; f < 250; ++f) sc = roofline::showAdvance(st, mask, 5000, 20);
  CHECK(sc == 1);
  // empty mask -> scene 0; huge dt is clamped; dwell below 1 s is raised
  CHECK(roofline::showAdvance(st, 0, 10, 1000000u) == 0);
  // 24 hours of show with every scene: always a valid scene, every scene visited
  st.reset(11);
  static bool visited[roofline::SCENE_COUNT]; memset(visited, 0, sizeof(visited));
  for (int f = 0; f < 24 * 3600 * 50; ++f) {
    int k = roofline::showAdvance(st, 0x3FFF, 30000, 20);
    CHECK(k >= 0 && k < roofline::SCENE_COUNT);
    visited[k] = true;
  }
  for (int i = 0; i < roofline::SCENE_COUNT; ++i) CHECK(visited[i]);
}

TEST(roofline_long_run_is_stable) {
  // ~20 minutes of frames at 500 pixels with the config changing every "minute":
  // every write in range, no sanitizer finding, clocks keep wrapping cleanly.
  static roofline::State st;
  st.reset(13);
  std::mt19937 rng(77);
  roofline::Config c;
  roofDefaults(c, 500);
  for (int f = 0; f < 20 * 60 * 50; ++f) {
    if (f % 3000 == 0) {
      c.source = (uint8_t)(rng() % roofline::SRC_COUNT); c.colorMotion = (uint8_t)(rng() % roofline::CM_COUNT);
      c.brightMotion = (uint8_t)(rng() % roofline::BM_COUNT); c.direction = (uint8_t)(rng() % roofline::DIR_COUNT);
      c.overlay = (uint8_t)(rng() % roofline::OV_COUNT); c.numColors = (uint8_t)(1 + rng() % 5);
      c.dots = (uint8_t)(1 + rng() % 90); c.gap = (uint8_t)(rng() % 21); c.spacing = (uint8_t)(1 + rng() % 12);
      c.speed = (uint8_t)(1 + rng() % 100); c.amount = (uint8_t)(rng() % 101);
    }
    roofStep(st, c, 15u + (uint32_t)(rng() % 20u));
    if ((f & 255) == 0) CHECK(g_frame.bad == 0 && g_frame.writes == 500);
  }
}

TEST(mode_helpers) {
  CHECK(modeIsAudio(MODE_COLOR_ORGAN) && !modeIsAudio(5));
  CHECK(!modeIsAudio(MODE_OFF) && !modeIsAudio(MODE_CYCLER) && !modeIsAudio(MODE_ROOFLINE) && !modeIsAudio(MODE_ROOFLINE_SHOW) && !modeIsAudio(200));
  Mode m = MODE_OFF;
  int existing = 0;
  for (int i = 0; i < MODE_COUNT; ++i) if (modeExists((uint8_t)i)) ++existing;
  CHECK(existing == MODE_COUNT - 2 && !modeExists(3) && !modeExists(5) && !modeExists(MODE_COUNT));
  for (int i = 0; i < existing; ++i) { CHECK(modeExists(m)); m = modeNext(m); }
  CHECK(m == MODE_OFF);                                   // one full lap skips the retired number
  CHECK(modeNext(250) == MODE_OFF && modeNext(2) == MODE_SINGLE_COLOR && modeNext(4) == MODE_ROOFLINE);
  Settings s;
  settingsDefaults(s);
  s.mode = 3;
  settingsSanitize(s);
  CHECK(s.mode == MODE_OFF);                              // a saved pixel-chase mode falls back to off
  s.mode = 5; s.organLayoutRandom = 0;
  settingsSanitize(s);
  CHECK(s.mode == MODE_COLOR_ORGAN && s.organLayoutRandom == 1);   // a saved random organ becomes the layout toggle
  CHECK(modeExists(MODE_STREAM) && !modeIsAudio(MODE_STREAM) && !modeIsSavable(MODE_STREAM));
  CHECK(modeIsSavable(MODE_OFF) && modeIsSavable(MODE_ROOFLINE_SHOW) && !modeIsSavable(3) && !modeIsSavable(MODE_COUNT));
  s.mode = MODE_STREAM;
  settingsSanitize(s);
  CHECK(s.mode == MODE_OFF);                              // the stream mode is never the mode to boot into
}

// ============================================================================ pixel stream
static std::vector<uint8_t> psPacket(uint8_t flags, uint16_t first, const std::vector<uint8_t> &runs) {
  std::vector<uint8_t> p = {'L', 'X', flags, (uint8_t)(first & 0xFF), (uint8_t)(first >> 8),
                            (uint8_t)((runs.size() / 4) & 0xFF), (uint8_t)((runs.size() / 4) >> 8)};
  p.insert(p.end(), runs.begin(), runs.end());
  p.push_back('X');
  p.push_back('L');
  return p;
}

struct PsStrip {
  int n;
  int outOfRange = 0;
  std::vector<uint32_t> px;
  explicit PsStrip(int count) : n(count), px((size_t)count, 0xAAAAAAu) {}
  int apply(const std::vector<uint8_t> &pkt, pixelstream::Result *res = nullptr) {
    pixelstream::Header h;
    pixelstream::Result r = pixelstream::parse(pkt.data(), pkt.size(), h);
    if (res) *res = r;
    if (r != pixelstream::OK) return -1;
    return pixelstream::apply(pkt.data(), h, n, [this](int i, uint8_t rr, uint8_t g, uint8_t b) {
      if (i < 0 || i >= n) { ++outOfRange; return; }
      px[(size_t)i] = ((uint32_t)rr << 16) | ((uint32_t)g << 8) | b;
    });
  }
};

TEST(pixelstream_paints_runs) {
  PsStrip s(10);
  pixelstream::Result r;
  CHECK(s.apply(psPacket(pixelstream::FLAG_SHOW, 2, {3, 0xFF, 0x00, 0x10, 1, 1, 2, 3}), &r) == 4 && r == pixelstream::OK);
  for (int i = 0; i < 10; ++i) {
    uint32_t want = (i >= 2 && i <= 4) ? 0xFF0010u : (i == 5) ? 0x010203u : 0xAAAAAAu;   // untouched pixels keep their colour
    CHECK(s.px[(size_t)i] == want);
  }
  // CLEAR blacks everything first, then paints
  CHECK(s.apply(psPacket(pixelstream::FLAG_CLEAR, 9, {1, 9, 9, 9})) == 1);
  for (int i = 0; i < 9; ++i) CHECK(s.px[(size_t)i] == 0);
  CHECK(s.px[9] == 0x090909u);
  // an empty packet is legal (e.g. just SHOW, or just CLEAR)
  CHECK(s.apply(psPacket(pixelstream::FLAG_SHOW, 0, {})) == 0 && s.px[9] == 0x090909u);
  CHECK(s.apply(psPacket(pixelstream::FLAG_CLEAR | pixelstream::FLAG_SHOW, 0, {})) == 0 && s.px[9] == 0);
  CHECK(s.outOfRange == 0);
  pixelstream::Header h;
  CHECK(pixelstream::parse(psPacket(3, 0x1234, {7, 1, 2, 3}).data(), 13, h) == pixelstream::OK);
  CHECK(h.flags == 3 && h.first == 0x1234 && h.runs == 1);
}

TEST(pixelstream_paints_raw_pixels) {
  const uint8_t RAW = pixelstream::FLAG_RAW;
  PsStrip s(10);
  pixelstream::Result r;
  // red, green, blue, intensity - one entry per pixel; a red of 0 is not an "empty run"
  CHECK(s.apply(psPacket(RAW | pixelstream::FLAG_SHOW, 3, {0xFF, 0x80, 0x00, 255, 0x00, 0xFF, 0x40, 255, 200, 100, 50, 0}), &r) == 3
        && r == pixelstream::OK);
  for (int i = 0; i < 10; ++i) {
    uint32_t want = (i == 3) ? 0xFF8000u : (i == 4) ? 0x00FF40u : (i == 5) ? 0u : 0xAAAAAAu;   // intensity 0 = off
    CHECK(s.px[(size_t)i] == want);
  }
  // the intensity scales each channel exactly as scale8 does, for every value
  for (int inten = 0; inten <= 255; ++inten) {
    PsStrip t(2);
    CHECK(t.apply(psPacket(RAW, 0, {255, 128, 1, (uint8_t)inten, 77, 0, 255, (uint8_t)inten})) == 2);
    CHECK(t.px[0] == (((uint32_t)scale8(255, (uint8_t)inten) << 16) | ((uint32_t)scale8(128, (uint8_t)inten) << 8) | scale8(1, (uint8_t)inten)));
    CHECK(t.px[1] == (((uint32_t)scale8(77, (uint8_t)inten) << 16) | scale8(255, (uint8_t)inten)));
    CHECK((t.px[0] >> 16) == (uint32_t)inten);            // full red at intensity n is n
  }
  // CLEAR still blacks the rest, and pixels past the end are dropped
  CHECK(s.apply(psPacket(RAW | pixelstream::FLAG_CLEAR, 8, {1, 2, 3, 255, 4, 5, 6, 255, 7, 8, 9, 255})) == 2);
  for (int i = 0; i < 8; ++i) CHECK(s.px[(size_t)i] == 0);
  CHECK(s.px[8] == 0x010203u && s.px[9] == 0x040506u && s.outOfRange == 0);
  CHECK(s.apply(psPacket(RAW, 65535, {1, 2, 3, 255})) == 0);
  // a full datagram is MAX_RUNS pixels; every first pixel x strip length stays inside the strip
  std::vector<uint8_t> body((size_t)pixelstream::MAX_RUNS * 4, 0x55);
  const int lens[] = {1, 2, 364, 365, 366, 400, MAX_PIXELS};
  for (int len : lens) {
    for (int first = 0; first <= 65535; first += (first < 600 ? 1 : 997)) {
      PsStrip t(len);
      int want = (first < len) ? ((len - first < pixelstream::MAX_RUNS) ? (len - first) : pixelstream::MAX_RUNS) : 0;
      CHECK(t.apply(psPacket(RAW, (uint16_t)first, body)) == want && t.outOfRange == 0);
    }
  }
  // the length rules are the same as for runs
  std::vector<uint8_t> p = psPacket(RAW, 0, {1, 2, 3, 4});
  p[5] = 2;
  CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_LENGTH);
  body.resize((size_t)(pixelstream::MAX_RUNS + 1) * 4);
  CHECK(s.apply(psPacket(RAW, 0, body), &r) == -1 && r == pixelstream::ERR_LENGTH);
}

TEST(pixelstream_clips_to_the_strip) {
  PsStrip s(10);
  CHECK(s.apply(psPacket(0, 8, {255, 1, 1, 1, 255, 2, 2, 2})) == 2);       // runs past the end are cut off
  CHECK(s.px[7] == 0xAAAAAAu && s.px[8] == 0x010101u && s.px[9] == 0x010101u);
  CHECK(s.apply(psPacket(0, 10, {5, 3, 3, 3})) == 0);                      // starts exactly at the end
  CHECK(s.apply(psPacket(0, 65535, {255, 3, 3, 3})) == 0);                 // starts far beyond it
  CHECK(s.outOfRange == 0);
  // every first pixel x every strip length, with the longest legal packet
  std::vector<uint8_t> runs;
  for (int i = 0; i < pixelstream::MAX_RUNS; ++i) { runs.push_back(255); runs.push_back(1); runs.push_back(2); runs.push_back(3); }
  CHECK(psPacket(0, 0, runs).size() <= pixelstream::MAX_PACKET && psPacket(0, 0, runs).size() + 4 > pixelstream::MAX_PACKET);
  const int lens[] = {1, 2, 255, 256, MAX_PIXELS};
  for (int len : lens) {
    for (int first = 0; first <= 65535; first += (first < 600 ? 1 : 997)) {
      PsStrip t(len);
      CHECK(t.apply(psPacket(pixelstream::FLAG_CLEAR, (uint16_t)first, runs)) == ((first < len) ? (len - first) : 0));
      CHECK(t.outOfRange == 0);
    }
  }
  // a strip of no pixels (or a bad count) paints nothing and clears nothing
  PsStrip none(0);
  CHECK(none.apply(psPacket(pixelstream::FLAG_CLEAR, 0, {1, 1, 1, 1})) == 0 && none.outOfRange == 0);
  pixelstream::Header h;
  std::vector<uint8_t> pkt = psPacket(pixelstream::FLAG_CLEAR, 0, {1, 1, 1, 1});
  CHECK(pixelstream::parse(pkt.data(), pkt.size(), h) == pixelstream::OK);
  int calls = 0;
  CHECK(pixelstream::apply(pkt.data(), h, -5, [&calls](int, uint8_t, uint8_t, uint8_t) { ++calls; }) == 0 && calls == 0);
  CHECK(pixelstream::apply(nullptr, h, 10, [&calls](int, uint8_t, uint8_t, uint8_t) { ++calls; }) == 0 && calls == 0);
}

TEST(pixelstream_rejects_bad_packets) {
  PsStrip s(10);
  pixelstream::Result r;
  const std::vector<uint8_t> good = psPacket(pixelstream::FLAG_SHOW, 0, {2, 1, 2, 3, 3, 4, 5, 6});
  std::vector<uint8_t> p;
  pixelstream::Header h;
  CHECK(pixelstream::parse(nullptr, 100, h) == pixelstream::ERR_SHORT);
  for (size_t len = 0; len < good.size(); ++len) {          // every truncation is refused
    p.assign(good.begin(), good.begin() + (long)len);
    CHECK(s.apply(p, &r) == -1 && r != pixelstream::OK);
  }
  p = good; p.push_back(0);                 CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_LENGTH);   // trailing junk
  {                                         // one run more than a datagram may carry, otherwise well formed
    std::vector<uint8_t> runs((size_t)(pixelstream::MAX_RUNS + 1) * 4, 1);
    CHECK(psPacket(0, 0, runs).size() == pixelstream::MAX_PACKET + 1);
    CHECK(s.apply(psPacket(0, 0, runs), &r) == -1 && r == pixelstream::ERR_LENGTH);
    runs.resize((size_t)pixelstream::MAX_RUNS * 4);
    PsStrip big(MAX_PIXELS);
    CHECK(big.apply(psPacket(0, 0, runs), &r) == pixelstream::MAX_RUNS && r == pixelstream::OK);
  }
  p = good; p[0] = 'l';                     CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_START);
  p = good; p[1] = 0;                       CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_START);
  p = good; p[2] = 0x08;                    CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_FLAGS);
  p = good; p[2] = 0x83;                    CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_FLAGS);
  p = good; p[5] = 3;                       CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_LENGTH);   // claims more runs than it has
  p = good; p[5] = 1;                       CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_LENGTH);
  p = good; p[6] = 0xFF;                    CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_LENGTH);
  p = good; p[p.size() - 1] = 'X';          CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_END);
  p = good; p[p.size() - 2] = 0;            CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_END);
  p = good; p[7 + 4] = 0;                   CHECK(s.apply(p, &r) == -1 && r == pixelstream::ERR_RUN);      // second run is empty
  for (uint32_t v : s.px) CHECK(v == 0xAAAAAAu);            // none of them touched a pixel
  CHECK(s.apply(good, &r) == 5 && r == pixelstream::OK);
}

TEST(pixelstream_survives_garbage) {
  // Random datagrams, and valid packets with random damage: parse must never
  // read outside the buffer (ASan checks the exact-size vector) and apply must
  // never index outside the strip.
  std::mt19937 rng(4210);
  int accepted = 0;
  for (int iter = 0; iter < 60000; ++iter) {
    std::vector<uint8_t> p;
    if (iter % 2) {
      std::vector<uint8_t> runs((size_t)(rng() % 40) * 4);
      for (auto &b : runs) b = (uint8_t)rng();
      p = psPacket((uint8_t)(rng() % 8), (uint16_t)rng(), runs);
      int hits = (int)(rng() % 3);
      for (int k = 0; k < hits && !p.empty(); ++k) p[rng() % p.size()] = (uint8_t)rng();
      if (rng() % 8 == 0) p.resize(rng() % (p.size() + 1));
    } else {
      p.resize(rng() % 64);
      for (auto &b : p) b = (uint8_t)rng();
      if (p.size() >= 2 && rng() % 2) { p[0] = 'L'; p[1] = 'X'; }
    }
    PsStrip s((int)(rng() % 600));
    int painted = s.apply(p);
    if (painted >= 0) ++accepted;
    CHECK(painted <= s.n && s.outOfRange == 0);
  }
  CHECK(accepted > 1000);   // the damaged-but-valid half must really reach apply()
}

// ============================================================================ DSP
struct Analyzer {
  dsp::Tables tables;
  dsp::DcBlocker dc;
  dsp::BandState bands;
  bandtune::State tune;
  bool adaptive = false;
  float floorE[4] = {0, 0, 0, 0};
  float re[dsp::N_SAMPLES], im[dsp::N_SAMPLES];
  int32_t raw[dsp::N_SAMPLES];
  ArduinoFFT<float> fft;
  double phase = 0;
  Analyzer() : fft(re, im, dsp::N_SAMPLES, (float)dsp::SAMPLE_RATE) {
    dsp::initTables(tables);
    bands.reset();
    tune.reset();
  }
  // several sines at once; phases[] persists across frames
  double phases[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  void fillMix(const float *freq, const float *amp, int n) {
    for (int i = 0; i < dsp::N_SAMPLES; ++i) {
      double v = 0;
      for (int t = 0; t < n && t < 8; ++t) {
        v += amp[t] * sin(phases[t]);
        phases[t] += 2.0 * M_PI * freq[t] / dsp::SAMPLE_RATE;
        if (phases[t] > 1e6) phases[t] = fmod(phases[t], 2.0 * M_PI);
      }
      if (v > 0.999) v = 0.999;
      if (v < -0.999) v = -0.999;
      int32_t s24 = (int32_t)(v * 8388607.0);
      raw[i] = (int32_t)((uint32_t)s24 << 8);
    }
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
    if (adaptive) {
      bandtune::update(tune, re, 16);
      bandtune::bandEnergies(tune, re, energy, floorE);
      dsp::updateBandLevels(bands, energy, floorE, 16);
    } else {
      dsp::bandEnergies(re, tables, energy);
      dsp::updateBandLevels(bands, energy, nullptr, 16);
    }
    dsp::applyAutoGain(bands, scaled, 16);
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

TEST(dsp_band_stats_and_gate_diagnostics) {
  // bandStats() is what updateBandLevels() normalises against and what /status
  // reports; it must match a brute-force computation and be safe on bad input.
  Analyzer a;
  float e[4], s[4];
  for (int f = 0; f < 50; ++f) { a.fillSine(1000.0f, (float)(f % 7) * 0.05f + 0.02f); a.frame(dsp::N_SAMPLES, e, s); }
  for (int b = 0; b < 4; ++b) {
    int n = a.bands.histCount[b];
    CHECK(n == 50);
    double mean = 0, var = 0;
    for (int i = 0; i < n; ++i) mean += a.bands.history[b][i];
    mean /= n;
    for (int i = 0; i < n; ++i) { double d = a.bands.history[b][i] - mean; var += d * d; }
    var /= n;
    float m, sg;
    dsp::bandStats(a.bands, b, m, sg);
    CHECK(fabsf(m - (float)mean) < 1e-4f);
    CHECK(fabsf(sg - (float)sqrt(var + 1e-6)) < 1e-4f);
    CHECK(sg >= 0.001f);
    CHECK(a.bands.lastVal[b] == log1pf(dsp::LOG_SCALE * e[b]) || (e[b] == 0.0f && a.bands.lastVal[b] == 0.0f));
    CHECK(a.bands.lastOut[b] == s[b]);
  }
  // The 1 kHz tone lands in band 2: that band is never gated while it plays...
  CHECK(!a.bands.gated[2]);
  // ...and every band is gated after sustained silence.
  for (int f = 0; f < 600; ++f) { memset(a.raw, 0, sizeof(a.raw)); a.frame(dsp::N_SAMPLES, e, s); }
  for (int b = 0; b < 4; ++b) { CHECK(a.bands.gated[b]); CHECK(a.bands.lastOut[b] < 0.01f); }
  // Out-of-range band or empty history: harmless defaults.
  float m, sg;
  dsp::bandStats(a.bands, -1, m, sg); CHECK(m == 0.0f && sg == 0.001f);
  dsp::bandStats(a.bands, 4, m, sg);  CHECK(m == 0.0f && sg == 0.001f);
  a.bands.reset();
  dsp::bandStats(a.bands, 0, m, sg);  CHECK(m == 0.0f && sg == 0.001f);
  CHECK(!a.bands.gated[0] && a.bands.lastVal[0] == 0.0f && a.bands.lastOut[0] == 0.0f);
}

TEST(dsp_gate_is_relative_to_the_noise_floor) {
  // With a floor: a band at hiss level is muted whatever its absolute size,
  // and a band carrying music 5x above its hiss is live even when that is a
  // tiny absolute energy (treble across a room). Without a floor: the old
  // absolute rule.
  std::mt19937 rng(4);
  auto jitter = [&]() { return 0.8f + (float)(rng() % 41) / 100.0f; };   // 0.8..1.2
  const float floors[3] = {1e-5f, 1e-3f, 0.1f};
  for (float fl : floors) {
    dsp::BandState s;
    s.reset();
    float e[4], f[4] = {fl, fl, fl, fl}, out[4];
    for (int i = 0; i < 300; ++i) {
      e[0] = 0.0f;                 // dead
      e[1] = fl * 1.2f * jitter(); // hiss
      e[2] = fl * 5.0f * jitter(); // music, steady-ish
      e[3] = fl * ((i % 8 < 2) ? 12.0f : 3.0f);   // music with beats
      dsp::updateBandLevels(s, e, f, 16);
      dsp::applyAutoGain(s, out, 16);
    }
    CHECK(s.gated[0] && s.gated[1]);
    CHECK(!s.gated[2] && !s.gated[3]);
    CHECK(s.lastOut[0] < 0.01f && s.lastOut[1] < 0.01f);
    float peak = 0;
    for (int i = 0; i < 64; ++i) {
      e[0] = 0.0f; e[1] = fl * 1.2f * jitter(); e[2] = fl * 5.0f * jitter();
      e[3] = fl * ((i % 8 < 2) ? 12.0f : 3.0f);
      dsp::updateBandLevels(s, e, f, 16);
      dsp::applyAutoGain(s, out, 16);
      if (out[3] > peak) peak = out[3];
    }
    CHECK(peak > 0.5f);          // the beats come through
  }
  // no floor given: absolute rule, as the fixed-band mode always had
  dsp::BandState s;
  s.reset();
  float e[4] = {0.0f, 0.001f, 0.05f, 1.0f}, out[4];
  for (int i = 0; i < 300; ++i) { dsp::updateBandLevels(s, e); dsp::applyAutoGain(s, out); }
  CHECK(s.gated[0] && s.gated[1] && !s.gated[2] && !s.gated[3]);
  CHECK(s.lastFloor[0] == 0.0f);
}

TEST(dsp_held_note_keeps_glowing_and_attack_pops) {
  // A note that starts and is then held: the attack reaches ~1 within a frame
  // or two, and while the note is held the band keeps glowing at the sustain
  // level instead of fading to black as the two-second statistics catch up.
  dsp::BandState s;
  s.reset();
  float e[4], f[4] = {0.001f, 0.001f, 0.001f, 0.001f}, out[4];
  auto frame = [&](float level) { e[0] = e[1] = e[2] = 0.0f; e[3] = level; dsp::updateBandLevels(s, e, f, 16); dsp::applyAutoGain(s, out, 16); return s.level[3]; };
  for (int i = 0; i < 250; ++i) frame(0.001f);          // 4 s of hiss: history settles, band gated
  CHECK(s.gated[3]);
  float peak = 0, minHeld = 1;
  for (int i = 0; i < 190; ++i) {                        // 3 s held note
    float l = frame(0.3f);
    if (i < 10 && l > peak) peak = l;
    if (i >= 60 && l < minHeld) minHeld = l;
  }
  CHECK(peak > 0.9f);                                    // the attack pops
  CHECK(minHeld > 0.35f && minHeld < 0.7f);              // and it keeps glowing while held
  // release: after the note stops the band is below 0.1 within ~0.6 s, not instantly
  int framesAbove = 0;
  for (int i = 0; i < 60; ++i) { if (frame(0.001f) > 0.1f) ++framesAbove; }
  CHECK(framesAbove >= 8 && framesAbove <= 45);
}

TEST(dsp_envelope_timing_is_frame_rate_independent) {
  // The same hits, fed at 16 ms and at 29 ms frames (62 vs 34 fps): the decay
  // after a hit and the history length must come out the same in seconds.
  float halfTime[2] = {0, 0};
  int histAt2s[2] = {0, 0};
  const uint32_t dts[2] = {16, 29};
  for (int r = 0; r < 2; ++r) {
    dsp::BandState s;
    s.reset();
    float e[4], f[4] = {0.001f, 0.001f, 0.001f, 0.001f}, out[4];
    uint32_t t = 0;
    for (; t < 4000; t += dts[r]) { e[0] = e[1] = e[2] = e[3] = 0.001f; dsp::updateBandLevels(s, e, f, dts[r]); }
    s.reset();
    for (t = 0; t < 2000; t += dts[r]) { e[0] = e[1] = e[2] = e[3] = 0.001f; dsp::updateBandLevels(s, e, f, dts[r]); }
    histAt2s[r] = s.histCount[0];
    for (; t < 6000; t += dts[r]) { e[0] = e[1] = e[2] = e[3] = 0.001f; dsp::updateBandLevels(s, e, f, dts[r]); }
    // one 100 ms hit, then measure how long the level stays above half its peak
    float pk = 0; uint32_t t0 = t, tHalf = 0;
    for (; t < t0 + 100; t += dts[r]) { e[3] = 0.5f; dsp::updateBandLevels(s, e, f, dts[r]); dsp::applyAutoGain(s, out, dts[r]); if (s.level[3] > pk) pk = s.level[3]; }
    for (; t < t0 + 3000; t += dts[r]) { e[3] = 0.001f; dsp::updateBandLevels(s, e, f, dts[r]); if (s.level[3] < 0.5f * pk) { tHalf = t - t0; break; } }
    halfTime[r] = (float)tHalf;
    CHECK(pk > 0.8f);
  }
  CHECK(histAt2s[0] >= 120 && histAt2s[0] <= 128 && histAt2s[1] >= 120 && histAt2s[1] <= 128);
  CHECK(halfTime[0] > 150.0f && halfTime[0] < 500.0f);
  CHECK(fabsf(halfTime[0] - halfTime[1]) < 60.0f);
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

// ============================================================================ band tuning
static void fillBins(float *mag, float value) { for (int k = 0; k < dsp::N_BINS; ++k) mag[k] = value; }

TEST(bandtune_enforce_makes_any_edges_legal) {
  std::mt19937 rng(3);
  for (int iter = 0; iter < 100000; ++iter) {
    float e[bandtune::N_EDGES];
    for (auto &v : e) {
      switch (rng() % 6) {
        case 0: v = NAN; break;
        case 1: v = INFINITY; break;
        case 2: v = -INFINITY; break;
        case 3: v = -(float)(rng() % 1000); break;
        case 4: v = (float)(rng() % 1000); break;
        default: v = (float)(rng() % 1280) / 10.0f; break;
      }
    }
    bandtune::enforceEdges(e);
    CHECK(bandtune::edgesValid(e));
  }
  float d[bandtune::N_EDGES];
  memcpy(d, bandtune::DEFAULT_EDGE, sizeof(d));
  CHECK(bandtune::edgesValid(d));
  bandtune::enforceEdges(d);
  CHECK(memcmp(d, bandtune::DEFAULT_EDGE, sizeof(d)) == 0);   // legal input is untouched
}

// Rayleigh-distributed magnitude: what FFT bins of random noise look like.
static float rayleigh(std::mt19937 &rng, float sigma) {
  std::normal_distribution<float> n(0.0f, sigma);
  float a = n(rng), b = n(rng);
  return sqrtf(a * a + b * b);
}

TEST(bandtune_flat_spectrum_splits_by_tilted_quantiles) {
  bandtune::State s;
  s.reset();
  float mag[dsp::N_BINS];
  // flat spectrum in 1.6 s bursts with quiet gaps (so the floor is learned below it)
  for (int f = 0; f < 60000; ++f) { fillBins(mag, ((f / 100) & 1) ? 1.0f : 0.02f); bandtune::update(s, mag, 16); }
  CHECK(bandtune::edgesValid(s.edge));
  // brute-force expectation in double: masked energy is uniform, weight k^0.5
  double x[dsp::N_BINS], total = 0;
  x[0] = 0;
  for (int k = 1; k < dsp::N_BINS; ++k) { x[k] = sqrt((double)k); total += x[k]; }
  for (int i = 0; i < bandtune::N_EDGES; ++i) {
    double want = bandtune::QUANTILE[i] * total, cum = 0;
    int k = 1;
    while (k < dsp::N_BINS && cum + x[k] < want) { cum += x[k]; ++k; }
    double expect = (k >= dsp::N_BINS) ? bandtune::HIGH_EDGE : k + (want - cum) / x[k];
    if (i == 0) expect = bandtune::LOW_EDGE;      // pinned
    CHECK(fabs(s.edge[i] - expect) < 1.0);   // within one bin after settling
  }
  int moved = 0;
  for (int i = 1; i < bandtune::N_EDGES; ++i) if (fabsf(s.edge[i] - bandtune::DEFAULT_EDGE[i]) > 0.5f) ++moved;
  CHECK(moved >= 3);
  CHECK(s.edge[0] == bandtune::LOW_EDGE);
}

TEST(bandtune_noise_alone_never_counts_as_music) {
  // Mic hiss on every bin for a minute: no signal, edges exactly where they started.
  bandtune::State s;
  s.reset();
  std::mt19937 rng(8);
  float mag[dsp::N_BINS];
  for (int f = 0; f < 3750; ++f) {
    for (int k = 0; k < dsp::N_BINS; ++k) mag[k] = rayleigh(rng, 0.01f);
    CHECK(!bandtune::update(s, mag, 16));
  }
  CHECK(s.signalMs == 0);
  CHECK(memcmp(s.edge, bandtune::DEFAULT_EDGE, sizeof(s.edge)) == 0);
  // and the learned floor is close to the noise mean (1.25 sigma), not far below it
  float meanFloor = 0;
  for (int k = 1; k < dsp::N_BINS; ++k) meanFloor += s.floor[k];
  meanFloor /= (float)(dsp::N_BINS - 1);
  CHECK(meanFloor > 0.007f && meanFloor < 0.0125f);
}

TEST(bandtune_follows_the_music_and_ignores_the_hiss) {
  bandtune::State s;
  s.reset();
  float mag[dsp::N_BINS];
  std::mt19937 rng(11);
  int frame = 0;
  // Music in bins lo..hi over hiss everywhere; beats (random level, sometimes
  // nothing) and a 3 s pause every 30 s like a gap between songs.
  auto play = [&](int lo, int hi, int frames) {
    for (int f = 0; f < frames; ++f, ++frame) {
      const bool pause = (frame % 1875) < 188;
      for (int k = 0; k < dsp::N_BINS; ++k) mag[k] = rayleigh(rng, 0.01f);
      if (!pause) {
        const float beat = ((rng() % 10) == 0) ? 0.0f : (float)(rng() % 100) / 100.0f;
        for (int k = lo; k <= hi; ++k) mag[k] += beat * (0.5f + (float)(rng() % 100) / 100.0f);
      }
      bandtune::update(s, mag, 16);
      CHECK(bandtune::edgesValid(s.edge));
    }
  };
  play(2, 20, 7500);                                   // 2 minutes
  float low[bandtune::N_EDGES];
  memcpy(low, s.edge, sizeof(low));
  CHECK(low[0] == bandtune::LOW_EDGE);                 // bottom edge pinned: bass is never lost
  CHECK(low[1] > 2.0f && low[1] < 12.0f);              // the rest inside the music
  CHECK(low[bandtune::N_EDGES - 1] > 17.0f && low[bandtune::N_EDGES - 1] <= 21.5f);   // top edge too: hiss above it ignored
  play(30, 100, 7500);
  for (int i = 1; i < bandtune::N_EDGES; ++i) CHECK(s.edge[i] > low[i] + 5.0f);   // all moved up
  CHECK(s.edge[0] == bandtune::LOW_EDGE && s.edge[1] >= 28.0f && s.edge[bandtune::N_EDGES - 1] <= 101.5f);
  // Hiss only: edges freeze exactly.
  float frozen[bandtune::N_EDGES];
  memcpy(frozen, s.edge, sizeof(frozen));
  for (int f = 0; f < 3750; ++f) {
    for (int k = 0; k < dsp::N_BINS; ++k) mag[k] = rayleigh(rng, 0.01f);
    CHECK(!bandtune::update(s, mag, 16));
  }
  CHECK(memcmp(frozen, s.edge, sizeof(frozen)) == 0);
  // Band energies see the music above the hiss; floor energies are hiss-sized.
  float e[4], fl[4];
  fillBins(mag, 0.01f);
  for (int k = 30; k <= 100; ++k) mag[k] = 0.5f;
  bandtune::bandEnergies(s, mag, e, fl);
  CHECK(e[0] > 0.05f);                                 // band 0 reaches down to 62 Hz, mostly hiss here
  for (int b = 1; b < 4; ++b) CHECK(e[b] > 0.3f);
  for (int b = 0; b < 4; ++b) CHECK(fl[b] >= 0.0f && fl[b] < 0.05f);
  float hz1 = bandtune::edgeHz(s.edge[1]);
  CHECK(hz1 > 2900.0f && hz1 < 3600.0f);               // 25% of the tilted energy into bins 30..100: bin ~52
}

TEST(bandtune_energies_match_edges_and_are_bounded) {
  bandtune::State s;
  s.reset();
  float mag[dsp::N_BINS], e[4], fl[4];
  // a single lit bin lands in exactly the band whose edges contain it
  for (int k = 1; k < dsp::N_BINS; ++k) {
    fillBins(mag, 0.0f);
    mag[k] = 1.0f;
    bandtune::bandEnergies(s, mag, e, fl);
    int expect = -1;
    for (int b = 0; b < 4; ++b) if ((float)k + 0.5f >= s.edge[b] && (float)k + 0.5f < s.edge[b + 1]) expect = b;
    int best = 0;
    for (int b = 1; b < 4; ++b) if (e[b] > e[best]) best = b;
    if (expect < 0) { for (int b = 0; b < 4; ++b) CHECK(e[b] <= 0.5f); }   // outside every band: at most a cut bin
    else CHECK(best == expect);
    for (int b = 0; b < 4; ++b) CHECK(e[b] >= 0.0f && e[b] <= 1.0f && fl[b] == 0.0f);
  }
  // garbage in: finite, non-negative out, and the state stays legal
  std::mt19937 rng(5);
  for (int f = 0; f < 20000; ++f) {
    for (int k = 0; k < dsp::N_BINS; ++k) {
      switch (rng() % 8) {
        case 0: mag[k] = NAN; break;
        case 1: mag[k] = INFINITY; break;
        case 2: mag[k] = -1.0f; break;
        case 3: mag[k] = 1e30f; break;
        default: mag[k] = (float)(rng() % 1000) / 10.0f; break;
      }
    }
    if (f == 7000) { s.spec[5] = NAN; s.floor[9] = -INFINITY; s.fast[3] = INFINITY; s.edge[2] = NAN; s.signalMs = 0xFFFFFFF0u; s.sinceSolveMs = 0xFFFFFFF0u; }
    bandtune::update(s, mag, (f % 3 == 0) ? 0u : ((f % 3 == 1) ? 16u : 100000u));   // bad intervals too
    bandtune::bandEnergies(s, mag, e, fl);
    CHECK(bandtune::edgesValid(s.edge));
    for (int b = 0; b < 4; ++b) CHECK(std::isfinite(e[b]) && e[b] >= 0.0f && std::isfinite(fl[b]) && fl[b] >= 0.0f);
  }
  for (int k = 0; k < dsp::N_BINS; ++k) CHECK(std::isfinite(s.spec[k]) && std::isfinite(s.floor[k]) && s.floor[k] >= 0.0f && std::isfinite(s.fast[k]));
}

TEST(bandtune_long_run_stays_bounded) {
  // ~3 hours of broadband audio: edges legal every frame, state finite at the end.
  bandtune::State s;
  s.reset();
  std::mt19937 rng(99);
  float mag[dsp::N_BINS];
  for (int f = 0; f < 700000; ++f) {
    float loud = (f % 4000 < 2000) ? 1.0f : 0.05f;      // songs and pauses
    for (int k = 0; k < dsp::N_BINS; ++k) mag[k] = loud * (float)(rng() % 1000) / (1000.0f * sqrtf((float)(k + 1)));
    bandtune::update(s, mag, 16 + (f & 15));   // 16..31 ms, like a jittery loop
    if ((f & 1023) == 0) CHECK(bandtune::edgesValid(s.edge));
  }
  CHECK(bandtune::edgesValid(s.edge));
  for (int k = 0; k < dsp::N_BINS; ++k) CHECK(std::isfinite(s.spec[k]) && std::isfinite(s.floor[k]) && std::isfinite(s.fast[k]));
}

TEST(dsp_adaptive_bands_separate_real_tones) {
  // Broadband "music" through the whole analyser: the edges must adapt, and a
  // tone placed inside each resulting band must light that band the most.
  Analyzer a;
  a.adaptive = true;
  std::mt19937 rng(21);
  float e[4], s[4];
  const float freq[8] = {60, 110, 250, 500, 900, 1800, 3200, 5000};
  for (int f = 0; f < 6000; ++f) {
    float amp[8];
    for (int t = 0; t < 8; ++t) amp[t] = ((rng() % 4) == 0) ? 0.0f : 0.08f / sqrtf(freq[t] / 60.0f) * (float)(rng() % 100) / 50.0f;
    a.fillMix(freq, amp, 8);
    a.frame(dsp::N_SAMPLES, e, s);
    CHECK(bandtune::edgesValid(a.tune.edge));
  }
  int moved = 0;
  for (int i = 1; i < bandtune::N_EDGES; ++i) if (fabsf(a.tune.edge[i] - bandtune::DEFAULT_EDGE[i]) > 0.5f) ++moved;
  CHECK(moved >= 2);
  CHECK(a.tune.edge[0] == bandtune::LOW_EDGE);
  for (int b = 0; b < 4; ++b) {
    float hz = bandtune::edgeHz(0.5f * (a.tune.edge[b] + a.tune.edge[b + 1]));
    float en[4], sc[4];
    for (int f = 0; f < 20; ++f) { a.fillSine(hz, 0.25f); dsp::prepareFrame(a.raw, dsp::N_SAMPLES, a.dc, a.tables, a.re, a.im);
      a.fft.compute(FFTDirection::Forward); dsp::magnitudes(a.re, a.im); bandtune::bandEnergies(a.tune, a.re, en, a.floorE); }
    (void)sc;
    int best = 0;
    for (int i = 1; i < 4; ++i) if (en[i] > en[best]) best = i;
    CHECK(best == b);
  }
  // and sustained silence still goes dark through the floor-relative gate
  for (int f = 0; f < 600; ++f) { memset(a.raw, 0, sizeof(a.raw)); a.frame(dsp::N_SAMPLES, e, s); }
  for (int b = 0; b < 4; ++b) CHECK(s[b] < 0.01f && a.bands.gated[b]);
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
