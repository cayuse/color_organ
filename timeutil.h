// timeutil.h - wrap-safe timing and a polled button debouncer.
// Pure C++ / host-testable.
//
// millis() is a uint32 that wraps to 0 every 49.7 days. The ONLY correct way to
// test a timeout is unsigned subtraction:
//
//     if ((uint32_t)(now - start) >= interval) ...
//
// which stays right across the wrap. Never compare timestamps directly
// (now > deadline), never store "0" to mean "long ago" - use a flag.
#pragma once
#include <stdint.h>

static inline bool elapsed(uint32_t now, uint32_t start, uint32_t interval) {
  return (uint32_t)(now - start) >= interval;
}

// Polled debouncer. A press is reported once, only after the input has read
// "pressed" on every poll for holdMs, and no more often than lockoutMs.
// Being polled (not edge/interrupt driven) a nanosecond glitch on the pin is
// only ever seen if it happens to coincide with a poll, and even then it
// cannot last holdMs.
struct Debouncer {
  bool     rawLast = false;
  bool     reported = false;      // current press already delivered
  bool     everAccepted = false;
  uint32_t rawSince = 0;
  uint32_t lastAccept = 0;

  bool update(bool pressed, uint32_t now, uint32_t holdMs, uint32_t lockoutMs) {
    if (pressed != rawLast) {
      rawLast = pressed;
      rawSince = now;
      if (!pressed) reported = false;   // released: arm for the next press
      return false;
    }
    if (!pressed || reported) return false;
    if (!elapsed(now, rawSince, holdMs)) return false;
    if (everAccepted && !elapsed(now, lastAccept, lockoutMs)) return false;
    reported = true;
    everAccepted = true;
    lastAccept = now;
    return true;
  }
};
