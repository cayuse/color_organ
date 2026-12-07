// settings.h - persistent settings: one struct + a byte-exact (de)serializer.
// Pure C++ / host-testable.
//
// The byte layout is the one the v1 firmware wrote, so upgrading keeps every
// saved setting. RULES for changing it:
//   * never move or reuse an existing offset;
//   * new fields go at the next free offset (>= SETTINGS_IMAGE_SIZE grows);
//   * every field is range-checked on load and falls back to its default,
//     so garbage or a blob from an older layout can never produce an
//     out-of-range value in RAM.
#pragma once
#include <stdint.h>
#include <string.h>
#include "config.h"
#include "cycler.h"
#include "dsp.h"
#include "layout.h"
#include "roofline.h"

#define SETTINGS_MAGIC        0xABCEu
#define SETTINGS_IMAGE_SIZE   96      // bytes of the EEPROM image this file owns
#define EEPROM_SIZE           512     // size of the NVS blob (unchanged from v1)

// Offsets inside the image. Gaps are legacy bytes that are preserved untouched.
enum : uint8_t {
  SO_MAGIC          = 0,   // u16 LE
  SO_MODE           = 2,
  SO_BRIGHTNESS     = 3,
  SO_COLOR_ORDER    = 4,
  SO_BAND_COLORS    = 5,   // 4 x RGB
  SO_ORGAN          = 17,  // ppc, repeats, colorMode, visualMode, motionMode
  SO_CYCLER         = 22,  // speed, (legacy), pixels u16, style, density, dir,
                           // numColors, pixelsPerSeg, 5 x RGB (31..45), blend (46)
  SO_SINGLE         = 48,  // r, g, b, (legacy), pixels u16
  SO_RANDOM_LEGACY  = 54,  // u16, unused
  SO_CHASE          = 56,  // legacy pixel chase (removed in 2.2): 6 bytes preserved untouched
  SO_TOTAL_PIXELS   = 62,  // u16 LE
  SO_ORGAN_BANDS    = 64,  // band tuning mode (v2.1; 0 = adaptive so older images get the new default)
  SO_ROOF           = 65,  // v2.2: source, colorMotion, brightMotion, direction, overlay, numColors,
                           //       dots, gap, spacing, speed, amount (65..75), 5 x RGB (76..90)
  SO_ROOF_SHOW      = 91,  // dwell s, mask u16 LE (91..93)
  SO_ORGAN_LAYOUT   = 94,  // v2.2: 0 = block layout, 1 = random pixels (was mode 5)
  SO_ROOF_COPIES    = 95   // v2.3: copies of the travelling motion (0 in older images = 1)
};

enum : uint8_t { COLOR_ORDER_GRB = 0, COLOR_ORDER_RGB = 1 };
enum : uint8_t { COLOR_MIRRORED = 0, COLOR_CONTINUOUS = 1 };
enum : uint8_t { VISUAL_DIMMING = 0, VISUAL_VU = 1 };
enum : uint8_t { MOTION_FORWARD = 0, MOTION_MIRRORED = 1 };
enum : uint8_t { BANDS_ADAPTIVE = 0, BANDS_FIXED = 1 };

struct Settings {
  uint8_t  mode;                 // Mode to run (and to restore at boot)
  uint8_t  brightness;           // global 0..255
  uint8_t  colorOrder;           // COLOR_ORDER_*
  uint16_t totalPixels;          // 1..MAX_PIXELS
  uint8_t  bandColor[dsp::NUM_BANDS][3];

  uint8_t  organPixelsPerChannel;  // 1..ORGAN_MAX_PPC
  uint8_t  organRepeats;           // 1..10
  uint8_t  organColorMode;         // COLOR_*
  uint8_t  organVisualMode;        // VISUAL_*
  uint8_t  organMotionMode;        // MOTION_*
  uint8_t  organBandMode;          // BANDS_*
  uint8_t  organLayoutRandom;      // 0 = layout.h blocks, 1 = every pixel a random band, reshuffled

  uint8_t  roofSource, roofColorMotion, roofBrightMotion, roofDirection, roofOverlay;   // roofline::*
  uint8_t  roofNumColors;          // 1..5
  uint8_t  roofColor[roofline::MAX_COLORS][3];
  uint8_t  roofDots, roofGap, roofSpacing, roofSpeed, roofAmount;
  uint8_t  roofCopies;             // 1..roofline::MAX_COPIES
  uint8_t  roofShowDwellS;         // 5..240 s per scene
  uint16_t roofShowMask;           // bit per scene; 0 = all

  uint8_t  cyclerSpeed;            // 25..150 ms per step
  uint16_t cyclerPixels;           // stored for compatibility; cycler uses the whole strip
  uint8_t  cyclerStyle;            // 0..4
  uint8_t  cyclerDensity;          // 10..200
  int8_t   cyclerDirection;        // +1 / -1
  uint8_t  gradientNumColors;      // 2..5
  uint8_t  gradientPixelsPerSegment;  // 0..20 (stored, currently unused)
  uint8_t  gradientColors[CYCLER_MAX_GRADIENT_COLORS][3];
  uint8_t  gradientBlendMode;      // GRADIENT_BLEND_*

  uint8_t  singleColor[3];
  uint16_t singlePixels;           // stored for compatibility

};

static const uint8_t BAND_COLOR_DEFAULT[dsp::NUM_BANDS][3] = {
  {255, 0, 0}, {96, 255, 64}, {0, 0, 255}, {136, 25, 245}
};

static inline void settingsDefaults(Settings &s) {
  memset(&s, 0, sizeof(s));
  s.mode = MODE_OFF;
  s.brightness = 255;
  s.colorOrder = COLOR_ORDER_GRB;
  s.totalPixels = DEFAULT_PIXELS;
  memcpy(s.bandColor, BAND_COLOR_DEFAULT, sizeof(s.bandColor));
  s.organPixelsPerChannel = 15;
  s.organRepeats = 2;
  s.organColorMode = COLOR_MIRRORED;
  s.organVisualMode = VISUAL_DIMMING;
  s.organMotionMode = MOTION_MIRRORED;
  s.organBandMode = BANDS_ADAPTIVE;
  s.organLayoutRandom = 0;
  s.roofSource = roofline::SRC_BLOCKS;
  s.roofColorMotion = roofline::CM_FIXED;
  s.roofBrightMotion = roofline::BM_STEADY;
  s.roofDirection = roofline::DIR_FORWARD;
  s.roofOverlay = roofline::OV_TWINKLE;
  s.roofNumColors = 2;
  static const uint8_t roofPal[roofline::MAX_COLORS][3] = {
    {255, 0, 0}, {0, 255, 0}, {255, 255, 255}, {0, 60, 255}, {255, 160, 0}
  };
  memcpy(s.roofColor, roofPal, sizeof(s.roofColor));
  s.roofDots = 5; s.roofGap = 0; s.roofSpacing = 1; s.roofSpeed = 50; s.roofAmount = 40;
  s.roofCopies = 1;
  s.roofShowDwellS = 30;
  s.roofShowMask = 0x3FFF;
  s.cyclerSpeed = 50;
  s.cyclerPixels = DEFAULT_PIXELS;
  s.cyclerStyle = 0;
  s.cyclerDensity = 80;
  s.cyclerDirection = 1;
  s.gradientNumColors = 2;
  s.gradientPixelsPerSegment = 8;
  static const uint8_t grad[CYCLER_MAX_GRADIENT_COLORS][3] = {
    {0, 0, 128}, {0, 200, 200}, {255, 0, 0}, {0, 255, 0}, {255, 0, 255}
  };
  memcpy(s.gradientColors, grad, sizeof(s.gradientColors));
  s.gradientBlendMode = GRADIENT_BLEND_HSV;
  s.singleColor[0] = 255; s.singleColor[1] = 0; s.singleColor[2] = 0;
  s.singlePixels = DEFAULT_PIXELS;
}

// The roofline mode's view of the settings. totalPixels/brightness are filled
// by the caller (they are global settings).
static inline void settingsRoofConfig(const Settings &s, roofline::Config &c) {
  c.totalPixels = s.totalPixels;
  c.source = s.roofSource; c.colorMotion = s.roofColorMotion; c.brightMotion = s.roofBrightMotion;
  c.direction = s.roofDirection; c.overlay = s.roofOverlay;
  c.numColors = s.roofNumColors;
  memcpy(c.color, s.roofColor, sizeof(c.color));
  c.dots = s.roofDots; c.gap = s.roofGap; c.spacing = s.roofSpacing; c.speed = s.roofSpeed; c.amount = s.roofAmount;
  c.copies = s.roofCopies;
  c.brightness = s.brightness;
}

static inline uint16_t rdU16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static inline void wrU16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)(v >> 8); }

// Force every field into its legal range. Safe to call on any bit pattern.
static inline void settingsSanitize(Settings &s) {
  Settings d;
  settingsDefaults(d);
  if (s.mode == 5) { s.mode = MODE_COLOR_ORGAN; s.organLayoutRandom = 1; }   // 2.1's Random Color Organ
  if (!modeIsSavable(s.mode)) s.mode = d.mode;
  if (s.organLayoutRandom > 1) s.organLayoutRandom = d.organLayoutRandom;
  if (s.colorOrder > COLOR_ORDER_RGB) s.colorOrder = d.colorOrder;
  if (s.totalPixels < 1 || s.totalPixels > MAX_PIXELS) s.totalPixels = d.totalPixels;
  if (s.organPixelsPerChannel < 1 || s.organPixelsPerChannel > ORGAN_MAX_PPC) s.organPixelsPerChannel = d.organPixelsPerChannel;
  if (s.organRepeats < 1 || s.organRepeats > ORGAN_MAX_REPEATS) s.organRepeats = d.organRepeats;
  if (s.organColorMode > COLOR_CONTINUOUS) s.organColorMode = d.organColorMode;
  if (s.organVisualMode > VISUAL_VU) s.organVisualMode = d.organVisualMode;
  if (s.organMotionMode > MOTION_MIRRORED) s.organMotionMode = d.organMotionMode;
  if (s.organBandMode > BANDS_FIXED) s.organBandMode = d.organBandMode;
  // an image from 2.2 or older never wrote this byte (0x00 or 0xFF): one copy, not a clamp to 16
  if (s.roofCopies < 1 || s.roofCopies > roofline::MAX_COPIES) s.roofCopies = d.roofCopies;
  {
    roofline::Config c;
    settingsRoofConfig(s, c);
    roofline::sanitize(c);
    s.roofSource = c.source; s.roofColorMotion = c.colorMotion; s.roofBrightMotion = c.brightMotion;
    s.roofDirection = c.direction; s.roofOverlay = c.overlay; s.roofNumColors = c.numColors;
    s.roofDots = c.dots; s.roofGap = c.gap; s.roofSpacing = c.spacing; s.roofSpeed = c.speed; s.roofAmount = c.amount;
    s.roofCopies = c.copies;
  }
  if (s.roofShowDwellS < 5 || s.roofShowDwellS > 240) s.roofShowDwellS = d.roofShowDwellS;
  s.roofShowMask &= (uint16_t)((1u << roofline::SCENE_COUNT) - 1u);
  if (s.roofShowMask == 0) s.roofShowMask = d.roofShowMask;
  if (s.cyclerSpeed < 25 || s.cyclerSpeed > 150) s.cyclerSpeed = d.cyclerSpeed;
  if (s.cyclerPixels < 1 || s.cyclerPixels > MAX_PIXELS) s.cyclerPixels = d.cyclerPixels;
  if (s.cyclerStyle > 4) s.cyclerStyle = d.cyclerStyle;
  if (s.cyclerDensity < 10 || s.cyclerDensity > 200) s.cyclerDensity = d.cyclerDensity;
  if (s.cyclerDirection != 1 && s.cyclerDirection != -1) s.cyclerDirection = d.cyclerDirection;
  if (s.gradientNumColors < 2 || s.gradientNumColors > CYCLER_MAX_GRADIENT_COLORS) s.gradientNumColors = d.gradientNumColors;
  if (s.gradientPixelsPerSegment > 20) s.gradientPixelsPerSegment = d.gradientPixelsPerSegment;
  if (s.gradientBlendMode > GRADIENT_BLEND_RGB) s.gradientBlendMode = d.gradientBlendMode;
  if (s.singlePixels < 1 || s.singlePixels > MAX_PIXELS) s.singlePixels = d.singlePixels;
}

// Decode an image. Returns false (and leaves defaults in `s`) if the image has
// never been written. `img` must hold SETTINGS_IMAGE_SIZE bytes.
static inline bool settingsDecode(const uint8_t *img, Settings &s) {
  settingsDefaults(s);
  if (rdU16(img + SO_MAGIC) != SETTINGS_MAGIC) return false;

  s.mode = img[SO_MODE];
  s.brightness = img[SO_BRIGHTNESS];
  s.colorOrder = img[SO_COLOR_ORDER];
  s.totalPixels = rdU16(img + SO_TOTAL_PIXELS);
  memcpy(s.bandColor, img + SO_BAND_COLORS, sizeof(s.bandColor));

  s.organPixelsPerChannel = img[SO_ORGAN + 0];
  s.organRepeats = img[SO_ORGAN + 1];
  s.organColorMode = img[SO_ORGAN + 2];
  s.organVisualMode = img[SO_ORGAN + 3];
  s.organMotionMode = img[SO_ORGAN + 4];
  s.organBandMode = img[SO_ORGAN_BANDS];
  // The roofline block (v2.2) is only read if it was ever written: an image
  // from an older firmware has 0x00/0xFF there, which must not decode as
  // "single colour, black". numColors is the marker (always 1..5 once written).
  if (img[SO_ROOF + 5] >= 1 && img[SO_ROOF + 5] <= roofline::MAX_COLORS) {
  s.roofSource = img[SO_ROOF + 0]; s.roofColorMotion = img[SO_ROOF + 1]; s.roofBrightMotion = img[SO_ROOF + 2];
  s.roofDirection = img[SO_ROOF + 3]; s.roofOverlay = img[SO_ROOF + 4]; s.roofNumColors = img[SO_ROOF + 5];
  s.roofDots = img[SO_ROOF + 6]; s.roofGap = img[SO_ROOF + 7]; s.roofSpacing = img[SO_ROOF + 8];
  s.roofSpeed = img[SO_ROOF + 9]; s.roofAmount = img[SO_ROOF + 10];
  memcpy(s.roofColor, img + SO_ROOF + 11, sizeof(s.roofColor));
  s.roofShowDwellS = img[SO_ROOF_SHOW + 0];
  s.roofShowMask = rdU16(img + SO_ROOF_SHOW + 1);
  }
  s.organLayoutRandom = img[SO_ORGAN_LAYOUT];
  s.roofCopies = img[SO_ROOF_COPIES];      // never written by 2.2 and older: sanitised to 1

  s.cyclerSpeed = img[SO_CYCLER + 0];
  s.cyclerPixels = rdU16(img + SO_CYCLER + 2);
  s.cyclerStyle = img[SO_CYCLER + 4];
  s.cyclerDensity = img[SO_CYCLER + 5];
  s.cyclerDirection = (int8_t)img[SO_CYCLER + 6];
  s.gradientNumColors = img[SO_CYCLER + 7];
  s.gradientPixelsPerSegment = img[SO_CYCLER + 8];
  memcpy(s.gradientColors, img + SO_CYCLER + 9, sizeof(s.gradientColors));
  s.gradientBlendMode = img[SO_CYCLER + 24];

  memcpy(s.singleColor, img + SO_SINGLE, 3);
  s.singlePixels = rdU16(img + SO_SINGLE + 4);


  settingsSanitize(s);
  return true;
}

// Encode into an existing image; bytes this file does not own are left alone.
static inline void settingsEncode(const Settings &s, uint8_t *img) {
  wrU16(img + SO_MAGIC, SETTINGS_MAGIC);
  img[SO_MODE] = s.mode;
  img[SO_BRIGHTNESS] = s.brightness;
  img[SO_COLOR_ORDER] = s.colorOrder;
  wrU16(img + SO_TOTAL_PIXELS, s.totalPixels);
  memcpy(img + SO_BAND_COLORS, s.bandColor, sizeof(s.bandColor));

  img[SO_ORGAN + 0] = s.organPixelsPerChannel;
  img[SO_ORGAN + 1] = s.organRepeats;
  img[SO_ORGAN + 2] = s.organColorMode;
  img[SO_ORGAN + 3] = s.organVisualMode;
  img[SO_ORGAN + 4] = s.organMotionMode;
  img[SO_ORGAN_BANDS] = s.organBandMode;
  img[SO_ROOF + 0] = s.roofSource; img[SO_ROOF + 1] = s.roofColorMotion; img[SO_ROOF + 2] = s.roofBrightMotion;
  img[SO_ROOF + 3] = s.roofDirection; img[SO_ROOF + 4] = s.roofOverlay; img[SO_ROOF + 5] = s.roofNumColors;
  img[SO_ROOF + 6] = s.roofDots; img[SO_ROOF + 7] = s.roofGap; img[SO_ROOF + 8] = s.roofSpacing;
  img[SO_ROOF + 9] = s.roofSpeed; img[SO_ROOF + 10] = s.roofAmount;
  memcpy(img + SO_ROOF + 11, s.roofColor, sizeof(s.roofColor));
  img[SO_ROOF_SHOW + 0] = s.roofShowDwellS;
  wrU16(img + SO_ROOF_SHOW + 1, s.roofShowMask);
  img[SO_ORGAN_LAYOUT] = s.organLayoutRandom;
  img[SO_ROOF_COPIES] = s.roofCopies;

  img[SO_CYCLER + 0] = s.cyclerSpeed;
  wrU16(img + SO_CYCLER + 2, s.cyclerPixels);
  img[SO_CYCLER + 4] = s.cyclerStyle;
  img[SO_CYCLER + 5] = s.cyclerDensity;
  img[SO_CYCLER + 6] = (uint8_t)s.cyclerDirection;
  img[SO_CYCLER + 7] = s.gradientNumColors;
  img[SO_CYCLER + 8] = s.gradientPixelsPerSegment;
  memcpy(img + SO_CYCLER + 9, s.gradientColors, sizeof(s.gradientColors));
  img[SO_CYCLER + 24] = s.gradientBlendMode;

  memcpy(img + SO_SINGLE, s.singleColor, 3);
  wrU16(img + SO_SINGLE + 4, s.singlePixels);

}

// Compile-time proof that the fields fit and do not overlap the next field.
static_assert(SO_BAND_COLORS + sizeof(((Settings *)0)->bandColor) == SO_ORGAN, "band colours overlap organ config");
static_assert(SO_ORGAN + 5 == SO_CYCLER, "organ config overlaps cycler config");
static_assert(SO_CYCLER + 9 + sizeof(((Settings *)0)->gradientColors) == SO_CYCLER + 24, "gradient colours overlap blend mode");
static_assert(SO_CYCLER + 25 <= SO_SINGLE, "cycler config overlaps single colour");
static_assert(SO_SINGLE + 6 == SO_RANDOM_LEGACY, "single colour overlaps legacy field");
static_assert(SO_TOTAL_PIXELS + 2 == SO_ORGAN_BANDS, "band mode overlaps total pixels");
static_assert(SO_ORGAN_BANDS + 1 == SO_ROOF, "roofline config overlaps band mode");
static_assert(SO_ROOF + 11 + sizeof(((Settings *)0)->roofColor) == SO_ROOF_SHOW, "roofline colours overlap show config");
static_assert(SO_ROOF_SHOW + 3 == SO_ORGAN_LAYOUT, "organ layout overlaps roofline show");
static_assert(SO_ORGAN_LAYOUT + 1 == SO_ROOF_COPIES, "roofline copies overlaps organ layout");
static_assert(SO_ROOF_COPIES + 1 == SETTINGS_IMAGE_SIZE, "image size does not cover roofline copies");
static_assert(SO_CHASE + 6 == SO_TOTAL_PIXELS, "chase config overlaps pixel count");
