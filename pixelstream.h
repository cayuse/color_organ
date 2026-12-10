// pixelstream.h - packet format of the pixel stream mode (pure C++, tested on the PC).
//
// A PC paints the strip by sending UDP datagrams to the device. One datagram is
// one packet; nothing is carried over between packets, so a lost or mangled one
// costs that packet only and can never leave the decoder half-way through a frame.
//
//   offset  size  field
//   0       2     start flag  'L' 'X'
//   2       1     flags       bit0 SHOW  = put the frame on the LEDs after this packet
//                             bit1 CLEAR = black the whole strip before applying it
//                             bit2 RAW   = the entries are single pixels, not runs (below)
//                             (other bits must be 0)
//   3       2     first pixel this packet paints (little-endian)
//   5       2     number of entries that follow (little-endian, 0 is allowed)
//   7       4*N   entries - runs:        count (1..255), red, green, blue
//                           RAW pixels:  red, green, blue, intensity
//   7+4*N   2     end flag    'X' 'L'
//
// A run paints `count` consecutive pixels one colour, so "200 red" is 4 bytes and
// 500 different colours are 2000. That is more than one datagram should carry,
// which is what the first-pixel field is for: send the frame as several packets
// and set SHOW on the last one only. Pixels past the end of the strip are ignored.
//
// A RAW packet carries one entry per pixel instead: the colour and an intensity
// (255 = the colour as given, 0 = off) that the device multiplies in, so a sender
// can fade a pixel without touching its colour. Entries are the same size either
// way, so one datagram holds up to 365 raw pixels; a longer strip takes two.
//
// A packet is checked completely (flags, declared length against the real
// length, both markers, no zero-length run) before a single pixel is touched.
#pragma once
#include <stddef.h>
#include <stdint.h>

#include "colorutil.h"

namespace pixelstream {

const uint8_t START0 = 'L', START1 = 'X';
const uint8_t END0 = 'X', END1 = 'L';
const uint8_t FLAG_SHOW = 0x01;
const uint8_t FLAG_CLEAR = 0x02;
const uint8_t FLAG_RAW = 0x04;
const uint8_t FLAG_KNOWN = FLAG_SHOW | FLAG_CLEAR | FLAG_RAW;

const size_t HEADER_SIZE = 7;
const size_t RUN_SIZE = 4;
const size_t TRAILER_SIZE = 2;
// Largest UDP payload that fits one un-fragmented Ethernet/WiFi frame.
const size_t MAX_PACKET = 1472;
const int MAX_RUNS = (int)((MAX_PACKET - HEADER_SIZE - TRAILER_SIZE) / RUN_SIZE);   // 365

enum Result : uint8_t {
  OK = 0,
  ERR_SHORT,     // not even a header and an end flag
  ERR_START,     // start flag missing
  ERR_FLAGS,     // a flag bit this firmware does not know
  ERR_LENGTH,    // declared entry count does not match the datagram length, or over MAX_PACKET
  ERR_END,       // end flag missing
  ERR_RUN,       // a run of zero pixels
  RESULT_COUNT
};

struct Header {
  uint8_t  flags;
  uint16_t first;
  uint16_t runs;   // entries: runs, or single pixels in a RAW packet
};

// Validate a whole datagram. Only when this returns OK may apply() be called.
static inline Result parse(const uint8_t *p, size_t len, Header &h) {
  h.flags = 0;
  h.first = 0;
  h.runs = 0;
  if (p == nullptr || len < HEADER_SIZE + TRAILER_SIZE) return ERR_SHORT;
  if (len > MAX_PACKET) return ERR_LENGTH;   // also catches a datagram the receive buffer cut short
  if (p[0] != START0 || p[1] != START1) return ERR_START;
  if ((p[2] & (uint8_t)~FLAG_KNOWN) != 0) return ERR_FLAGS;
  const size_t runs = (size_t)p[5] | ((size_t)p[6] << 8);
  if (len != HEADER_SIZE + runs * RUN_SIZE + TRAILER_SIZE) return ERR_LENGTH;
  if (p[len - 2] != END0 || p[len - 1] != END1) return ERR_END;
  if ((p[2] & FLAG_RAW) == 0) {              // in a RAW packet that byte is a red value: 0 is fine
    for (size_t r = 0; r < runs; ++r) {
      if (p[HEADER_SIZE + r * RUN_SIZE] == 0) return ERR_RUN;
    }
  }
  h.flags = p[2];
  h.first = (uint16_t)(p[3] | ((uint16_t)p[4] << 8));
  h.runs = (uint16_t)runs;
  return OK;
}

// Paint a packet that parse() accepted. set(i, r, g, b) is called only with
// 0 <= i < totalPixels; in a RAW packet the colour it gets is already scaled by
// the pixel's intensity. Returns how many pixels the packet painted on the strip
// (the CLEAR pass is not counted).
template <typename SetPixel>
static inline int apply(const uint8_t *p, const Header &h, int totalPixels, SetPixel set) {
  if (p == nullptr || totalPixels <= 0) return 0;
  if (h.flags & FLAG_CLEAR) {
    for (int i = 0; i < totalPixels; ++i) set(i, (uint8_t)0, (uint8_t)0, (uint8_t)0);
  }
  int painted = 0;
  int pos = h.first;
  if (h.flags & FLAG_RAW) {
    for (int r = 0; r < (int)h.runs && pos < totalPixels; ++r, ++pos) {
      const uint8_t *px = p + HEADER_SIZE + (size_t)r * RUN_SIZE;
      set(pos, scale8(px[0], px[3]), scale8(px[1], px[3]), scale8(px[2], px[3]));
      ++painted;
    }
    return painted;
  }
  for (int r = 0; r < (int)h.runs && pos < totalPixels; ++r) {
    const uint8_t *run = p + HEADER_SIZE + (size_t)r * RUN_SIZE;
    for (int k = 0; k < (int)run[0] && pos < totalPixels; ++k, ++pos) {
      set(pos, run[1], run[2], run[3]);
      ++painted;
    }
  }
  return painted;
}

}  // namespace pixelstream
