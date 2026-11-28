// layout.h - maps the 4 band levels onto the strip (color organ mode).
// Pure C++ / host-testable: the strip is reached only through a setPixel
// callback, so the tests can run every configuration against a bounds-checking
// fake and prove no index ever leaves [0, totalPixels).
#pragma once
#include <math.h>
#include <stdint.h>
#include "colorutil.h"
#include "config.h"
#include "dsp.h"

struct OrganLayout {
  uint16_t totalPixels;      // 1..MAX_PIXELS
  uint8_t  pixelsPerChannel; // 1..60 (requested; auto-fitted to the strip)
  uint8_t  repeats;          // 1..10
  bool     colorMirrored;    // a,b,c,d,d,c,b,a  vs  a,b,c,d,a,b,c,d
  bool     motionMirrored;   // VU grows from both ends vs from the start
  bool     visualVU;         // VU meter vs whole-band dimming
  uint8_t  brightness;       // global 0..255
  const uint8_t (*bandColor)[3];
};

constexpr float LED_GAMMA = 2.0f;

// Collect the strip indices that belong to band b, in strip order per repeat.
// Returns the count (<= MAX_PIXELS). `out` must hold MAX_PIXELS entries.
static inline int organBandPixels(const OrganLayout &c, int b, int pixelsPerChannel,
                                  uint16_t *out) {
  const int total = c.totalPixels;
  const int repeats = c.repeats;
  const int perRepeat = dsp::NUM_BANDS * pixelsPerChannel;
  int count = 0;

  if (c.colorMirrored) {
    const int forward = (repeats + 1) / 2;
    for (int r = 0; r < forward; ++r) {
      int start = r * perRepeat + b * pixelsPerChannel;
      int end = start + pixelsPerChannel;
      if (end > total) end = total;
      for (int i = start; i < end && count < MAX_PIXELS; ++i) out[count++] = (uint16_t)i;
    }
    const int mirrored = repeats - forward;
    for (int r = 0; r < mirrored; ++r) {
      int base = total - (r + 1) * perRepeat;
      int start = base + (dsp::NUM_BANDS - 1 - b) * pixelsPerChannel;
      int end = start + pixelsPerChannel;
      if (start < 0) start = 0;
      if (end > total) end = total;
      for (int i = start; i < end && count < MAX_PIXELS; ++i) out[count++] = (uint16_t)i;
    }
  } else {
    for (int r = 0; r < repeats; ++r) {
      int start = r * perRepeat + b * pixelsPerChannel;
      int end = start + pixelsPerChannel;
      if (end > total) end = total;
      for (int i = start; i < end && count < MAX_PIXELS; ++i) out[count++] = (uint16_t)i;
    }
  }
  return count;
}

// Draw one frame. The caller must have cleared the strip buffer first (pixels
// this function does not touch are meant to be off) and calls show() after.
//   setPixel(int index, uint8_t r, uint8_t g, uint8_t b)
//   scratch: caller-owned work buffer of MAX_PIXELS entries (kept off the stack:
//            the loop task has 8 KB and this used to burn 2 KB of it per call).
template <class SetPixel>
static inline void renderColorOrgan(const OrganLayout &cin, const float level[dsp::NUM_BANDS],
                                    uint16_t *scratch, SetPixel &&setPixel) {
  OrganLayout c = cin;
  if (c.totalPixels < 1) return;
  if (c.totalPixels > MAX_PIXELS) c.totalPixels = MAX_PIXELS;
  if (c.repeats < 1) c.repeats = 1;
  if (c.repeats > 10) c.repeats = 10;
  int ppc = c.pixelsPerChannel;
  if (ppc < 1) ppc = 1;
  if (ppc > 60) ppc = 60;

  // Auto-fit: if the requested pattern does not exactly cover the strip,
  // keep the repeat count and stretch/shrink the channel width to fill it.
  if (c.repeats * dsp::NUM_BANDS * ppc != c.totalPixels) {
    ppc = c.totalPixels / (c.repeats * dsp::NUM_BANDS);
    if (ppc < 1) ppc = 1;
  }
  const int total = c.totalPixels;

  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    const float lvl = dsp::clamp01(level[b]);
    const int count = organBandPixels(c, b, ppc, scratch);

    if (!c.visualVU) {
      // Dimming: every pixel of the band gets the band colour at one brightness.
      float bright = powf(lvl, LED_GAMMA) * (float)c.brightness;   // 0..255
      uint8_t r = toU8(c.bandColor[b][0] * bright / 255.0f);
      uint8_t g = toU8(c.bandColor[b][1] * bright / 255.0f);
      uint8_t bl = toU8(c.bandColor[b][2] * bright / 255.0f);
      for (int i = 0; i < count; ++i) setPixel((int)scratch[i], r, g, bl);
      continue;
    }

    // VU meter: full-colour pixels, how many are lit follows the level.
    int numLit = (int)(lvl * (float)ppc);
    if (numLit < 0) numLit = 0;
    if (numLit > ppc) numLit = ppc;
    const uint8_t r = scale8(c.bandColor[b][0], c.brightness);
    const uint8_t g = scale8(c.bandColor[b][1], c.brightness);
    const uint8_t bl = scale8(c.bandColor[b][2], c.brightness);

    for (int rep = 0; rep < c.repeats; ++rep) {
      const int first = rep * ppc;
      int last = first + ppc - 1;                 // inclusive
      if (last > count - 1) last = count - 1;
      if (first > last) break;                    // this repeat was clipped away

      for (int i = 0; i < numLit && first + i <= last; ++i) {
        int px = scratch[first + i];
        if (px < total) setPixel(px, r, g, bl);
      }
      if (c.motionMirrored && numLit > 0) {
        int fromEnd = numLit;
        if (numLit * 2 > ppc) fromEnd = ppc - numLit;   // halves have met
        for (int i = 0; i < fromEnd && last - i >= first; ++i) {
          int px = scratch[last - i];
          if (px < total) setPixel(px, r, g, bl);
        }
      }
      // Unlit pixels stay at the cleared (off) value.
    }
  }
}
