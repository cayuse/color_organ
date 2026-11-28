// layout.h - maps the 4 band levels onto the strip (color organ mode).
// Pure C++ / host-testable: the strip is reached only through a setPixel
// callback, so the tests can run every configuration against a bounds-checking
// fake and prove no index ever leaves [0, totalPixels).
//
// What the settings mean (and the UI promises):
//   pixelsPerChannel  width of one band's block, in pixels
//   repeats           how many 4-band groups are laid end to end from pixel 0
//   pattern length  = repeats x 4 x pixelsPerChannel
//                     - shorter than the strip: the rest stays dark
//                     - longer than the strip: it is cut off at the end
//   colorMirrored     every second group is reversed:  a b c d | d c b a | a b c d ...
//                     (needs repeats >= 2 to be visible)
//   visualVU          false: the whole block dims with the level
//                     true:  the number of lit pixels follows the level
//   motionMirrored    VU only. false: the bar grows from the block's low end
//                     (from its high end in a reversed group, so a mirrored
//                     layout really is a mirror image). true: it grows from
//                     both ends of the block towards the middle.
// Nothing here is adjusted behind the user's back: v1 silently replaced
// pixelsPerChannel whenever the pattern did not exactly equal the strip length.
#pragma once
#include <math.h>
#include <stdint.h>
#include "colorutil.h"
#include "config.h"
#include "dsp.h"

#define ORGAN_MAX_PPC      125   // 4 x 125 = 500 = MAX_PIXELS with one repeat
#define ORGAN_MAX_REPEATS  10

struct OrganLayout {
  uint16_t totalPixels;      // 1..MAX_PIXELS
  uint8_t  pixelsPerChannel; // 1..ORGAN_MAX_PPC
  uint8_t  repeats;          // 1..ORGAN_MAX_REPEATS
  bool     colorMirrored;
  bool     motionMirrored;
  bool     visualVU;
  uint8_t  brightness;       // global 0..255
  const uint8_t (*bandColor)[3];
};

constexpr float LED_GAMMA = 2.0f;

// Pixels the pattern asks for (may exceed the strip).
static inline int organPatternLength(int pixelsPerChannel, int repeats) {
  return repeats * dsp::NUM_BANDS * pixelsPerChannel;
}

// Draw one frame. The caller must have cleared the strip buffer first (pixels
// this function does not touch are meant to be off) and calls show() after.
//   setPixel(int index, uint8_t r, uint8_t g, uint8_t b)
template <class SetPixel>
static inline void renderColorOrgan(const OrganLayout &c, const float level[dsp::NUM_BANDS],
                                    SetPixel &&setPixel) {
  int total = c.totalPixels;
  if (total < 1) return;
  if (total > MAX_PIXELS) total = MAX_PIXELS;
  int repeats = c.repeats;
  if (repeats < 1) repeats = 1;
  if (repeats > ORGAN_MAX_REPEATS) repeats = ORGAN_MAX_REPEATS;
  int ppc = c.pixelsPerChannel;
  if (ppc < 1) ppc = 1;
  if (ppc > ORGAN_MAX_PPC) ppc = ORGAN_MAX_PPC;

  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    const float lvl = dsp::clamp01(level[b]);
    uint8_t r, g, bl;
    if (c.visualVU) {
      r = scale8(c.bandColor[b][0], c.brightness);
      g = scale8(c.bandColor[b][1], c.brightness);
      bl = scale8(c.bandColor[b][2], c.brightness);
    } else {
      float bright = powf(lvl, LED_GAMMA) * (float)c.brightness;   // 0..255
      r = toU8(c.bandColor[b][0] * bright / 255.0f);
      g = toU8(c.bandColor[b][1] * bright / 255.0f);
      bl = toU8(c.bandColor[b][2] * bright / 255.0f);
    }

    for (int rep = 0; rep < repeats; ++rep) {
      const bool reversed = c.colorMirrored && (rep & 1);
      const int slot = reversed ? (dsp::NUM_BANDS - 1 - b) : b;
      const int start = (rep * dsp::NUM_BANDS + slot) * ppc;
      if (start >= total) continue;                 // this block is off the end of the strip
      int end = start + ppc;                        // exclusive
      if (end > total) end = total;
      const int len = end - start;                  // >= 1

      if (!c.visualVU) {
        for (int i = start; i < end; ++i) setPixel(i, r, g, bl);
        continue;
      }

      int lit = (int)(lvl * (float)len);
      if (lit < 0) lit = 0;
      if (lit > len) lit = len;
      if (c.motionMirrored) {
        const int fromLow = (lit + 1) / 2;          // the two halves add up to exactly `lit`
        const int fromHigh = lit / 2;
        for (int i = 0; i < fromLow; ++i) setPixel(start + i, r, g, bl);
        for (int i = 0; i < fromHigh; ++i) setPixel(end - 1 - i, r, g, bl);
      } else if (reversed) {
        for (int i = 0; i < lit; ++i) setPixel(end - 1 - i, r, g, bl);
      } else {
        for (int i = 0; i < lit; ++i) setPixel(start + i, r, g, bl);
      }
    }
  }
}
