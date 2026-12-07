// config.h - compile-time configuration shared by the firmware and the host tests.
// Pure C++ (no Arduino headers) so it can be compiled on a PC.
#pragma once
#include <stdint.h>

#define FW_VERSION "2.3.0"

// ---------------------------------------------------------------- pins (ESP32-C3)
// NOTE: GPIO2, GPIO8 and GPIO9 are boot-strapping pins on the C3. GPIO9 held LOW
// at a power-on/brownout reset puts the chip in ROM download mode (it will sit
// there forever, LEDs frozen). The LED data line lives on GPIO9 in this PCB, so
// the strip must never pull DIN low while the MCU resets.
#define NEO_PIN      9
#define I2S_WS_PIN   7
#define I2S_SCK_PIN  6
#define I2S_SD_PIN   10
#define BUTTON_PIN   2

// The mode button is OFF by default: on this board LED power sag couples into
// the pin and produced phantom presses (see docs/AUDIT.md, finding C1).
// Set to 1 only with a hardware RC filter / external pull-up on the pin.
#define BUTTON_ENABLED      0
#define BUTTON_HOLD_MS      60    // pin must read pressed this long, continuously
#define BUTTON_LOCKOUT_MS   1500  // minimum time between accepted presses

// ---------------------------------------------------------------- strip
#define MAX_PIXELS          500
#define DEFAULT_PIXELS      120

// ---------------------------------------------------------------- timing
#define MODE_SWITCH_RED_MS        1000u
#define SELF_TEST_MS              1500u
#define RESHUFFLE_INTERVAL_MS     10000u
#define SETTINGS_COMMIT_DELAY_MS  1500u    // coalesce flash writes
#define WIFI_RETRY_INTERVAL_MS    60000u
#define LOOP_WDT_TIMEOUT_MS       15000u
#define OTA_STALL_TIMEOUT_MS      30000u   // abandon an update that stops making progress
#define STABLE_UPTIME_MS          60000u   // uptime after which a boot counts as "good"
#define SAFE_MODE_CRASH_COUNT     3        // consecutive early crashes before safe mode
#define SAFE_MODE_RETRY_MS        600000u  // safe mode retries the saved mode after 10 min

// ---------------------------------------------------------------- audio
#define AUDIO_READ_TIMEOUT_MS     200u
#define AUDIO_MAX_CONSEC_ERRORS   10
#define AUDIO_RESTART_BACKOFF_MS  1000u

// ---------------------------------------------------------------- pixel stream
#define STREAM_UDP_PORT           4210     // pixelstream.h packets, accepted only in MODE_STREAM
#define STREAM_RETRY_MS           1000u    // socket could not be opened: try again this often
#define STREAM_REFRESH_MS         250u     // re-send the held frame so a glitched pixel heals
#define STREAM_MAX_PACKETS_PER_LOOP 8      // bound on the work done in one loop() pass

// ---------------------------------------------------------------- modes
enum Mode : uint8_t {
  MODE_OFF = 0,
  MODE_COLOR_ORGAN = 1,
  MODE_CYCLER = 2,
  // 3 was PIXEL_CHASE (removed in 2.2; the number stays reserved so saved modes keep their meaning)
  MODE_SINGLE_COLOR = 4,
  // 5 was RANDOM_COLOR_ORGAN (folded into COLOR_ORGAN's layout setting in 2.2; a saved 5 migrates)
  MODE_ROOFLINE = 6,          // one pick per axis (roofline.h)
  MODE_ROOFLINE_SHOW = 7,     // rotates through the built-in scenes
  MODE_STREAM = 8,            // a PC paints the strip over UDP (pixelstream.h); never saved
  MODE_COUNT
};

static inline bool modeIsAudio(uint8_t m) {
  return m == MODE_COLOR_ORGAN;
}

static inline bool modeExists(uint8_t m) {
  return m < MODE_COUNT && m != 3 && m != 5;
}

// Modes that may be stored as the mode to restore at boot. The stream mode shows
// nothing until a PC sends to it, so a power cut must not come back up in it.
static inline bool modeIsSavable(uint8_t m) {
  return modeExists(m) && m != MODE_STREAM;
}

static inline Mode modeNext(uint8_t m) {
  for (int guard = 0; guard < MODE_COUNT; ++guard) {
    m = (uint8_t)((m + 1u < MODE_COUNT) ? (m + 1u) : 0u);
    if (modeExists(m)) return (Mode)m;
  }
  return MODE_OFF;
}
