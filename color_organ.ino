// ============================================================================
// ESP32-C3 COLOR ORGAN  -  firmware v2
// ============================================================================
// INMP441 I2S microphone -> FFT -> 4 bands -> WS2812 strip, with a WiFi web UI,
// persistent settings and OTA updates. Designed to run unattended for months.
//
// File map
//   config.h    pins, limits, timing constants, Mode enum
//   dsp.h       audio analysis (pure C++, tested on the PC)
//   layout.h    band levels -> strip pixels (pure C++, tested on the PC)
//   cycler.h    cycler animations (pure C++, tested on the PC)
//   colorutil.h colour math (pure C++, tested on the PC)
//   settings.h  settings struct + EEPROM image codec (pure C++, tested)
//   timeutil.h  wrap-safe timing + button debouncer (pure C++, tested)
//   pixelstream.h  packet format of the pixel stream mode (pure C++, tested)
//   web_ui.h    HTTP pages and handlers
//   this file   hardware glue: strip, I2S, WiFi/OTA, modes, setup/loop
//
// Everything here runs on the single Arduino loop task. There are no other
// tasks and no interrupt handlers of our own, so no locking is needed - keep
// it that way. See docs/FIRMWARE_RULES.md before changing anything.
// ============================================================================

#include <Arduino.h>
#include <Adafruit_NeoPixel.h>

#include "arduinoFFT.h"
#include "driver/i2s_std.h"
#include <WiFi.h>
#include <WebServer.h>
#include <EEPROM.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>
#include <Update.h>
#include <esp_system.h>
#include <esp_task_wdt.h>
#include <esp_timer.h>
#include <esp_partition.h>
#include <esp_flash_partitions.h>
#include <esp_image_format.h>
#include <esp_rom_crc.h>
#include <esp_flash.h>
#include <esp_private/esp_flash_internal.h>   // esp_flash_set_dangerous_write_protection()
#include <lwip/sockets.h>

#include "config.h"
#include "bandtune.h"
#include "roofline.h"
#include "timeutil.h"
#include "colorutil.h"
#include "dsp.h"
#include "cycler.h"
#include "layout.h"
#include "settings.h"
#include "pixelstream.h"
#include "secrets.h"   // WIFI_SSID, WIFI_PASSWORD, OTA_PASSWORD (gitignored)

#define HOSTNAME_BASE "vmini"

// ============================================================================
// GLOBAL STATE
// ============================================================================
Settings cfg;                         // everything that is persisted
WebServer server(80);
Adafruit_NeoPixel *strip = nullptr;   // created once in setup(), never deleted
char g_hostname[16] = HOSTNAME_BASE;

// --- mode state machine
Mode     currentMode = MODE_OFF;      // mode whose renderer is running
Mode     pendingMode = MODE_OFF;      // mode to enter when the red feedback ends
bool     modeSwitching = false;
uint32_t modeSwitchTime = 0;
bool     g_forceDraw = true;          // redraw now, ignoring the frame timer
uint32_t g_lastDraw = 0;
bool     g_safeMode = false;

// --- animation state
uint16_t g_cyclerTime = 0;            // wraps at CYCLER_TIMEBASE_PERIOD
bool     g_reshuffleNow = true;
uint32_t g_lastReshuffle = 0;
int8_t   g_randomMap[MAX_PIXELS];     // pixel -> band, or -1
uint16_t g_scratch[MAX_PIXELS];       // shared work buffer (loop task only)

// --- LED mapper state

// --- audio
i2s_chan_handle_t g_i2sRx = nullptr;
bool     g_audioEnabled = false;
uint8_t  g_audioConsecErrors = 0;
uint32_t g_audioLastRestart = 0;
uint32_t g_audioErrors = 0;
uint32_t g_audioRestarts = 0;
uint32_t g_frames = 0;

float vReal[dsp::N_SAMPLES];
float vImag[dsp::N_SAMPLES];
ArduinoFFT<float> FFT(vReal, vImag, dsp::N_SAMPLES, (float)dsp::SAMPLE_RATE);
dsp::Tables    g_tables;
dsp::DcBlocker g_dc;
dsp::BandState g_bands;
bandtune::State g_tune;      // self-tuning band edges; learned once per power-on, kept across mode changes
roofline::State g_roof;      // roofline shows (per-bulb overlay state, clocks)

// --- pixel stream (MODE_STREAM)
int      g_streamSock = -1;           // UDP socket, open only while the mode runs
bool     g_streamRetryArmed = false;  // an open failed; g_streamLastTry is valid
uint32_t g_streamLastTry = 0;
uint8_t  g_streamBuf[pixelstream::MAX_PACKET + 1];   // +1: an oversized datagram shows up as an illegal length
uint32_t g_streamPackets = 0;         // accepted packets
uint32_t g_streamRejected = 0;        // packets that failed validation
uint32_t g_streamFrames = 0;          // frames put on the LEDs
uint8_t  g_streamLastError = 0;       // pixelstream::Result of the last rejected packet

// --- network
bool     g_netUp = false;
bool     g_netServicesStarted = false;
uint32_t g_netLastPoll = 0;
uint32_t g_wifiLastKick = 0;
uint32_t g_wifiDrops = 0;
uint32_t g_wifiRetries = 0;
bool     g_otaActive = false;
bool     g_otaRecover = false;
uint32_t g_otaLastActivity = 0;
bool     g_restartPending = false;
uint32_t g_restartAtMs = 0;

// --- settings persistence
bool     g_settingsDirty = false;
uint32_t g_settingsDirtyAt = 0;
uint32_t g_settingsCommitFails = 0;

// --- diagnostics
esp_reset_reason_t g_resetReason = ESP_RST_UNKNOWN;
uint32_t g_loopMaxMs = 0;
bool     g_stableMarked = false;
Debouncer g_button;

// Survives every reset except loss of power (it is not cleared by the
// bootloader). Used to count crashes and to detect a crash loop.
struct RtcDiag {
  uint32_t magic;
  uint32_t bootCount;
  uint32_t abnormalResets;
  uint32_t consecutiveCrashes;
  uint32_t lastAbnormalReason;
  uint32_t check;
};
#define RTC_DIAG_MAGIC 0xC0104A11u
RTC_NOINIT_ATTR RtcDiag rtcDiag;

uint32_t rtcDiagChecksum() {
  return rtcDiag.magic ^ rtcDiag.bootCount ^ (rtcDiag.abnormalResets << 8) ^
         (rtcDiag.consecutiveCrashes << 16) ^ (rtcDiag.lastAbnormalReason << 24) ^ 0x5A5A5A5Au;
}

const char *resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:    return "power-on";
    case ESP_RST_EXT:        return "external pin";
    case ESP_RST_SW:         return "software restart";
    case ESP_RST_PANIC:      return "CRASH (panic)";
    case ESP_RST_INT_WDT:    return "interrupt watchdog";
    case ESP_RST_TASK_WDT:   return "task watchdog (loop hung)";
    case ESP_RST_WDT:        return "other watchdog";
    case ESP_RST_DEEPSLEEP:  return "deep sleep wake";
    case ESP_RST_BROWNOUT:   return "BROWNOUT (supply voltage dipped)";
    case ESP_RST_SDIO:       return "SDIO";
    case ESP_RST_USB:        return "USB";
    case ESP_RST_JTAG:       return "JTAG";
    case ESP_RST_EFUSE:      return "eFuse error";
    case ESP_RST_PWR_GLITCH: return "power glitch";
    case ESP_RST_CPU_LOCKUP: return "CPU lockup";
    default:                 return "none/unknown";
  }
}

bool resetWasAbnormal(esp_reset_reason_t r) {
  return r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT ||
         r == ESP_RST_BROWNOUT || r == ESP_RST_PWR_GLITCH || r == ESP_RST_CPU_LOCKUP;
}

void diagBoot() {
  g_resetReason = esp_reset_reason();
  if (rtcDiag.magic != RTC_DIAG_MAGIC || rtcDiag.check != rtcDiagChecksum()) {
    memset(&rtcDiag, 0, sizeof(rtcDiag));   // first boot after power-on: RAM is garbage
    rtcDiag.magic = RTC_DIAG_MAGIC;
  }
  rtcDiag.bootCount++;
  if (resetWasAbnormal(g_resetReason)) {
    rtcDiag.abnormalResets++;
    rtcDiag.consecutiveCrashes++;
    rtcDiag.lastAbnormalReason = (uint32_t)g_resetReason;
  } else {
    rtcDiag.consecutiveCrashes = 0;
  }
  g_safeMode = rtcDiag.consecutiveCrashes >= SAFE_MODE_CRASH_COUNT;
  rtcDiag.check = rtcDiagChecksum();
}

// ============================================================================
// SETTINGS PERSISTENCE
// ============================================================================
// Changes are written to flash a moment after the last change, so dragging a
// slider costs one flash write instead of twenty, and no HTTP handler ever
// waits on flash.
void settingsMarkDirty() {
  g_settingsDirty = true;
  g_settingsDirtyAt = millis();
}

void settingsFlush() {
  if (!g_settingsDirty) return;
  g_settingsDirty = false;
  uint8_t img[SETTINGS_IMAGE_SIZE];
  for (int i = 0; i < SETTINGS_IMAGE_SIZE; ++i) img[i] = EEPROM.read(i);
  settingsEncode(cfg, img);
  for (int i = 0; i < SETTINGS_IMAGE_SIZE; ++i) EEPROM.write(i, img[i]);   // marks dirty only if changed
  if (!EEPROM.commit()) {
    g_settingsCommitFails++;
    Serial.println("ERROR: settings commit failed");
  }
}

void settingsLoad() {
  uint8_t img[SETTINGS_IMAGE_SIZE];
  for (int i = 0; i < SETTINGS_IMAGE_SIZE; ++i) img[i] = EEPROM.read(i);
  if (settingsDecode(img, cfg)) {
    Serial.printf("Settings loaded: mode=%u pixels=%u brightness=%u\n",
                  (unsigned)cfg.mode, (unsigned)cfg.totalPixels, (unsigned)cfg.brightness);
  } else {
    Serial.println("No saved settings, using defaults");
  }
}

// ============================================================================
// LED STRIP
// ============================================================================
void stripShow() {
  strip->show();
}

void stripBlank() {
  strip->clear();
  stripShow();
}

void stripFill(uint8_t r, uint8_t g, uint8_t b) {
  strip->fill(strip->Color(r, g, b), 0, strip->numPixels());
}

// Apply cfg.colorOrder / cfg.totalPixels to the existing strip object. The
// object is reused (not deleted and re-created) so the RMT channel and the
// library's transmit buffer are not torn down and re-allocated each time.
bool stripConfigure() {
  neoPixelType type = ((cfg.colorOrder == COLOR_ORDER_RGB) ? NEO_RGB : NEO_GRB) + NEO_KHZ800;
  strip->updateType(type);
  if (strip->numPixels() != cfg.totalPixels) {
    strip->updateLength(cfg.totalPixels);   // frees + mallocs the pixel buffer
  }
  if (strip->numPixels() != cfg.totalPixels) {
    Serial.println("ERROR: could not allocate the pixel buffer");
    return false;
  }
  return true;
}

// ============================================================================
// AUDIO INPUT (I2S, INMP441)
// ============================================================================
void audioShutdown() {
  if (g_i2sRx != nullptr) {
    if (g_audioEnabled) i2s_channel_disable(g_i2sRx);
    i2s_del_channel(g_i2sRx);
    g_i2sRx = nullptr;
  }
  g_audioEnabled = false;
}

void audioStop() {
  if (g_i2sRx != nullptr && g_audioEnabled) i2s_channel_disable(g_i2sRx);
  g_audioEnabled = false;
}

bool audioStart() {
  if (g_audioEnabled) return true;

  if (g_i2sRx == nullptr) {
    i2s_chan_config_t chanCfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chanCfg.dma_desc_num = 4;
    chanCfg.dma_frame_num = dsp::N_SAMPLES;
    if (i2s_new_channel(&chanCfg, nullptr, &g_i2sRx) != ESP_OK) {
      g_i2sRx = nullptr;
      Serial.println("ERROR: i2s_new_channel failed");
      return false;
    }
    i2s_std_clk_config_t clkCfg = I2S_STD_CLK_DEFAULT_CONFIG(dsp::SAMPLE_RATE);
    // 24-bit samples arrive left-justified in 32-bit slots; the mic's L/R pin is
    // tied to GND so it talks in the left slot.
    i2s_std_slot_config_t slotCfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_MONO);
    slotCfg.slot_mask = I2S_STD_SLOT_LEFT;
    i2s_std_config_t stdCfg = {};
    stdCfg.clk_cfg = clkCfg;
    stdCfg.slot_cfg = slotCfg;
    stdCfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    stdCfg.gpio_cfg.bclk = (gpio_num_t)I2S_SCK_PIN;
    stdCfg.gpio_cfg.ws = (gpio_num_t)I2S_WS_PIN;
    stdCfg.gpio_cfg.dout = I2S_GPIO_UNUSED;
    stdCfg.gpio_cfg.din = (gpio_num_t)I2S_SD_PIN;
    if (i2s_channel_init_std_mode(g_i2sRx, &stdCfg) != ESP_OK) {
      i2s_del_channel(g_i2sRx);
      g_i2sRx = nullptr;
      Serial.println("ERROR: i2s_channel_init_std_mode failed");
      return false;
    }
  }

  if (i2s_channel_enable(g_i2sRx) != ESP_OK) {
    i2s_del_channel(g_i2sRx);
    g_i2sRx = nullptr;
    Serial.println("ERROR: i2s_channel_enable failed");
    return false;
  }
  g_audioEnabled = true;
  g_audioConsecErrors = 0;
  g_dc.reset();
  g_bands.reset();
  return true;
}

// Read one frame and run the analysis. Always produces levels: if the mic
// cannot be read the frame is silence, so the display fades out instead of
// freezing, and the driver is rebuilt in the background.
void audioAnalyse(float scaled[dsp::NUM_BANDS]) {
  static int32_t raw[dsp::N_SAMPLES];
  int samples = 0;
  uint32_t now = millis();

  if (!g_audioEnabled && elapsed(now, g_audioLastRestart, AUDIO_RESTART_BACKOFF_MS)) {
    g_audioLastRestart = now;
    g_audioRestarts++;
    audioShutdown();
    audioStart();
  }

  if (g_audioEnabled) {
    size_t got = 0;
    // Finite timeout: a dead I2S clock must never be able to hang the loop.
    esp_err_t err = i2s_channel_read(g_i2sRx, raw, sizeof(raw), &got, AUDIO_READ_TIMEOUT_MS);
    if (err == ESP_OK && got == sizeof(raw)) {
      samples = dsp::N_SAMPLES;
      g_audioConsecErrors = 0;
    } else {
      g_audioErrors++;
      if (++g_audioConsecErrors >= AUDIO_MAX_CONSEC_ERRORS) {
        Serial.println("ERROR: I2S read keeps failing, restarting the driver");
        audioShutdown();
        g_audioLastRestart = now;
      }
    }
  } else {
    delay(16);   // no mic: keep roughly the normal frame rate
  }

  dsp::prepareFrame(raw, samples, g_dc, g_tables, vReal, vImag);
  FFT.compute(FFTDirection::Forward);
  dsp::magnitudes(vReal, vImag);
  // Frame interval for the analyser's time constants (a bool, not a magic
  // timestamp, marks the first frame; the analyser clamps the value itself).
  static bool     haveLast = false;
  static uint32_t lastMs = 0;
  uint32_t dt = haveLast ? (now - lastMs) : 16;
  lastMs = now;
  haveLast = true;
  float energy[dsp::NUM_BANDS];
  if (cfg.organBandMode == BANDS_ADAPTIVE) {
    float floorEnergy[dsp::NUM_BANDS];
    bandtune::update(g_tune, vReal, dt);
    bandtune::bandEnergies(g_tune, vReal, energy, floorEnergy);
    dsp::updateBandLevels(g_bands, energy, floorEnergy, dt);
  } else {
    dsp::bandEnergies(vReal, g_tables, energy);
    dsp::updateBandLevels(g_bands, energy, nullptr, dt);
  }
  dsp::applyAutoGain(g_bands, scaled, dt);
  g_frames++;
}

// ============================================================================
// PIXEL STREAM INPUT (UDP)
// ============================================================================
// Plain lwIP socket rather than NetworkUDP: that class mallocs and frees two
// buffers for every datagram, which is exactly the heap churn this firmware
// avoids. Here a datagram is copied straight into a static buffer.
void streamStop() {
  if (g_streamSock >= 0) close(g_streamSock);
  g_streamSock = -1;
  g_streamRetryArmed = false;
}

bool streamStart() {
  if (g_streamSock >= 0) return true;
  g_streamRetryArmed = true;
  g_streamLastTry = millis();
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) {
    Serial.println("ERROR: pixel stream socket() failed");
    return false;
  }
  struct sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(STREAM_UDP_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0 || fcntl(s, F_SETFL, O_NONBLOCK) != 0) {
    Serial.println("ERROR: pixel stream bind failed");
    close(s);
    return false;
  }
  g_streamSock = s;
  g_streamRetryArmed = false;
  return true;
}

// Take what has arrived (a bounded number of packets) and paint it. Never
// waits: with nothing to read it returns at once. The picture stays on the
// strip until the sender changes it or another mode is chosen.
void runStream(uint32_t now) {
  if (g_streamSock < 0) {
    if (g_streamRetryArmed && !elapsed(now, g_streamLastTry, STREAM_RETRY_MS)) return;
    if (!streamStart()) return;
  }
  bool show = false;
  const int n = strip->numPixels();
  for (int k = 0; k < STREAM_MAX_PACKETS_PER_LOOP; ++k) {
    int got = recvfrom(g_streamSock, g_streamBuf, sizeof(g_streamBuf), MSG_DONTWAIT, nullptr, nullptr);
    if (got < 0) break;                       // nothing waiting (or an error: try again next pass)
    pixelstream::Header h;
    pixelstream::Result res = pixelstream::parse(g_streamBuf, (size_t)got, h);
    if (res != pixelstream::OK) {
      g_streamRejected++;
      g_streamLastError = (uint8_t)res;
      continue;
    }
    g_streamPackets++;
    const uint8_t bright = cfg.brightness;
    pixelstream::apply(g_streamBuf, h, n, [bright](int i, uint8_t r, uint8_t g, uint8_t b) {
      strip->setPixelColor((uint16_t)i, scale8(r, bright), scale8(g, bright), scale8(b, bright));
    });
    if (h.flags & pixelstream::FLAG_SHOW) show = true;
  }
  if (show) {
    g_streamFrames++;
    g_forceDraw = false;
    g_lastDraw = now;
    stripShow();
  } else if (frameDue(now, STREAM_REFRESH_MS)) {
    stripShow();
  }
}

// ============================================================================
// MODE STATE MACHINE
// ============================================================================
// The mode the user has asked for (what the UI should show as selected).
Mode effectiveMode() {
  return modeSwitching ? pendingMode : currentMode;
}

// Activate a mode immediately (no red feedback).
void enterMode(Mode m) {
  if (m >= MODE_COUNT) m = MODE_OFF;
  if (modeIsAudio(m)) {
    audioStart();          // if this fails audioAnalyse() keeps retrying
  } else {
    audioStop();
  }
  if (m == MODE_STREAM) streamStart();   // if this fails runStream() keeps retrying
  else streamStop();
  currentMode = m;
  pendingMode = m;
  modeSwitching = false;
  g_cyclerTime = 0;
  g_reshuffleNow = true;
  g_forceDraw = true;
  g_roof.reset(esp_random());
  stripBlank();
}

// Red feedback for MODE_SWITCH_RED_MS, then enterMode(m). Does not touch the
// saved mode (used to restart the running mode after a strip change).
void beginModeSwitch(Mode m) {
  if (m >= MODE_COUNT) m = MODE_OFF;
  audioStop();
  streamStop();
  stripFill(128, 0, 0);
  stripShow();
  pendingMode = m;
  modeSwitching = true;
  modeSwitchTime = millis();
}

// The user chose a mode: switch to it and remember it.
void switchMode(Mode m) {
  if (m >= MODE_COUNT) m = MODE_OFF;
  beginModeSwitch(m);
  g_safeMode = false;
  if (modeIsSavable((uint8_t)m) && cfg.mode != (uint8_t)m) {
    cfg.mode = (uint8_t)m;
    settingsMarkDirty();
  }
}

// UI entry point: no-op if that mode is already selected, so a repeated or
// replayed request cannot restart the red feedback.
void requestMode(Mode m) {
  if (effectiveMode() == m) return;
  switchMode(m);
}

// Pixel count or colour order changed.
void applyStripChange() {
  stripBlank();                 // blank the old length before it can shrink
  stripConfigure();
  g_reshuffleNow = true;
  settingsMarkDirty();
  beginModeSwitch(effectiveMode());   // red feedback, then restart the mode
}

// ============================================================================
// ============================================================================
// MODE RENDERERS
// ============================================================================
void drawColorOrgan(const float scaled[dsp::NUM_BANDS]) {
  OrganLayout L;
  L.totalPixels = strip->numPixels();
  L.pixelsPerChannel = cfg.organPixelsPerChannel;
  L.repeats = cfg.organRepeats;
  L.colorMirrored = (cfg.organColorMode == COLOR_MIRRORED);
  L.motionMirrored = (cfg.organMotionMode == MOTION_MIRRORED);
  L.visualVU = (cfg.organVisualMode == VISUAL_VU);
  L.brightness = cfg.brightness;
  L.bandColor = cfg.bandColor;
  strip->clear();   // buffer only; nothing reaches the LEDs until show()
  renderColorOrgan(L, scaled, [](int i, uint8_t r, uint8_t g, uint8_t b) {
    strip->setPixelColor((uint16_t)i, r, g, b);
  });
  stripShow();
}

void reshuffleRandomMap() {
  const int n = strip->numPixels();
  memset(g_randomMap, -1, sizeof(g_randomMap));
  for (int i = 0; i < n; ++i) g_scratch[i] = (uint16_t)i;
  for (int i = n - 1; i > 0; --i) {            // Fisher-Yates
    int j = (int)random(0, i + 1);             // hardware RNG (randomSeed is never called)
    uint16_t t = g_scratch[i];
    g_scratch[i] = g_scratch[j];
    g_scratch[j] = t;
  }
  // n/4 pixels per band; the first (n % 4) bands get one extra.
  const int base = n / dsp::NUM_BANDS;
  const int extra = n % dsp::NUM_BANDS;
  int k = 0;
  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    int take = base + ((b < extra) ? 1 : 0);
    for (int p = 0; p < take && k < n; ++p) g_randomMap[g_scratch[k++]] = (int8_t)b;
  }
}

void drawRandomColorOrgan(const float scaled[dsp::NUM_BANDS], uint32_t now) {
  if (g_reshuffleNow || elapsed(now, g_lastReshuffle, RESHUFFLE_INTERVAL_MS)) {
    g_reshuffleNow = false;
    g_lastReshuffle = now;
    reshuffleRandomMap();
  }
  uint8_t rgb[dsp::NUM_BANDS][3];
  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    float bright = powf(dsp::clamp01(scaled[b]), LED_GAMMA) * (float)cfg.brightness;   // 0..255
    for (int c = 0; c < 3; ++c) rgb[b][c] = toU8(cfg.bandColor[b][c] * bright / 255.0f);
  }
  const int n = strip->numPixels();
  strip->clear();
  for (int i = 0; i < n; ++i) {
    int band = g_randomMap[i];
    if (band >= 0 && band < dsp::NUM_BANDS) {
      strip->setPixelColor((uint16_t)i, rgb[band][0], rgb[band][1], rgb[band][2]);
    }
  }
  stripShow();
}

void drawCycler() {
  const int n = strip->numPixels();
  CyclerParams p;
  p.style = cfg.cyclerStyle;
  p.density = cfg.cyclerDensity;
  p.direction = cfg.cyclerDirection;
  p.numColors = cfg.gradientNumColors;
  p.blendMode = cfg.gradientBlendMode;
  p.gradient = cfg.gradientColors;
  g_cyclerTime = cyclerAdvance(g_cyclerTime);
  for (int i = 0; i < n; ++i) {
    uint8_t rgb[3];
    cyclerPixel(p, g_cyclerTime, i, n, rgb);
    strip->setPixelColor((uint16_t)i, scale8(rgb[0], cfg.brightness), scale8(rgb[1], cfg.brightness),
                         scale8(rgb[2], cfg.brightness));
  }
  stripShow();
}

void drawSingleColor() {
  stripFill(scale8(cfg.singleColor[0], cfg.brightness), scale8(cfg.singleColor[1], cfg.brightness),
            scale8(cfg.singleColor[2], cfg.brightness));
  stripShow();
}

// True when a timed mode is due for its next frame.
bool frameDue(uint32_t now, uint32_t intervalMs) {
  if (!g_forceDraw && !elapsed(now, g_lastDraw, intervalMs)) return false;
  g_forceDraw = false;
  g_lastDraw = now;
  return true;
}

void drawRoofline(uint32_t now, bool show) {
  static bool     haveLast = false;
  static uint32_t lastMs = 0;
  uint32_t dt = haveLast ? (now - lastMs) : 20;
  lastMs = now;
  haveLast = true;
  roofline::Config c;
  settingsRoofConfig(cfg, c);
  c.totalPixels = strip->numPixels();
  c.brightness = cfg.brightness;
  if (show) {
    int scene = roofline::showAdvance(g_roof, cfg.roofShowMask, (uint32_t)cfg.roofShowDwellS * 1000u, dt);
    roofline::sceneConfig(scene, c, c);
  }
  roofline::step(g_roof, c, dt, [](int i, uint8_t r, uint8_t g, uint8_t b) {
    strip->setPixelColor((uint16_t)i, r, g, b);
  });
  stripShow();
}

void runMode(uint32_t now) {
  float scaled[dsp::NUM_BANDS];
  switch (currentMode) {
    case MODE_COLOR_ORGAN:
      audioAnalyse(scaled);     // paced by the I2S read (16 ms per frame)
      if (cfg.organLayoutRandom) drawRandomColorOrgan(scaled, now);
      else drawColorOrgan(scaled);
      break;
    case MODE_CYCLER:
      if (frameDue(now, cfg.cyclerSpeed)) drawCycler();
      break;
    case MODE_SINGLE_COLOR:
      // Re-sent 10x a second so a glitched pixel heals itself.
      if (frameDue(now, 100)) drawSingleColor();
      break;
    case MODE_ROOFLINE:
      if (frameDue(now, 20)) drawRoofline(now, false);
      break;
    case MODE_ROOFLINE_SHOW:
      if (frameDue(now, 20)) drawRoofline(now, true);
      break;
    case MODE_STREAM:
      runStream(now);
      break;
    case MODE_OFF:
    default:
      if (frameDue(now, 100)) stripBlank();
      break;
  }
}

// ============================================================================
// NETWORK: WiFi, mDNS, OTA
// ============================================================================
// Quiet the hardware before flash is rewritten.
void otaPrepare() {
  g_otaActive = true;
  g_otaLastActivity = millis();
  settingsFlush();
  audioShutdown();
  streamStop();
  stripBlank();
}

// An update failed: carry on running the current firmware.
void otaAbortRecover() {
  if (!g_otaActive) return;   // nothing was shut down (e.g. a rejected OTA password)
  g_otaActive = false;
  g_otaRecover = true;   // the loop re-enters the current mode (restarts audio)
}

void netServicesStart() {
  if (g_netServicesStarted) return;
  ArduinoOTA.setHostname(g_hostname);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.onStart([]() {
    Serial.println("OTA start");
    otaPrepare();
  });
  ArduinoOTA.onProgress([](unsigned int, unsigned int) {
    feedLoopWDT();   // ArduinoOTA.handle() does not return until the upload ends
    g_otaLastActivity = millis();
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA error %u\n", (unsigned)error);
    otaAbortRecover();
  });
  ArduinoOTA.onEnd([]() { Serial.println("OTA done, rebooting"); });
  ArduinoOTA.begin();                        // also starts mDNS with our hostname
  MDNS.addService("http", "tcp", 80);
  g_netServicesStarted = true;
  Serial.printf("Network services up: http://%s.local/  (%s)\n", g_hostname, WiFi.localIP().toString().c_str());
}

void netBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname(g_hostname);
  WiFi.setAutoReconnect(true);               // the core reconnects on its own...
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  WiFi.setSleep(false);                      // mains powered: keep the radio awake for a snappy UI
  g_wifiLastKick = millis();
}

// Called every loop; does real work once a second. Never blocks.
void netPoll(uint32_t now) {
  if (!elapsed(now, g_netLastPoll, 1000)) return;
  g_netLastPoll = now;

  bool up = (WiFi.status() == WL_CONNECTED);
  if (up && !g_netUp) {
    g_netUp = true;
    netServicesStart();
    Serial.printf("WiFi connected, IP %s\n", WiFi.localIP().toString().c_str());
  } else if (!up && g_netUp) {
    g_netUp = false;
    g_wifiDrops++;
    g_wifiLastKick = now;
    Serial.println("WiFi lost");
  }
  // ...and if it has still not come back after a while (router rebooting after
  // a power cut, auth hiccup the core will not retry), kick it ourselves. The
  // lights keep running the whole time; WiFi is never allowed to block them.
  if (!up && elapsed(now, g_wifiLastKick, WIFI_RETRY_INTERVAL_MS)) {
    g_wifiLastKick = now;
    g_wifiRetries++;
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

#include "web_ui.h"

// ============================================================================
// SETUP
// ============================================================================
void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial.setTxTimeoutMs(0);   // never let a missing USB host stall the loop
#endif
  delay(300);
  diagBoot();
  Serial.printf("\nColor organ firmware %s, reset reason: %s, boots since power-on: %lu\n",
                FW_VERSION, resetReasonName(g_resetReason), (unsigned long)rtcDiag.bootCount);

  uint64_t mac = ESP.getEfuseMac();
  // getEfuseMac() returns the MAC with its FIRST byte in the low bits, so the
  // low bits are Espressif's vendor prefix (identical on every board). The
  // per-board part is the last two bytes as printed: bits 32..47.
  unsigned suffix = (unsigned)((((mac >> 32) & 0xFF) << 8) | ((mac >> 40) & 0xFF)) & 0x0FFF;
  if (suffix == 0) suffix = 1;
  snprintf(g_hostname, sizeof(g_hostname), "%s%u", HOSTNAME_BASE, suffix);

  dsp::initTables(g_tables);
  g_bands.reset();
  g_tune.reset();
  memset(g_randomMap, -1, sizeof(g_randomMap));

  if (!EEPROM.begin(EEPROM_SIZE)) Serial.println("ERROR: EEPROM.begin failed, settings will not persist");
  settingsLoad();

  // The one and only strip object. new is used once, here, and never freed.
  neoPixelType type = ((cfg.colorOrder == COLOR_ORDER_RGB) ? NEO_RGB : NEO_GRB) + NEO_KHZ800;
  // It is first shown at MAX_PIXELS (all black) so the library allocates its
  // transmit buffer (96 bytes per pixel) once, at its largest, while the heap
  // is fresh - raising the pixel count later can then never fail or fragment.
  strip = new Adafruit_NeoPixel(MAX_PIXELS, NEO_PIN, type);
  strip->begin();
  strip->setBrightness(255);   // brightness is applied per pixel by the renderers
  strip->show();
  stripConfigure();

  // Boot indicator: dim red for 1.5 s. Seeing this means the MCU restarted;
  // /status tells you why.
  stripFill(40, 0, 0);
  stripShow();
  delay(SELF_TEST_MS);
  stripBlank();

#if BUTTON_ENABLED
  pinMode(BUTTON_PIN, INPUT_PULLUP);
#endif

  netBegin();          // non-blocking: the lights start even with no WiFi
  setupWebServer();

  if (g_safeMode) {
    Serial.println("SAFE MODE: repeated crashes right after boot; starting with LEDs off");
    enterMode(MODE_OFF);            // cfg.mode is left alone
  } else {
    enterMode((Mode)cfg.mode);
  }

  // Last line of defence: if loop() ever stops turning for 15 s, reboot.
  esp_task_wdt_config_t wdtCfg = {};
  wdtCfg.timeout_ms = LOOP_WDT_TIMEOUT_MS;
  wdtCfg.idle_core_mask = 0;
  wdtCfg.trigger_panic = true;
  esp_task_wdt_reconfigure(&wdtCfg);
  enableLoopWDT();     // the Arduino core feeds it once per loop() pass
  Serial.println("Ready");
}

// ============================================================================
// LOOP
// ============================================================================
void loop() {
  const uint32_t loopStart = millis();

  server.handleClient();
  if (g_netServicesStarted) ArduinoOTA.handle();
  delay(1);   // let the idle task and lower-priority system tasks run

  const uint32_t now = millis();
  netPoll(now);

  if (g_settingsDirty && elapsed(now, g_settingsDirtyAt, SETTINGS_COMMIT_DELAY_MS)) settingsFlush();

  if (g_restartPending && elapsed(now, g_restartAtMs, 750)) {
    settingsFlush();
    ESP.restart();
  }

  if (!g_stableMarked && elapsed(now, 0, STABLE_UPTIME_MS)) {
    // Ran for a minute: this boot was good, forget earlier crash-loop history.
    g_stableMarked = true;
    rtcDiag.consecutiveCrashes = 0;
    rtcDiag.check = rtcDiagChecksum();
  }

  if (g_otaActive) {
    // An update is in flight: leave the hardware alone. If it went silent
    // without reporting an error, give up on it and resume normal service.
    if (!g_restartPending && elapsed(now, g_otaLastActivity, OTA_STALL_TIMEOUT_MS)) otaAbortRecover();
    return;
  }

  if (g_otaRecover) {
    g_otaRecover = false;
    enterMode(effectiveMode());
  }

  if (g_safeMode && elapsed(now, 0, SAFE_MODE_RETRY_MS)) {
    // Safe mode is a pause, not a destination: after a quiet spell try the
    // saved mode again (a burst of brownouts must not leave the lights off
    // until somebody notices). If it crashes again the cycle simply repeats.
    g_safeMode = false;
    if (effectiveMode() == MODE_OFF) enterMode((Mode)cfg.mode);
  }

#if BUTTON_ENABLED
  if (g_button.update(digitalRead(BUTTON_PIN) == LOW, now, BUTTON_HOLD_MS, BUTTON_LOCKOUT_MS)) {
    if (!modeSwitching) {           // a press during the red feedback is ignored
      switchMode(modeNext(currentMode));
    }
  }
#endif

  if (modeSwitching) {
    if (elapsed(now, modeSwitchTime, MODE_SWITCH_RED_MS)) enterMode(pendingMode);
  } else {
    runMode(now);
  }

  const uint32_t took = millis() - loopStart;
  if (took > g_loopMaxMs) g_loopMaxMs = took;
}
