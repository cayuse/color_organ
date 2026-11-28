// cycler.h - the "cycler" animation family. Pure C++ / host-testable.
//
// Long-run design: the animation clock is an integer that wraps at
// CYCLER_TIMEBASE_PERIOD. Every style's phase is an exact whole number of
// cycles over that period, so the wrap is invisible and the animation is
// bit-identical in month 6 and minute 1. (The original multiplied an ever-
// growing uint32 by 0.1f: float precision ran out after a few days and the
// motion turned visibly steppy, then jumped at the 32-bit wrap.)
#pragma once
#include <math.h>
#include <stdint.h>
#include "colorutil.h"

// Style 0-1 advance 0.1 deg/unit (period 3600), style 2: 0.2 (1800),
// style 3: 0.4 (900), style 4: 0.05 colour-steps/unit with 2..5 colours
// (periods 40/60/80/100). 3600 is a common multiple of all of them.
constexpr uint16_t CYCLER_TIMEBASE_PERIOD = 3600;
constexpr uint16_t CYCLER_TIMEBASE_STEP   = 3;
constexpr uint8_t  CYCLER_MAX_GRADIENT_COLORS = 5;

constexpr uint8_t GRADIENT_BLEND_HSV = 0;
constexpr uint8_t GRADIENT_BLEND_RGB = 1;

static inline uint16_t cyclerAdvance(uint16_t timeBase) {
  return (uint16_t)((timeBase + CYCLER_TIMEBASE_STEP) % CYCLER_TIMEBASE_PERIOD);
}

static const uint8_t CYCLER_SINE[360] = {
  127,129,131,134,136,138,140,143,145,147,149,151,154,156,158,160,162,164,166,169,171,173,175,177,179,181,183,185,187,189,191,193,195,196,198,200,
  202,204,205,207,209,211,212,214,216,217,219,220,222,223,225,226,227,229,230,231,233,234,235,236,237,239,240,241,242,243,243,244,245,246,247,248,
  248,249,250,250,251,251,252,252,253,253,253,254,254,254,254,254,254,254,255,254,254,254,254,254,254,254,253,253,253,252,252,251,251,250,250,249,
  248,248,247,246,245,244,243,243,242,241,240,239,237,236,235,234,233,231,230,229,227,226,225,223,222,220,219,217,216,214,212,211,209,207,205,204,
  202,200,198,196,195,193,191,189,187,185,183,181,179,177,175,173,171,169,166,164,162,160,158,156,154,151,149,147,145,143,140,138,136,134,131,129,
  127,125,123,120,118,116,114,111,109,107,105,103,100,98,96,94,92,90,88,85,83,81,79,77,75,73,71,69,67,65,63,61,59,58,56,54,
  52,50,49,47,45,43,42,40,38,37,35,34,32,31,29,28,27,25,24,23,21,20,19,18,17,15,14,13,12,11,11,10,9,8,7,6,
  6,5,4,4,3,3,2,2,1,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1,1,2,2,3,3,4,4,5,
  6,6,7,8,9,10,11,11,12,13,14,15,17,18,19,20,21,23,24,25,27,28,29,31,32,34,35,37,38,40,42,43,45,47,49,50,
  52,54,56,58,59,61,63,65,67,69,71,73,75,77,79,81,83,85,88,90,92,94,96,98,100,103,105,107,109,111,114,116,118,120,123,125
};

struct CyclerParams {
  uint8_t style;          // 0..4
  uint8_t density;        // 10..200
  int8_t  direction;      // +1 / -1
  uint8_t numColors;      // 2..5 (style 4)
  uint8_t blendMode;      // GRADIENT_BLEND_*
  const uint8_t (*gradient)[3];  // CYCLER_MAX_GRADIENT_COLORS entries
};

// Wrap a value into [0, period). fmodf can return exactly `period` after the
// negative fix-up (-1e-7 + 360 rounds to 360.0f), which would index one past
// the end of a table - so that case is folded back to 0 explicitly.
static inline float wrapPositive(float v, float period) {
  v = fmodf(v, period);
  if (v < 0.0f) v += period;
  if (!(v >= 0.0f) || v >= period) v = 0.0f;
  return v;
}

// Colour of pixel i (0..n-1) at animation time `timeBase`. No brightness applied.
static inline void cyclerPixel(const CyclerParams &p, uint16_t timeBase, int i, int n,
                               uint8_t rgb[3]) {
  if (n < 1) n = 1;
  const float dir = (p.direction > 0) ? 1.0f : -1.0f;
  const float pos = (float)i / (float)n;
  const float bands = (float)p.density / 10.0f;
  const float t = (float)timeBase;

  switch (p.style) {
    default:
    case 0: {  // dreamy pastel: three sine waves 120 degrees apart
      float phase = wrapPositive(t * 0.1f * dir + pos * bands * 360.0f, 360.0f);
      int p1 = (int)phase;
      if (p1 > 359) p1 = 359;
      int p2 = (p1 + 1) % 360;
      float f = phase - (float)p1;
      rgb[0] = toU8(CYCLER_SINE[p1] * (1.0f - f) + CYCLER_SINE[p2] * f);
      rgb[1] = toU8(CYCLER_SINE[(p1 + 120) % 360] * (1.0f - f) + CYCLER_SINE[(p2 + 120) % 360] * f);
      rgb[2] = toU8(CYCLER_SINE[(p1 + 240) % 360] * (1.0f - f) + CYCLER_SINE[(p2 + 240) % 360] * f);
      break;
    }
    case 1: {  // vibrant rainbow with fractional hue
      float hue = wrapPositive(t * 0.1f * dir + pos * bands * 360.0f, 360.0f);
      float h = hue / 60.0f;
      float x = 255.0f * (1.0f - fabsf(fmodf(h, 2.0f) - 1.0f));
      int sector = ((int)h) % 6;
      float r, g, b;
      switch (sector) {
        case 0:  r = 255; g = x;   b = 0;   break;
        case 1:  r = x;   g = 255; b = 0;   break;
        case 2:  r = 0;   g = 255; b = x;   break;
        case 3:  r = 0;   g = x;   b = 255; break;
        case 4:  r = x;   g = 0;   b = 255; break;
        default: r = 255; g = 0;   b = x;   break;
      }
      rgb[0] = toU8(r); rgb[1] = toU8(g); rgb[2] = toU8(b);
      break;
    }
    case 2:
    case 3: {  // faster whole-degree rainbows
      float speed = (p.style == 2) ? 0.2f : 0.4f;
      float hue = wrapPositive(t * speed * dir + pos * bands * 360.0f, 360.0f);
      hsvToRgb((uint16_t)hue, 255, 255, rgb[0], rgb[1], rgb[2]);
      break;
    }
    case 4: {  // user gradient
      uint8_t nc = p.numColors;
      if (nc < 2) nc = 2;
      if (nc > CYCLER_MAX_GRADIENT_COLORS) nc = CYCLER_MAX_GRADIENT_COLORS;
      float gp = wrapPositive(t * 0.05f * dir + pos * bands * (float)nc, (float)nc);
      int i1 = (int)gp;
      if (i1 > nc - 1) i1 = nc - 1;
      int i2 = (i1 + 1) % nc;
      float f = gp - (float)i1;
      if (p.blendMode == GRADIENT_BLEND_RGB) {
        interpolateColorRGB(p.gradient[i1], p.gradient[i2], f, rgb);
      } else {
        interpolateColorHSV(p.gradient[i1], p.gradient[i2], f, rgb);
      }
      break;
    }
  }
}
