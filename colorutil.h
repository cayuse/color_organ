// colorutil.h - colour math. Pure C++ / host-testable.
#pragma once
#include <math.h>
#include <stdint.h>

// float -> 0..255 with saturation. A plain (uint8_t) cast of a negative, >255
// or NaN float is undefined behaviour in C/C++; always go through this.
static inline uint8_t toU8(float v) {
  if (!(v > 0.0f)) return 0;      // negatives and NaN
  if (v >= 255.0f) return 255;
  return (uint8_t)v;
}

// Scale an 8-bit channel by an 8-bit brightness (255 = unchanged). Integer only.
static inline uint8_t scale8(uint8_t value, uint8_t scale) {
  return (uint8_t)(((uint16_t)value * (uint16_t)scale + 127u) / 255u);
}

// hue: degrees (any value, wrapped), saturation/value: 0..255
static inline void hsvToRgb(uint16_t hue, uint8_t saturation, uint8_t value,
                            uint8_t &r, uint8_t &g, uint8_t &b) {
  hue = (uint16_t)(hue % 360u);
  float s = (float)saturation / 255.0f;
  float v = (float)value / 255.0f;
  float c = v * s;
  float x = c * (1.0f - fabsf(fmodf((float)hue / 60.0f, 2.0f) - 1.0f));
  float m = v - c;
  float rf, gf, bf;
  if (hue < 60)       { rf = c; gf = x; bf = 0; }
  else if (hue < 120) { rf = x; gf = c; bf = 0; }
  else if (hue < 180) { rf = 0; gf = c; bf = x; }
  else if (hue < 240) { rf = 0; gf = x; bf = c; }
  else if (hue < 300) { rf = x; gf = 0; bf = c; }
  else                { rf = c; gf = 0; bf = x; }
  r = toU8((rf + m) * 255.0f);
  g = toU8((gf + m) * 255.0f);
  b = toU8((bf + m) * 255.0f);
}

// Output hue 0..359, saturation/value 0..255
static inline void rgbToHsv(uint8_t r, uint8_t g, uint8_t b,
                            uint16_t &hue, uint8_t &saturation, uint8_t &value) {
  float rf = (float)r / 255.0f, gf = (float)g / 255.0f, bf = (float)b / 255.0f;
  float maxV = fmaxf(fmaxf(rf, gf), bf);
  float minV = fminf(fminf(rf, gf), bf);
  float delta = maxV - minV;
  value = toU8(maxV * 255.0f);
  hue = 0;
  saturation = 0;
  if (maxV < 0.0001f) return;
  saturation = toU8((delta / maxV) * 255.0f);
  if (delta < 0.0001f) return;
  float h;
  if (maxV == rf)      h = 60.0f * fmodf((gf - bf) / delta + 6.0f, 6.0f);
  else if (maxV == gf) h = 60.0f * ((bf - rf) / delta + 2.0f);
  else                 h = 60.0f * ((rf - gf) / delta + 4.0f);
  if (!(h >= 0.0f) || h >= 360.0f) h = 0.0f;
  hue = (uint16_t)h;
}

// Blend through HSV space (shortest way round the hue circle). t is 0..1.
static inline void interpolateColorHSV(const uint8_t c1[3], const uint8_t c2[3], float t,
                                       uint8_t out[3]) {
  if (!(t > 0.0f)) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  uint16_t h1, h2;
  uint8_t s1, s2, v1, v2;
  rgbToHsv(c1[0], c1[1], c1[2], h1, s1, v1);
  rgbToHsv(c2[0], c2[1], c2[2], h2, s2, v2);
  float hd = (float)h2 - (float)h1;
  if (hd > 180.0f) hd -= 360.0f;
  if (hd < -180.0f) hd += 360.0f;
  float h = (float)h1 + hd * t;
  if (h < 0.0f) h += 360.0f;
  if (!(h >= 0.0f) || h >= 360.0f) h = 0.0f;
  float s = (float)s1 + ((float)s2 - (float)s1) * t;
  float v = (float)v1 + ((float)v2 - (float)v1) * t;
  hsvToRgb((uint16_t)h, toU8(s), toU8(v), out[0], out[1], out[2]);
}

// Straight RGB crossfade. t is 0..1.
static inline void interpolateColorRGB(const uint8_t c1[3], const uint8_t c2[3], float t,
                                       uint8_t out[3]) {
  if (!(t > 0.0f)) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  for (int c = 0; c < 3; ++c) {
    float a = (float)c1[c], b = (float)c2[c];
    out[c] = toU8(a + (b - a) * t + 0.5f);
  }
}
