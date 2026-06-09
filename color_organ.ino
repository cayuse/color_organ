// ============================================================================
// ESP32-C3 COLOR ORGAN - Advanced Audio Visualizer with WiFi Control
// ============================================================================
// This sketch implements a sophisticated "color organ" that analyzes audio
// from an INMP441 I2S MEMS microphone and drives NeoPixel LEDs in response
// to different frequency bands. The system uses advanced auto-normalization
// techniques to adapt to varying input levels and music characteristics.
//
// Key Features:
// - 4-band frequency analysis (Bass, Low-mid, High-mid, Treble)
// - Per-band auto-EQ using statistical history and normal CDF
// - Global auto-gain for overall brightness adaptation
// - 8 LEDs in mirrored layout (2 per band)
// - WiFi web interface for remote mode control
// - Multiple modes: Off, Color Organ, Cycler (with expansion path for more)
// - Visual feedback on mode changes (1-second red display)
// ============================================================================

#include <Arduino.h>          // Core Arduino framework for ESP32-C3
#include <Adafruit_NeoPixel.h> // Library for controlling WS2812/NeoPixel LEDs
#include "arduinoFFT.h"        // FFT library for frequency domain analysis
#include "driver/i2s.h"        // ESP32 I2S driver for reading from INMP441 microphone
#include <math.h>              // Math functions (log, sqrt, erf, pow, etc.)
#include <WiFi.h>              // ESP32 WiFi library
#include <WebServer.h>         // ESP32 WebServer library for HTTP interface
#include <EEPROM.h>            // ESP32 EEPROM library for persistent storage
#include <ESPmDNS.h>            // mDNS library (required by ArduinoOTA for network discovery)
#include <ArduinoOTA.h>        // ESP32 OTA library for over-the-air updates from Arduino IDE
#include <Update.h>            // ESP32 Update library for firmware updates (used by web OTA)
#include <esp_system.h>        // Access to ESP-specific system utilities (chip ID, etc.)

// ============================================================================
// CONFIGURATION CONSTANTS
// ============================================================================

// ------------------------------
// NeoPixel config
// ------------------------------
// These define the physical LED strip configuration
#define NEO_PIN       9       // GPIO pin 9: data line to NeoPixel strip
                               // This is where the digital signal controlling LED colors is sent
#define MAX_PIXELS    500     // Maximum supported LEDs (for memory allocation)
                               // This sketch dynamically adapts up to this limit based on UI setting

uint16_t totalPixelCount = 120;  // Actual LEDs connected (1-500, user configurable)
                               // Default assumes 120 LEDs arranged in a mirrored layout: [0-14][15-29][30-44][45-59][60-74][75-89][90-104][105-119]
                               //         Bass    Med-Low  Med-High  High    High  Med-High  Med-Low  Bass
                               //         (left side)                      (right side, mirrored)
                               // Each band controls 30 LEDs total (15 on each side)
// Global brightness control (0-255, applied to all modes)
// This is a master brightness control that scales all LED outputs
uint8_t globalBrightness = 255;  // Default: full brightness (255 = 100%)

// ------------------------------
// I2S mic (INMP441) config
// ------------------------------
// I2S (Inter-IC Sound) is a digital audio protocol. The INMP441 is a MEMS
// microphone that outputs 24-bit audio samples via I2S. These pins connect
// the ESP32-C3 to the microphone module.
#define I2S_PORT      I2S_NUM_0  // Use I2S peripheral #0 on the ESP32-C3
                                  // The ESP32 has multiple I2S peripherals, we use the first one
#define I2S_WS_PIN    7   // GPIO 7: Word Select / Left-Right Clock (WS/LRCLK)
                          // This signal tells the mic when to send left vs right channel data
                          // Since we tie the L/R pin on the mic to GND, it always sends LEFT channel
#define I2S_SCK_PIN   6   // GPIO 6: Serial Clock / Bit Clock (SCK/BCLK)
                          // This is the clock signal that synchronizes each bit of data
                          // The mic outputs one bit per clock pulse
                          // Changed from GPIO 3 to avoid pin conflicts
#define I2S_SD_PIN    10   // GPIO 2: Serial Data (SD)
                          // This is the actual audio data line - samples come in here
                          // Changed from GPIO 4 to avoid pin conflicts
#define SAMPLE_RATE   16000  // Audio sample rate: 16,000 samples per second (16 kHz)
                              // This determines the frequency range we can analyze
                              // Nyquist limit = SAMPLE_RATE/2 = 8 kHz max frequency
                              // 16 kHz is sufficient for music visualization (human hearing ~20 kHz)
                              // Lower rates = less CPU usage, smaller frequency range
                              // Higher rates = more CPU, wider frequency range

// ------------------------------
// FFT config
// ------------------------------
// FFT (Fast Fourier Transform) converts time-domain audio samples into
// frequency-domain data. This tells us how much energy is at each frequency.
const uint16_t N_SAMPLES = 256;   // Number of samples per FFT analysis window
                                   // MUST be a power of 2 (256 = 2^8) for FFT algorithm efficiency
                                   // Larger = better frequency resolution, slower processing
                                   // Smaller = worse frequency resolution, faster processing
                                   // 256 samples @ 16 kHz = 16ms of audio per analysis
                                   // Frequency resolution = SAMPLE_RATE / N_SAMPLES = 62.5 Hz per bin

// ------------------------------
// Band config (4 channels)
// ------------------------------
// We divide the audio spectrum into 4 frequency bands, each controlling
// a different color/position on the LED strip. This mimics how human
// hearing perceives different frequency ranges.
const int NUM_BANDS = 4;  // Total number of frequency bands we analyze

// Center frequencies & widths in Hz
// Each band is centered at a specific frequency and has a width that determines
// how much of the spectrum it covers. We use triangular weighting (see bandWeight function).
const float bandCenter[NUM_BANDS] = {
  80.0f,   // Band 0: Bass - fundamental frequencies of kick drums, bass guitars
           //         This is the "thump" you feel in your chest
  300.0f,  // Band 1: Low-mid - vocal fundamentals, lower harmonics of instruments
           //         This is where most human voices sit (200-800 Hz range)
  1000.0f, // Band 2: High-mid - upper harmonics, snare drums, cymbals
           //         This adds "presence" and clarity to the sound
  3500.0f  // Band 3: Treble / presence - high-frequency content, cymbals, sibilance
           //         This is the "sparkle" and air in the mix
};

const float bandWidth[NUM_BANDS] = {
  120.0f,  // Bass width: ±120 Hz around 80 Hz = 0-200 Hz range
           //            Narrow because bass is very specific
  120.0f,  // Low-mid width: ±120 Hz around 300 Hz = 180-420 Hz range
           //              Narrow to focus on vocal region
  1500.0f, // High-mid width: ±1500 Hz around 1000 Hz = 0-2500 Hz range
           //               Wide to capture a lot of midrange content
  2500.0f  // Treble width: ±2500 Hz around 3500 Hz = 1000-6000 Hz range
           //             Very wide because treble has lots of harmonics
};

// ------------------------------
// Per-band auto-EQ / history config
// ------------------------------
// Auto-EQ (automatic equalization) makes each band adapt to the music automatically.
// Instead of using fixed thresholds, we track the history of each band and use
// statistics to determine "how exciting is this moment relative to normal?"
// This prevents bands from staying pegged at max or being permanently dead.
const int HISTORY_LEN = 128;        // Size of the ring buffer storing past energy values per band
                                     // Each band maintains its own history of 128 recent measurements
                                     // Larger = slower adaptation, more stable
                                     // Smaller = faster adaptation, more responsive
                                     // 128 samples @ ~62 FPS = ~2 seconds of history
const int MIN_HISTORY = 16;         // Minimum number of samples needed before using advanced CDF method
                                     // Before we have enough history, we use simple normalization
                                     // This prevents weird behavior during startup
                                     // 16 samples @ ~62 FPS = ~0.25 seconds of warm-up
const float LOG_SCALE = 5.0f;      // Multiplier used in log1p(LOG_SCALE * energy) transformation
                                     // We compress the dynamic range using logarithm because:
                                     // - Audio energy can vary by orders of magnitude
                                     // - We want to track "typical" vs "loud" without big spikes dominating
                                     // - log1p(x) = log(1+x) is safe for small values and compresses large ones
                                     // Higher = more compression, less sensitivity to spikes
                                     // Lower = less compression, more sensitive to spikes
const float CDF_GAMMA = 0.8f;      // Gamma correction applied to the CDF output (0..1 range)
                                     // This brightens the mid-range values for better visual response
                                     // pow(value, 0.8) makes values closer to 1.0 more common
                                     // Lower (e.g., 0.6) = more aggressive brightening
                                     // Higher (e.g., 1.0) = no brightening, linear response

// ------------------------------
// Attack / release smoothing
// ------------------------------
// These control how quickly the LED brightness responds to audio changes.
// Attack = how fast LEDs brighten when audio gets louder (fast = responsive)
// Release = how fast LEDs dim when audio gets quieter (slow = smooth, no flicker)
// This is a classic audio envelope follower technique.
const float ATTACK  = 0.35f;  // Attack coefficient: how fast brightness rises (0.0-1.0)
                               // Higher = faster response to increases (more "snappy")
                               // Lower = slower response (more "smooth")
                               // 0.35 means 35% of the way from current to target each frame
                               // This gives quick response to beats and transients
const float RELEASE = 0.12f;  // Release coefficient: how fast brightness falls (0.0-1.0)
                               // Lower = slower decay (smoother, less flicker)
                               // Higher = faster decay (more responsive, can flicker)
                               // 0.12 means 12% of the way from current to target each frame
                               // This creates a "trail" effect as audio fades
                               // Attack > Release creates the classic "punchy" visual response

// ------------------------------
// Global auto-gain config
// ------------------------------
// Global auto-gain adapts the overall brightness of ALL LEDs based on the
// average loudness of the music. This makes the display work well at both
// quiet and loud volumes without manual adjustment.
// It's like an automatic volume knob that keeps the display "lively" regardless
// of input level.
const float TARGET_MEAN_LEVEL = 0.30f; // Target average brightness across all bands (0..1)
                                         // We aim to keep the average LED brightness at 30%
                                         // This ensures the display is always "active" but not saturated
                                         // Lower = dimmer overall, more headroom for peaks
                                         // Higher = brighter overall, less headroom for peaks
const float EMA_ALPHA = 0.02f;         // Exponential Moving Average alpha (how fast adaptation happens)
                                         // This controls how quickly the auto-gain adjusts
                                         // Lower = slower adaptation (more stable, less responsive)
                                         // Higher = faster adaptation (more responsive, can oscillate)
                                         // 0.02 = very slow (2% change per frame) = smooth, stable
                                         // Takes ~50 frames (~0.8 seconds) to fully adapt
const float GAIN_MIN = 0.5f;           // Minimum gain multiplier (0.5x = dim by 50%)
                                         // Prevents gain from going too low (which would make display too dim)
                                         // If music is very loud, gain can drop to 0.5x to prevent saturation
const float GAIN_MAX = 10.0f;          // Maximum gain multiplier (10x = brighten by 10x)
                                         // Prevents gain from going too high (which could cause instability)
                                         // If music is very quiet, gain can boost up to 10x to make it visible
const float GAIN_EPSILON = 1e-4f;      // Small value added to denominator to prevent division by zero
                                         // When EMA is near zero (silence), we add this tiny value
                                         // so gain calculation doesn't explode to infinity

// ------------------------------
// LED mapping config
// ------------------------------
// Gamma correction compensates for how human eyes perceive brightness.
// LED brightness is linear (2x voltage = 2x brightness), but human vision
// is logarithmic (we perceive 2x brightness as less than 2x difference).
// Gamma correction makes the visual response feel more "natural" and gives
// better dynamic range in the lower brightness levels.
const float LED_GAMMA = 2.0f;         // Gamma correction exponent for LED brightness
                                       // pow(brightness, 2.0) makes lower values brighter
                                       // This matches human eye response (roughly gamma 2.2)
                                       // Higher = more correction, brighter low levels
                                       // Lower = less correction, more linear response
                                       // 2.0 is a good balance for visual perception

// ------------------------------
// Band colors (full-scale RGB 0-255, will be scaled by brightness)
// ------------------------------
// Default colors in raw RGB values (0-255 range) - these are the favorites
// These represent the "full brightness" color for each band.
// The code will automatically scale these by the audio-driven brightness level
// and cap them at MAX_BRIGHT (128) to save power.
// User can customize these via web interface, and reset to defaults with reset button.
const uint8_t bandColorDefault[NUM_BANDS][3] = {
  {255,   0,   0},  // Band 0 (Bass/Low):     Pure Red - classic bass color
                    //                         RGB(255, 0, 0) = maximum red, no green/blue
  {96, 255,   64},  // Band 1 (Med-Low):      Yellow-green tint - warm vocal color
                    //                         RGB(96, 255, 64) = mostly green with some red
  {  0, 0,   255},  // Band 2 (Med-High):     Pure Blue - cool midrange color
                    //                         RGB(0, 0, 255) = maximum blue, no red/green
  {  136,   25, 245}   // Band 3 (High/Treble): Purple/Magenta - vibrant high frequency color
                    //                         RGB(136, 25, 245) = mostly blue with some red (purple)
};

// Current band colors (user-customizable, persists across mode switches)
// Initialized to defaults, can be changed via web interface
uint8_t bandColor[NUM_BANDS][3] = {
  {255,   0,   0},  // Band 0 (Bass/Low):     Default red
  {96, 255,   64},  // Band 1 (Med-Low):     Default yellow-green
  {  0, 0,   255},  // Band 2 (Med-High):    Default blue
  {  136,   25, 245}   // Band 3 (High/Treble): Default purple
};

// ------------------------------
// WiFi config
// ------------------------------
#include "secrets.h"           // WIFI_SSID, WIFI_PASSWORD, OTA_PASSWORD — gitignored; copy from secrets.h.example
#define HOSTNAME_BASE "vmini"
String deviceHostname = HOSTNAME_BASE;  // Initialized to base, replaced with unique suffix at runtime

// ------------------------------
// Mode definitions
// ------------------------------
// Enumeration of available modes
enum Mode {
  MODE_OFF,                // All LEDs off
  MODE_COLOR_ORGAN,        // Audio-reactive color organ
  MODE_CYCLER,             // Color chasing cycler
  MODE_PIXEL_CHASE,        // Pixel chase: cycles through LEDs one at a time
  MODE_SINGLE_COLOR,       // Single solid color across all LEDs
  MODE_RANDOM_COLOR_ORGAN  // Random color organ with random pixel distribution
  // Future expansion modes:
  // MODE_COLOR_WHEEL, MODE_PASTEL_RAINBOW
};

// Forward declarations for functions used before they're defined
bool isModeActive(Mode mode);
void switchMode(Mode newMode);
void activateModeDirect(Mode mode);
void saveSettings();
void modeSingleColor();

// Mode switching feedback
#define MODE_SWITCH_RED_DURATION_MS 1000  // 1 second of red feedback on mode change

// ------------------------------
// Button config
// ------------------------------
#define BUTTON_PIN 2  // GPIO 10: Physical button for mode cycling
                       // Button connects to GND, uses internal pull-up
                       // Pressing button pulls pin LOW (FALLING edge)
#define BUTTON_DEBOUNCE_MS 1000  // Button debounce time (increased to 1000ms for better stability)

// ------------------------------
// Magic number constants
// ------------------------------
#define MAPPING_FLASH_ON_MS 100       // 100ms bright flash
#define MAPPING_FLASH_OFF_MS 650      // 650ms dark period
#define MAPPING_FLASH_CYCLES 20       // ~15s total flashing per LED
#define TEST_LED_BRIGHTNESS 40  // Brightness for startup test (0-255)
#define TEST_LED_DELAY_MS 1500  // Duration of startup test in milliseconds
#define SERIAL_INIT_DELAY_MS 1000  // Delay for Serial initialization
#define LED_SELF_TEST_RED 40  // Red component for LED self-test
#define LED_SELF_TEST_GREEN 0  // Green component for LED self-test
#define LED_SELF_TEST_BLUE 0  // Blue component for LED self-test

// ------------------------------
// Debug flags
// ------------------------------
// These control optional Serial output for debugging and tuning.
// Set to 1 to enable, 0 to disable. Debug output can slow down processing.
#define DEBUG_RAW_SAMPLES  0  // Enable to print raw audio sample statistics
                               // Shows min/max/average of first 8 samples per frame
                               // Useful for checking if microphone is working and signal levels
#define DEBUG_BAND_LEVELS  0  // Enable to print bandLevel[] values for each band
                               // Shows the 0..1 level for each frequency band after auto-EQ
                               // Useful for tuning band centers/widths and seeing band response
#define DEBUG_AUTO_GAIN    0  // Enable to print auto-gain state (average level, EMA, gain)
                               // Shows how the global auto-gain is adapting
                               // Useful for tuning TARGET_MEAN_LEVEL and EMA_ALPHA
#define DEBUG_FRAME_COUNT  100  // How often to print debug info (every N frames)
                                 // Higher = less frequent output, less CPU overhead
                                 // Lower = more frequent output, more CPU overhead
                                 // 100 frames @ ~62 FPS = ~1.6 seconds between prints

// ============================================================================
// GLOBAL VARIABLES
// ============================================================================
// These variables persist across loop() iterations and store the system state.

// NeoPixel color order mode
enum ColorOrderMode {
  COLOR_ORDER_GRB,  // Green-Red-Blue (default for WS2812)
  COLOR_ORDER_RGB   // Red-Green-Blue (for some alternate strips)
};
ColorOrderMode pixelColorOrder = COLOR_ORDER_GRB;  // Default: GRB

// NeoPixel library object - will be reinitialized when color order changes
Adafruit_NeoPixel* pixels = nullptr;

// FFT buffers
// The FFT algorithm needs two arrays: real and imaginary parts
// After FFT, vReal contains frequency magnitudes, vImag is unused
double vReal[N_SAMPLES];  // Real part of FFT (input: time samples, output: frequency magnitudes)
double vImag[N_SAMPLES];  // Imaginary part of FFT (always zero for real audio, but FFT needs it)
ArduinoFFT<double> FFT(vReal, vImag, N_SAMPLES, SAMPLE_RATE);
// FFT library object - performs the actual frequency analysis
// Template parameter <double> means we use double precision (more accurate)

// Per-band smoothed levels (0..1) after auto-EQ and attack/release
// This is the "final" level for each band before auto-gain is applied
// These values are smoothed over time and normalized using statistics
float bandLevel[NUM_BANDS] = {0, 0, 0, 0};
// Initialized to zero (all bands start dark)

// Per-band history ring buffers for auto-EQ
// Each band maintains a circular buffer of recent energy measurements
// We use this to compute mean and standard deviation for statistical normalization
float bandHistory[NUM_BANDS][HISTORY_LEN];
// 2D array: [band number][history index]
// Stores the last HISTORY_LEN energy measurements for each band
int histIndex[NUM_BANDS] = {0, 0, 0, 0};  // Current write position in ring buffer
                                           // When we add a new value, we write here and increment
                                           // Wraps around using modulo (circular buffer)
int histCount[NUM_BANDS] = {0, 0, 0, 0};  // Number of valid samples in history buffer
                                           // Starts at 0, increases up to HISTORY_LEN
                                           // Used to know when we have enough data for statistics

// DC blocking filter state
// High-pass filter to remove DC offset (constant bias) from microphone
// DC offset can come from microphone bias, electrical noise, etc.
// We need to remove it because it doesn't represent audio content
float dcPrevX = 0.0f;  // Previous input sample (x[n-1] in filter equation)
float dcPrevY = 0.0f;  // Previous output sample (y[n-1] in filter equation)
// These persist across frames to maintain filter continuity

// Global auto-gain state
float g_levelMeanEMA = 0.05f;  // Exponential Moving Average of average band level
                                // Tracks the "typical" brightness across all bands
                                // Initialized to 0.05 (5%) as a starting guess
                                // This slowly adapts to the actual music level
                                // Used to compute gain multiplier for brightness adjustment

// Frame counter for debug output
static int frameCount = 0;  // Counts how many audio frames we've processed
                             // Used to throttle debug output (only print every N frames)
                             // Static means it persists across loop() calls but is local to this file

// Mode management
Mode currentMode = MODE_OFF;  // Current active mode
Mode pendingMode = MODE_OFF;   // Mode to switch to after red feedback
unsigned long modeSwitchTime = 0;  // Timestamp when mode switch was requested
bool modeSwitching = false;   // True when showing red feedback during mode switch

// Mapping mode state (for VpixelMapper iOS app)
bool isMappingMode = false;
int mappingCurrentIndex = -1;
int mappingTotalCount = 0;
Mode previousMode = MODE_OFF;
bool mappingFlashActive = false;
bool mappingFlashLEDState = false;
unsigned long mappingFlashLastChange = 0;
int mappingFlashCyclesRemaining = 0;

// Web server
WebServer server(80);  // HTTP server on port 80

// === ULTIMATE CYCLER GLOBALS ===
uint32_t cyclerTimeBase = 0;  // Master animation time base
uint8_t  cyclerSpeed     = 50;    // 25–150, milliseconds per update (higher = slower)
uint8_t  cyclerDensity   = 80;    // 10–200 → how stretched/compressed the rainbow is
int8_t   cyclerDirection  = 1;    // 1 or -1
uint8_t  cyclerStyle      = 0;    // 0=pastel sine (old), 1=vibrant primary, 2=theater chase, 3=strobe, 4=custom gradient

// Custom gradient mode variables
uint8_t  cyclerGradientNumColors = 2;  // 2-5 colors
uint8_t  cyclerGradientPixelsPerSegment = 8;  // 0-20 pixels per gradient segment
uint8_t  cyclerGradientColors[5][3] = {  // RGB for 5 colors
  {0, 0, 128},    // Color 0: Blue (default)
  {0, 200, 200},  // Color 1: Yellow/Cyan (default)
  {255, 0, 0},    // Color 2: Red (default)
  {0, 255, 0},    // Color 3: Green (default)
  {255, 0, 255}   // Color 4: Magenta (default)
};

const uint8_t GRADIENT_BLEND_HSV = 0;
const uint8_t GRADIENT_BLEND_RGB = 1;
uint8_t  cyclerGradientBlendMode = GRADIENT_BLEND_HSV;  // 0 = HSV, 1 = RGB linear

// Cycler mode pixel count
int cyclerPixels = 120;  // Number of pixels to use in cycler mode (1-totalPixelCount, default: all)

// Single color mode state
uint8_t singleColorR = 255;  // Red component (0-255, default: red)
uint8_t singleColorG = 0;    // Green component (0-255)
uint8_t singleColorB = 0;    // Blue component (0-255)
int singleColorPixels = 120;  // Number of pixels to use in single color mode (1-totalPixelCount, default: all)

// Button interrupt state
volatile bool g_buttonPressed = false;  // Flag set by ISR when button is pressed
volatile unsigned long g_lastInterruptMs = 0;  // Last interrupt time for debouncing

// Color organ configuration variables
int colorOrganPixelsPerChannel = 15;  // Number of pixels per channel (1-60, default: 15)
int colorOrganRepeats = 2;  // Number of times to repeat the pattern (1-10, default: 2)

// Color repeat mode: how colors are distributed
enum ColorRepeatMode {
  COLOR_MIRRORED,    // Colors mirrored: a,b,c,d,d,c,b,a
  COLOR_CONTINUOUS   // Colors continuous: a,b,c,d,a,b,c,d
};
ColorRepeatMode colorOrganColorMode = COLOR_MIRRORED;  // Default: mirrored

// Motion mode: how motion/visualization flows
enum MotionMode {
  MOTION_FORWARD,    // Motion flows forward (left to right)
  MOTION_MIRRORED    // Motion flows from both ends (mirrored)
};
MotionMode colorOrganMotionMode = MOTION_MIRRORED;  // Default: mirrored

// Visual mode: how brightness is applied
enum VisualMode {
  VISUAL_DIMMING,    // Dimming: all pixels in band get same color at calculated brightness
  VISUAL_VU          // VU meter: number of lit pixels varies with level
};
VisualMode colorOrganVisualMode = VISUAL_DIMMING;  // Default: dimming

// Pixel chase mode state
int pixelChaseCurrentIndex = 0;  // Current LED being lit (0 to pixelChasePixelCount-1)
uint8_t pixelChaseSpeed = 50;  // Delay in milliseconds (25-150, default: 50ms)
uint8_t pixelChaseR = 0;  // Red component (0-255, default: 0)
uint8_t pixelChaseG = 255;  // Green component (0-255, default: 255 for green)
uint8_t pixelChaseB = 0;  // Blue component (0-255, default: 0)
int pixelChasePixelCount = 10;  // Number of pixels to cycle through (1-totalPixelCount, default: 10)

// Random color organ mode state
int randomColorOrganPixelMap[MAX_PIXELS];  // Maps LED index to band number (0-3) or -1 if unused
unsigned long randomColorOrganLastReshuffle = 0;  // Timestamp of last pixel reshuffle
const unsigned long RANDOM_COLOR_ORGAN_RESHUFFLE_INTERVAL_MS = 10000;  // Reshuffle every 10 seconds

// Clamp pixel-dependent settings whenever total pixel count changes
void clampPixelDependentValues() {
  if (totalPixelCount < 1) totalPixelCount = 1;
  if (totalPixelCount > MAX_PIXELS) totalPixelCount = MAX_PIXELS;

  if (cyclerPixels < 1) cyclerPixels = 1;
  if (cyclerPixels > MAX_PIXELS) cyclerPixels = MAX_PIXELS;
  
  if (singleColorPixels < 1) singleColorPixels = 1;
  if (singleColorPixels > MAX_PIXELS) singleColorPixels = MAX_PIXELS;
  
  if (pixelChasePixelCount < 1) pixelChasePixelCount = 1;
  if (pixelChasePixelCount > MAX_PIXELS) pixelChasePixelCount = MAX_PIXELS;
}

// EEPROM storage addresses (ESP32-C3 has EEPROM emulation)
#define EEPROM_SIZE 512  // Allocate 512 bytes for settings storage
#define EEPROM_MAGIC 0xABCE  // Magic number to verify EEPROM is initialized (changed to force re-init after layout change)
#define EEPROM_ADDR_MAGIC 0  // Address for magic number (2 bytes)
#define EEPROM_ADDR_CURRENT_MODE 2  // Address for current mode (1 byte)
#define EEPROM_ADDR_GLOBAL_BRIGHTNESS 3  // Address for global brightness (1 byte)
#define EEPROM_ADDR_COLOR_ORDER 4  // Address for pixel color order (1 byte)
#define EEPROM_ADDR_BAND_COLORS 5  // Address for band colors (4 bands * 3 RGB = 12 bytes)
#define EEPROM_ADDR_COLOR_ORGAN_CONFIG 17  // Address for color organ config (pixels/channel, repeats, modes)
#define EEPROM_ADDR_CYCLER_CONFIG 22  // Address for cycler config (26 bytes: speed, brightness, pixels(2), style, density, direction, gradientNumColors, gradientPixels, 5 colors × 3 RGB, blend mode)
#define EEPROM_ADDR_SINGLE_COLOR_CONFIG 48  // Address for single color config (RGB, brightness, pixels(2) = 6 bytes)
#define EEPROM_ADDR_RANDOM_COLOR_ORGAN_PIXELS 54  // Address for random color organ pixels (2 bytes)
#define EEPROM_ADDR_PIXEL_CHASE_CONFIG 56  // Address for pixel chase config (speed, R, G, B, pixelCount(2) = 6 bytes)
#define EEPROM_ADDR_TOTAL_PIXEL_COUNT 62  // Address for total pixel count (2 bytes, little endian)

// Precomputed sine table for cycler mode (360 values, 0-255 range)
const uint8_t sineTable[360] = {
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

// ============================================================================
// BUTTON INTERRUPT SERVICE ROUTINE
// ============================================================================

// Button interrupt handler - called when button is pressed
// Must be in IRAM (Instruction RAM) for fast interrupt response
// Debounces button presses to prevent multiple triggers from single press
void IRAM_ATTR onButtonISR() {
  unsigned long now = millis();
  // Debounce: ignore if within BUTTON_DEBOUNCE_MS of last press
  // This prevents multiple triggers from button bounce
  // Max 500ms to allow 1 second mode switch cycle (1s red + processing time)
  if (now - g_lastInterruptMs < BUTTON_DEBOUNCE_MS) return;
  g_lastInterruptMs = now;
  g_buttonPressed = true;  // Set flag for main loop to process
}

// ============================================================================
// UTILITY FUNCTIONS
// ============================================================================
// Small helper functions used throughout the code

// Simple 1st order high-pass filter to remove DC offset
// This is a digital filter that removes constant bias (DC) from the audio signal
// DC offset would show up as energy at 0 Hz (not real audio content)
// The filter equation: y[n] = x[n] - x[n-1] + 0.995 * y[n-1]
// This creates a high-pass response that blocks very low frequencies
// The 0.995 coefficient controls the cutoff frequency (higher = lower cutoff)
static inline float dcBlock(float x) {
  // Compute filter output using previous input and output
  // This is a first-order IIR (Infinite Impulse Response) filter
  float y = x - dcPrevX + 0.995f * dcPrevY;
  // x - dcPrevX: difference between current and previous input (high-pass component)
  // 0.995f * dcPrevY: feedback term that maintains filter state (smoothing)
  
  // Update filter state for next call
  dcPrevX = x;  // Save current input as "previous" for next frame
  dcPrevY = y;  // Save current output as "previous" for next frame
  
  return y;  // Return filtered sample (DC removed)
}

// Triangular band weight function
// Returns how much a given frequency contributes to a specific band
// Uses triangular (linear) weighting: peak at center, linear falloff to edges
// This creates smooth transitions between bands (no harsh cutoffs)
// Example: Band centered at 300 Hz, width 120 Hz
//   - At 300 Hz: weight = 1.0 (full contribution)
//   - At 360 Hz: weight = 0.5 (half contribution, halfway to edge)
//   - At 420 Hz: weight = 0.0 (no contribution, outside band)
static inline float bandWeight(int b, float freq) {
  float c = bandCenter[b];  // Get the center frequency for this band (e.g., 300 Hz)
  float w = bandWidth[b];   // Get the width (half-width) for this band (e.g., 120 Hz)
  float d = fabsf(freq - c);  // Distance from center frequency (absolute value)
  
  // If frequency is outside the band width, return zero weight
  if (d >= w) return 0.0f;  // Frequency is beyond the band edges, no contribution
  
  // Linear falloff: weight decreases linearly from center to edge
  // At center (d=0): weight = 1.0 - 0/w = 1.0 (full)
  // At edge (d=w): weight = 1.0 - w/w = 0.0 (zero)
  return 1.0f - (d / w);  // Triangular (linear) weighting function
}

// Standard normal CDF (Cumulative Distribution Function) approximation using erf
// This converts a z-score (standardized value) into a probability (0..1)
// CDF tells us: "What percentage of values are below this z-score?"
// We use this to answer: "How unusual/exciting is this energy level compared to typical?"
// Formula: CDF(z) = 0.5 * (1 + erf(z / sqrt(2)))
//   - z = 0 → CDF = 0.5 (50% of values below, 50% above = typical)
//   - z = 1 → CDF ≈ 0.84 (84% below, 16% above = somewhat high)
//   - z = 2 → CDF ≈ 0.98 (98% below, 2% above = very high)
//   - z = -1 → CDF ≈ 0.16 (16% below, 84% above = somewhat low)
static inline float normalCDF(float z) {
  // Compute standard normal CDF using error function (erf)
  // erf is a built-in math function that approximates the error function
  // We divide z by sqrt(2) to convert to standard normal distribution
  // sqrt(2) ≈ 1.4142135623730951 (precomputed for efficiency)
  return 0.5f * (1.0f + erff(z / 1.4142135623730951f));
  // Result is in range [0..1] representing cumulative probability
}

// ============================================================================
// I2S SETUP
// ============================================================================
// Configures the ESP32's I2S peripheral to read digital audio from the INMP441 microphone
// I2S is a hardware protocol that handles the low-level timing and data transfer
// This function sets up all the parameters needed for the microphone to work

void setupI2S() {
  // Configure I2S driver parameters
  // This structure tells the ESP32 how to communicate with the microphone
  i2s_config_t i2s_config = {
    .mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_RX),
    // MASTER = ESP32 generates the clock signals (controls timing)
    // RX = Receive mode (we're reading from microphone, not sending to speaker)
    
    .sample_rate = SAMPLE_RATE,  // 16 kHz - how many samples per second to capture
                                  // This must match what the microphone expects
    
    .bits_per_sample = I2S_BITS_PER_SAMPLE_32BIT,  // 32-bit container for 24-bit data
                                                     // INMP441 outputs 24-bit samples, but I2S
                                                     // protocol uses 32-bit words (left-justified)
                                                     // We'll extract the 24 bits later
    
    .channel_format = I2S_CHANNEL_FMT_ONLY_LEFT,  // Only use left channel
                                                    // Since L/R pin is tied to GND, mic always
                                                    // outputs on left channel
    
    .communication_format = (i2s_comm_format_t)(
        I2S_COMM_FORMAT_I2S | I2S_COMM_FORMAT_I2S_MSB),
    // I2S standard format with MSB (Most Significant Bit) first
    // This matches the INMP441's output format
    
    .intr_alloc_flags = 0,  // No special interrupt allocation (use defaults)
    
    .dma_buf_count = 4,     // Number of DMA (Direct Memory Access) buffers
                             // DMA allows data transfer without CPU involvement
                             // More buffers = smoother operation, more RAM usage
                             // 4 is a good balance
    
    .dma_buf_len = 256,     // Size of each DMA buffer in samples
                             // Larger = less CPU interrupts, more latency
                             // Smaller = more interrupts, less latency
                             // 256 matches our FFT size for efficiency
    
    .use_apll = false,      // Don't use Audio PLL (Phase Locked Loop)
                             // APLL provides more accurate clock, but not needed here
    
    .tx_desc_auto_clear = false,  // Not used in RX mode (we're receiving, not transmitting)
    
    .fixed_mclk = 0         // Don't fix master clock (use default)
  };

  // Configure which GPIO pins to use for I2S signals
  // This connects the software configuration to physical pins
  i2s_pin_config_t pin_config = {
    .bck_io_num   = I2S_SCK_PIN,      // GPIO 6: Bit clock (synchronizes each bit)
    .ws_io_num    = I2S_WS_PIN,       // GPIO 7: Word select (left/right channel indicator)
    .data_out_num = I2S_PIN_NO_CHANGE, // Not used (we're only receiving)
    .data_in_num  = I2S_SD_PIN        // GPIO 2: Serial data (actual audio samples)
  };

  // Install the I2S driver with our configuration
  // This initializes the hardware and allocates DMA buffers
  i2s_driver_install(I2S_PORT, &i2s_config, 0, NULL);
  
  // Set the pin configuration
  // This tells the hardware which pins to use
  i2s_set_pin(I2S_PORT, &pin_config);
  
  // Clear the DMA buffer (fill with zeros)
  // This ensures we start with clean data (no garbage from memory)
  i2s_zero_dma_buffer(I2S_PORT);
}

// ============================================================================
// AUDIO FRAME CAPTURE
// ============================================================================
// This function reads raw audio samples from the microphone, processes them,
// and prepares them for FFT analysis. It's the first step in the audio pipeline.

// Reads one block from I2S, converts to normalized floats, applies DC-block
// and Hann window, prepares vReal/vImag for FFT
void captureAudioFrame() {
  // Static buffer to hold raw 32-bit integer samples from I2S
  // Static means it persists across function calls (saves stack space)
  static int32_t rawBuffer[N_SAMPLES];
  size_t bytesRead = 0;  // Will be filled with actual number of bytes read

  // Read N_SAMPLES (256) samples from I2S into rawBuffer
  // This is a blocking call - it waits until data is available
  // portMAX_DELAY means wait forever (no timeout)
  // I2S hardware automatically fills DMA buffers, we just read from them
  i2s_read(I2S_PORT, (void *)rawBuffer, sizeof(rawBuffer), &bytesRead, portMAX_DELAY);

  // Calculate how many actual samples we got (each sample is 4 bytes = int32_t)
  int samplesRead = bytesRead / sizeof(int32_t);
  
  // Safety check: if we got no data, fill buffers with zeros and exit
  // This prevents crashes if microphone disconnects or I2S has issues
  if (samplesRead <= 0) {
    // Fill with zeros if no data (silence)
    for (int i = 0; i < N_SAMPLES; ++i) {
      vReal[i] = 0.0;  // Real part = 0 (no signal)
      vImag[i] = 0.0;  // Imaginary part = 0 (always zero for real audio)
    }
    return;  // Exit early, nothing to process
  }

  // Process each sample: convert to float, remove DC, apply window
  // This loop transforms raw integer samples into FFT-ready floating-point data
  for (int i = 0; i < N_SAMPLES; ++i) {
    float x = 0.0f;  // Initialize to zero (silence)
    
    // Only process samples we actually received (in case read was short)
    if (i < samplesRead) {
      // Extract 24-bit audio data from 32-bit container
      // INMP441 outputs 24-bit samples left-justified in 32-bit words
      // Left-justified means: bits 31-8 contain data, bits 7-0 are zero
      // Shift right by 8 to get the 24-bit value in the lower 24 bits
      int32_t s24 = rawBuffer[i] >> 8;
      
      // Normalize to floating-point range approximately -1.0 to +1.0
      // 24-bit signed integer range: -8388608 to +8388607
      // Dividing by 8388608.0f converts to [-1.0, +1.0] range
      // This makes the values easier to work with in math operations
      x = (float)s24 / 8388608.0f;
    }
    // If i >= samplesRead, x stays 0.0 (padding with zeros)

    // Remove DC offset using high-pass filter
    // DC offset is constant bias that doesn't represent audio content
    // This filter removes very low frequencies (< ~1 Hz)
    x = dcBlock(x);

    // Apply Hann (Hanning) window function
    // Windowing reduces spectral leakage in FFT by tapering the edges
    // Without windowing, sharp edges at frame boundaries create artifacts
    // Hann window: smooth rise from 0 at start, peak in middle, smooth fall to 0 at end
    // Formula: w = 0.5 * (1 - cos(2π * i / (N-1)))
    // This creates a bell-shaped curve that tapers the signal at edges
    float w = 0.5f * (1.0f - cosf(2.0f * PI * i / (N_SAMPLES - 1)));
    
    // Multiply signal by window (taper the edges)
    vReal[i] = x * w;  // Windowed signal goes into real part
    vImag[i] = 0.0;    // Imaginary part is always zero for real audio signals
                       // (Real audio has no imaginary component, only FFT creates imaginary parts)
  }
  // After this loop, vReal[] contains windowed, DC-blocked, normalized samples
  // ready for FFT processing

#if DEBUG_RAW_SAMPLES
  if (frameCount % DEBUG_FRAME_COUNT == 0) {
    float minVal = 1e6f, maxVal = -1e6f, sumAbs = 0.0f;
    for (int i = 0; i < 8 && i < N_SAMPLES; ++i) {
      float v = (float)vReal[i];
      if (v < minVal) minVal = v;
      if (v > maxVal) maxVal = v;
      sumAbs += fabsf(v);
    }
    Serial.printf("Raw samples (first 8): min=%.4f max=%.4f avgAbs=%.4f\n",
                  minVal, maxVal, sumAbs / 8.0f);
  }
#endif
}

// ============================================================================
// FFT + BAND ENERGY COMPUTATION
// ============================================================================

// Performs FFT and computes energy per band using triangular band weights
// Returns energy[] array with one value per band
void computeBandEnergies(float energy[NUM_BANDS]) {
  // Run FFT
  FFT.windowing(FFT_WIN_TYP_RECTANGLE, FFT_FORWARD);  // rectangle because we already applied Hann
  FFT.compute(FFT_FORWARD);
  FFT.complexToMagnitude();  // magnitudes now in vReal[]

  // Initialize accumulators
  float bandAccum[NUM_BANDS]     = {0};
  float bandWeightSum[NUM_BANDS] = {0};

  // Process FFT bins to compute energy in each frequency band
  // FFT output: bin 0 = DC (we ignore), bins 1 to N/2-1 = positive frequencies
  // Bins N/2 to N-1 are mirror images (negative frequencies, we ignore)
  int half = N_SAMPLES / 2;  // Only first half of bins contain unique frequency data
                              // Second half is mirror (Nyquist theorem)
  
  // Loop through each frequency bin (skip bin 0 = DC component)
  for (int k = 1; k < half; ++k) {
    // Calculate the actual frequency this bin represents
    // Formula: frequency = (bin_number * sample_rate) / total_samples
    // Example: bin 1 @ 16 kHz, 256 samples = 1 * 16000 / 256 = 62.5 Hz
    //          bin 2 = 125 Hz, bin 3 = 187.5 Hz, etc.
    float freq = (float)k * (float)SAMPLE_RATE / (float)N_SAMPLES;
    
    // Get the magnitude (energy) at this frequency
    // After complexToMagnitude(), vReal[k] contains the magnitude
    // Magnitude = sqrt(real^2 + imag^2), represents how much energy is at this frequency
    float mag  = (float)vReal[k];

    // Distribute this frequency's energy across bands using triangular weighting
    // A single frequency can contribute to multiple bands (with different weights)
    // This creates smooth transitions between bands (no harsh cutoffs)
    for (int b = 0; b < NUM_BANDS; ++b) {
      // Get the weight for this frequency in this band (0.0 to 1.0)
      // Weight depends on how close frequency is to band center
      float w = bandWeight(b, freq);
      
      // Only accumulate if this frequency contributes to this band
      if (w > 0.0f) {
        // Add weighted magnitude to band accumulator
        // This sums up all the energy in this band, weighted by frequency
        bandAccum[b]     += mag * w;  // Weighted energy contribution
        bandWeightSum[b] += w;        // Sum of weights (for normalization later)
      }
    }
  }
  // After this loop, bandAccum[] contains total weighted energy per band
  // and bandWeightSum[] contains the sum of weights (for averaging)

  // Compute normalized energy per band
  for (int b = 0; b < NUM_BANDS; ++b) {
    if (bandWeightSum[b] > 0.0f) {
      energy[b] = bandAccum[b] / bandWeightSum[b];
    } else {
      energy[b] = 0.0f;
    }
  }
}

// ============================================================================
// PER-BAND AUTO-EQ / NORMALIZATION
// ============================================================================

// Updates bandLevel[b] using history, mean/stddev, normal CDF, and attack/release
void updateBandLevels(float energy[NUM_BANDS]) {
  for (int b = 0; b < NUM_BANDS; ++b) {
    // Step 1: Transform raw energy to log scale for history
    float val = log1pf(LOG_SCALE * energy[b]);

    // Step 2: Push into ring buffer
    int idx = histIndex[b];
    bandHistory[b][idx] = val;
    histIndex[b] = (idx + 1) % HISTORY_LEN;
    if (histCount[b] < HISTORY_LEN) {
      histCount[b]++;
    }

    // Step 3: Compute mean and standard deviation from history
    // These statistics tell us what's "typical" for this band
    // Mean = average energy level (what's normal)
    // Stddev = how much variation there is (how spread out the values are)
    // We'll use these to determine if current energy is "unusual" (exciting)
    float mean = 0.0f;      // Average value (will be computed)
    float variance = 0.0f;  // Variance = average squared deviation from mean
    int n = histCount[b];   // Number of valid samples in history

    if (n > 0) {
      // First pass: compute mean (average)
      // Sum all values in history buffer
      for (int i = 0; i < n; ++i) {
        mean += bandHistory[b][i];  // Add each historical value
      }
      mean /= (float)n;  // Divide by count to get average
      // Now mean represents the "typical" energy level for this band

      // Second pass: compute variance (measure of spread)
      // Variance = average of (value - mean)^2
      // High variance = values are spread out (lots of variation)
      // Low variance = values are clustered (consistent levels)
      for (int i = 0; i < n; ++i) {
        float diff = bandHistory[b][i] - mean;  // Deviation from mean
        variance += diff * diff;  // Square the deviation (always positive)
      }
      variance /= (float)n;  // Average of squared deviations
    }
    // If n == 0, mean and variance stay 0 (no history yet)

    // Standard deviation = square root of variance
    // This puts the measure of spread back in the same units as the data
    // We add a tiny epsilon (1e-6) to prevent division by zero later
    // If variance is exactly 0 (all values identical), sigma = 0.001 (safe)
    float sigma = sqrtf(variance + 1e-6f);

    // Step 4: Compute target brightness level using statistical normalization
    // This is the "auto-EQ" magic: we determine how exciting the current energy is
    // relative to what's typical for this band, then map that to a 0..1 brightness
    float target = 0.0f;  // Target brightness (0 = off, 1 = full brightness)

    if (n < MIN_HISTORY) {
      // Not enough history yet: use simple fallback normalization
      // We haven't learned what's "typical" yet, so just scale the value
      // This prevents weird behavior during the first few frames
      target = val * 2.0f;  // Scale factor (tuned by ear, can be adjusted)
      if (target < 0.0f) target = 0.0f;   // Clamp to minimum
      if (target > 1.0f) target = 1.0f;   // Clamp to maximum
      // Simple approach: just multiply by constant and clamp
    } else {
      // We have enough history: use advanced statistical method
      
      // Check for silence (very small stddev and mean near zero)
      // If the band has been consistently near zero, it's probably silent
      // Don't try to normalize silence - just turn it off
      if (sigma < 0.01f && fabsf(mean) < 0.01f) {
        target = 0.0f;  // Silence detected, turn off this band
      } else {
        // Compute z-score (standardized value)
        // z-score tells us: "How many standard deviations is this value from the mean?"
        // z = 0 → exactly at mean (typical)
        // z = 1 → one stddev above mean (somewhat high)
        // z = 2 → two stddevs above mean (very high)
        // z = -1 → one stddev below mean (somewhat low)
        float z = (val - mean) / sigma;
        // Formula: (value - average) / standard_deviation

        // Compute normal CDF (Cumulative Distribution Function)
        // CDF converts z-score to probability: "What % of values are below this?"
        // CDF(0) = 0.5 (50% below, 50% above = typical)
        // CDF(1) ≈ 0.84 (84% below, 16% above = somewhat high)
        // CDF(2) ≈ 0.98 (98% below, 2% above = very high)
        float cdf = normalCDF(z);

        // Map CDF to "above typical" range
        // We only care about values above the mean (exciting moments)
        // CDF range [0.5..1.0] means "above typical" → map to [0..1]
        // CDF range [0..0.5] means "below typical" → map to 0 (not exciting)
        float t = (cdf - 0.5f) * 2.0f;  // Scale [0.5..1] → [0..1], [0..0.5] → negative
        if (t < 0.0f) t = 0.0f;   // Clamp negative to 0 (below typical = not exciting)
        if (t > 1.0f) t = 1.0f;   // Clamp to maximum (shouldn't happen, but safety)

        // Apply gamma correction to brighten mid-range values
        // pow(t, 0.8) makes values closer to 1.0 more common
        // This gives better visual response in the middle brightness range
        // Without gamma: linear response (0.5 → 0.5 brightness)
        // With gamma 0.8: curved response (0.5 → ~0.57 brightness, brighter)
        target = powf(t, CDF_GAMMA);
      }
    }
    // After this, target is a 0..1 value representing "how exciting is this moment"
    // relative to the band's typical behavior

    // Step 5: Apply attack/release smoothing (envelope follower)
    // The target value can change rapidly, but we want smooth LED response
    // Attack = fast response to increases (brightening)
    // Release = slow response to decreases (dimming)
    // This creates the classic "punchy" visual effect: quick rise, slow fall
    float cur = bandLevel[b];  // Get current smoothed level (from previous frame)
    
    // Choose smoothing coefficient based on direction of change
    // If target > current: brightness is increasing → use fast attack
    // If target < current: brightness is decreasing → use slow release
    float alpha = (target > cur) ? ATTACK : RELEASE;
    
    // Exponential smoothing: blend current value toward target
    // Formula: new = (1 - alpha) * current + alpha * target
    // This is a weighted average: alpha controls how much we move toward target
    // alpha = 0.35 (attack): move 35% of the way each frame (fast)
    // alpha = 0.12 (release): move 12% of the way each frame (slow)
    // Result: quick response to beats, smooth decay after
    cur = (1.0f - alpha) * cur + alpha * target;

    // Safety clamp: ensure value stays in valid range
    // Shouldn't be necessary, but prevents any numerical errors
    if (cur < 0.0f) cur = 0.0f;   // Can't go below zero
    if (cur > 1.0f) cur = 1.0f;   // Can't go above one

    // Save smoothed level for next frame and for LED mapping
    bandLevel[b] = cur;
    // After this, bandLevel[b] is a smooth 0..1 value ready for auto-gain
  }

#if DEBUG_BAND_LEVELS
  if (frameCount % DEBUG_FRAME_COUNT == 0) {
    Serial.print("bandLevel: ");
  for (int b = 0; b < NUM_BANDS; ++b) {
    Serial.print(bandLevel[b], 3);
    Serial.print(" ");
  }
  Serial.println();
  }
#endif
}

// ============================================================================
// GLOBAL AUTO-GAIN
// ============================================================================

// Global auto-gain: adapts overall brightness to music volume
// This makes the display work well at both quiet and loud volumes
// It's like an automatic volume knob that keeps LEDs "lively" regardless of input
// Computes average level, updates EMA, computes gain, and returns scaled levels
// Input: bandLevel[] (0..1 per band, already smoothed by auto-EQ)
// Output: scaledLevel[] (0..1 per band, scaled by auto-gain, ready for LED mapping)
void applyAutoGain(float scaledLevel[NUM_BANDS]) {
  // Step 1: Compute average brightness across all bands
  // This tells us the overall "loudness" of the current frame
  // If all bands are high → music is loud → we might need to reduce gain
  // If all bands are low → music is quiet → we might need to increase gain
  float avgLevel = 0.0f;
  for (int b = 0; b < NUM_BANDS; ++b) {
    avgLevel += bandLevel[b];  // Sum all band levels
  }
  avgLevel /= (float)NUM_BANDS;  // Divide by count to get average
  // avgLevel is now 0..1 representing average brightness across all bands

  // Step 2: Update exponential moving average (EMA) of average level
  // EMA is a weighted average that gives more weight to recent values
  // This tracks the "typical" average brightness over time (slowly adapting)
  // Formula: EMA_new = (1 - alpha) * EMA_old + alpha * current_value
  // alpha = 0.02 means: 2% new value, 98% old value (very slow adaptation)
  // This creates a slowly-changing baseline that represents "normal" loudness
  g_levelMeanEMA = (1.0f - EMA_ALPHA) * g_levelMeanEMA + EMA_ALPHA * avgLevel;
  // g_levelMeanEMA now represents the "typical" average brightness over the last ~50 frames

  // Step 3: Compute gain multiplier
  // Gain adjusts brightness to keep average near TARGET_MEAN_LEVEL
  // Formula: gain = target / actual
  // If actual is high → gain is low (dim the display)
  // If actual is low → gain is high (brighten the display)
  // Example: target=0.3, actual=0.1 → gain=3.0 (brighten 3x)
  //          target=0.3, actual=0.6 → gain=0.5 (dim by 50%)
  float gain = TARGET_MEAN_LEVEL / (g_levelMeanEMA + GAIN_EPSILON);
  // GAIN_EPSILON prevents division by zero if EMA is exactly 0 (silence)

  // Step 4: Clamp gain to safe range
  // Prevent gain from going too extreme (which could cause instability or poor visuals)
  if (gain < GAIN_MIN) gain = GAIN_MIN;  // Minimum 0.5x (can dim by 50% max)
  if (gain > GAIN_MAX) gain = GAIN_MAX;   // Maximum 10x (can brighten by 10x max)
  // After clamping, gain is in range [0.5, 10.0]

  // Step 5: Apply gain to each band level
  // Multiply each band's level by the gain to adjust overall brightness
  // This makes quiet music brighter and loud music dimmer (relative to target)
for (int b = 0; b < NUM_BANDS; ++b) {
    float level = bandLevel[b] * gain;  // Scale by gain multiplier
    if (level < 0.0f) level = 0.0f;     // Clamp to minimum (safety)
    if (level > 1.0f) level = 1.0f;     // Clamp to maximum (safety)
    scaledLevel[b] = level;  // Store scaled level for LED mapping
  }
  // After this loop, scaledLevel[] contains brightness-adjusted levels
  // ready to be converted to LED colors

#if DEBUG_AUTO_GAIN
  if (frameCount % DEBUG_FRAME_COUNT == 0) {
    Serial.printf("autoGain: avgLevel=%.3f EMA=%.3f gain=%.2f\n",
                  avgLevel, g_levelMeanEMA, gain);
  }
#endif
}

// ============================================================================
// LED MAPPING
// ============================================================================

// Maps scaled band levels to NeoPixel colors and updates display
// Input: scaledLevel[] (0..1 per band, already auto-gained)
// Supports multiple visual modes: dimming (forward/mirrored) and VU meter (forward/mirrored)
// Supports multiple color layouts: mirrored (a,b,c,d,d,c,b,a) and continuous (a,b,c,d,a,b,c,d)
void updateLEDs(float scaledLevel[NUM_BANDS]) {
  // Auto-calculate pixels per channel and repeats to use all available pixels
  // This ensures Color Organ mode respects the global totalPixelCount setting
  int pixelsPerChannel = colorOrganPixelsPerChannel;
  int repeats = colorOrganRepeats;
  
  // Clamp configuration values to valid ranges
  if (pixelsPerChannel < 1) pixelsPerChannel = 1;
  if (pixelsPerChannel > 60) pixelsPerChannel = 60;
  if (repeats < 1) repeats = 1;
  if (repeats > 10) repeats = 10;
  
  // Calculate how many pixels the current config would use
  int configuredPixels = repeats * NUM_BANDS * pixelsPerChannel;
  
  // If configured pixels don't match totalPixelCount, auto-adjust
  // This makes Color Organ mode automatically use all available pixels
  if (configuredPixels != totalPixelCount) {
    // Maintain the repeat count and adjust pixels per channel to fill the strip
    pixelsPerChannel = totalPixelCount / (repeats * NUM_BANDS);
    if (pixelsPerChannel < 1) pixelsPerChannel = 1;
  }
  
  // Calculate total pixels - allow overflow, will be clamped during pixel addressing
  // This ensures we use ALL available pixels, filling to the end even if pattern doesn't divide evenly
  int totalPixelsUsed = totalPixelCount;
  
  // Note: We don't clear pixels here - just overwrite what we need to update
  // This is more efficient and prevents flicker
  
  // Calculate total pixels per band based on repeats
  int pixelsPerBand = pixelsPerChannel * repeats;
  
  // Process each frequency band and update its corresponding LEDs
  for (int b = 0; b < NUM_BANDS; ++b) {
    // Get the brightness level for this band (0..1, already auto-gained)
    float level = scaledLevel[b];
    
    // Safety clamp (shouldn't be necessary, but ensures valid range)
    if (level < 0.0f) level = 0.0f;   // Can't be negative
    if (level > 1.0f) level = 1.0f;   // Can't exceed 1.0

    // Calculate pixel ranges for this band based on color mode
    // Color mode determines how bands are distributed across the strip
    int bandPixelIndices[MAX_PIXELS];  // Array to store which LEDs belong to this band
    int bandPixelCount = 0;     // How many LEDs are assigned to this band
    
    if (colorOrganColorMode == COLOR_MIRRORED) {
      // Mirrored mode: a,b,c,d,d,c,b,a pattern
      // Pattern: Band 0 (red/low) on outside, Band 3 (purple/high) in middle
      // With "repeats" repeats, we have: first half forward (a,b,c,d repeated), second half mirrored (d,c,b,a repeated)
      // Example with 2 repeats, 15 pixels/channel: 
      //   Pattern: a(0-14), b(15-29), c(30-44), d(45-59), d(60-74), c(75-89), b(90-104), a(105-119)
      //   So band 0 appears at: 0-14 and 105-119
      //   So band 1 appears at: 15-29 and 90-104
      //   So band 2 appears at: 30-44 and 75-89
      //   So band 3 appears at: 45-59 and 60-74
      int totalPixelsPerRepeat = NUM_BANDS * pixelsPerChannel;
      int halfRepeats = (repeats + 1) / 2;  // Number of forward repeats (first half)
      
      // Left side: bands go in order 0,1,2,3 (a,b,c,d) for forward repeats only
      // Only process the first half of repeats (the forward ones)
      for (int r = 0; r < halfRepeats; ++r) {
        int leftStart = (r * totalPixelsPerRepeat) + (b * pixelsPerChannel);
        int leftEnd = leftStart + pixelsPerChannel;
        if (leftEnd > totalPixelsUsed) leftEnd = totalPixelsUsed;
        if (leftStart < totalPixelsUsed) {
          for (int i = leftStart; i < leftEnd && i < totalPixelsUsed && bandPixelCount < MAX_PIXELS; ++i) {
            bandPixelIndices[bandPixelCount++] = i;
          }
        }
      }
      
      // Right side: bands go in reverse order 3,2,1,0 (d,c,b,a) - mirrored
      // Process the second half of repeats (the mirrored ones)
      // The right side mirrors the left side, working from the end backward
      int mirroredRepeats = repeats - halfRepeats;  // Number of mirrored repeats (second half)
      for (int r = 0; r < mirroredRepeats; ++r) {
        // Calculate position from the right: the r-th mirrored repeat from the right
        // In the mirrored repeat, band b appears at mirrored band position
        int rightBandPos = NUM_BANDS - 1 - b;  // Band 0 -> pos 3, Band 1 -> pos 2, Band 2 -> pos 1, Band 3 -> pos 0
        // Right side: start from end, go back (r+1) full repeats, then add mirrored band
        int rightSideBase = totalPixelsUsed - ((r + 1) * totalPixelsPerRepeat);
        int rightStart = rightSideBase + (rightBandPos * pixelsPerChannel);
        int rightEnd = rightStart + pixelsPerChannel;
        // Clamp bounds
        if (rightStart < 0) rightStart = 0;
        if (rightEnd > totalPixelsUsed) rightEnd = totalPixelsUsed;
        if (rightStart < totalPixelsUsed && rightEnd > rightStart) {
          for (int i = rightStart; i < rightEnd && i < totalPixelsUsed && bandPixelCount < MAX_PIXELS; ++i) {
            bandPixelIndices[bandPixelCount++] = i;
          }
        }
      }
    } else {
      // Continuous mode: a,b,c,d,a,b,c,d pattern
      // Bands repeat sequentially across the strip
      int totalPixelsPerRepeat = NUM_BANDS * pixelsPerChannel;
      for (int r = 0; r < repeats; ++r) {
        int start = (r * totalPixelsPerRepeat) + (b * pixelsPerChannel);
        int end = start + pixelsPerChannel;
        // Clamp to actual pixels being used
        if (end > totalPixelsUsed) end = totalPixelsUsed;
        for (int i = start; i < end && i < totalPixelsUsed && bandPixelCount < MAX_PIXELS; ++i) {
          bandPixelIndices[bandPixelCount++] = i;
        }
      }
    }
    
    // Now apply visual mode to determine how to light these pixels
    if (colorOrganVisualMode == VISUAL_DIMMING) {
      // Dimming mode: all pixels in band get same color at calculated brightness
      
      // Apply LED gamma correction for perceptual brightness
      float gval = powf(level, LED_GAMMA);
      // brightness is 0-1, scale to 0-255 range, then apply global brightness
      float brightness = gval * 255.0f;
      float globalBrightnessScale = (float)globalBrightness / 255.0f;
      brightness = brightness * globalBrightnessScale;
      
      // Calculate RGB values: bandColor is 0-255, brightness is 0-255 (scaled by global brightness)
      // Scale bandColor by brightness/255 to get final 0-255 range
      uint8_t r = (uint8_t)((bandColor[b][0] * brightness) / 255.0f);
      uint8_t g = (uint8_t)((bandColor[b][1] * brightness) / 255.0f);
      uint8_t bl = (uint8_t)((bandColor[b][2] * brightness) / 255.0f);
      
      if (colorOrganMotionMode == MOTION_FORWARD) {
        // Forward: fill pixels left to right
        for (int i = 0; i < bandPixelCount; ++i) {
          pixels->setPixelColor(bandPixelIndices[i], pixels->Color(r, g, bl));
        }
      } else {
        // Mirrored: fill from both ends simultaneously
        // Fill from start and end, meeting in the middle
        int halfCount = bandPixelCount / 2;
        for (int i = 0; i < halfCount; ++i) {
          pixels->setPixelColor(bandPixelIndices[i], pixels->Color(r, g, bl));
          if (bandPixelCount - 1 - i >= 0) {
            pixels->setPixelColor(bandPixelIndices[bandPixelCount - 1 - i], pixels->Color(r, g, bl));
          }
        }
        // If odd number, light the middle pixel
        if (bandPixelCount % 2 == 1) {
          pixels->setPixelColor(bandPixelIndices[halfCount], pixels->Color(r, g, bl));
        }
      }
    } else {
      // VU meter mode: number of lit pixels varies with level
      // Calculate how many pixels to light based on level
      int numLit = (int)(level * pixelsPerChannel);
      if (numLit < 0) numLit = 0;
      if (numLit > pixelsPerChannel) numLit = pixelsPerChannel;
      
      // Full brightness RGB (no dimming, just on/off) - use full defined colors
      // Scale by global brightness
      float globalBrightnessScale = (float)globalBrightness / 255.0f;
      uint8_t redVal = (uint8_t)(bandColor[b][0] * globalBrightnessScale);
      uint8_t greenVal = (uint8_t)(bandColor[b][1] * globalBrightnessScale);
      uint8_t blueVal = (uint8_t)(bandColor[b][2] * globalBrightnessScale);
      
      if (colorOrganMotionMode == MOTION_FORWARD) {
        // Forward: light pixels from start, left to right
        // For each repeat, light numLit pixels from the start of that repeat's pixels
        // Each repeat has pixelsPerChannel pixels for this band
        for (int repeatIdx = 0; repeatIdx < repeats; ++repeatIdx) {
          // Calculate start index for this repeat within bandPixelIndices
          int repeatStartIdx = repeatIdx * pixelsPerChannel;
          int repeatEndIdx = repeatStartIdx + pixelsPerChannel;
          if (repeatEndIdx > bandPixelCount) repeatEndIdx = bandPixelCount;
          
          // Light numLit pixels from the start of this repeat
          for (int i = 0; i < numLit && (repeatStartIdx + i) < repeatEndIdx; ++i) {
            int pixelIdx = bandPixelIndices[repeatStartIdx + i];
      if (pixelIdx >= 0 && pixelIdx < totalPixelCount) {
              pixels->setPixelColor(pixelIdx, pixels->Color(redVal, greenVal, blueVal));
            }
          }
          
          // Turn off pixels beyond numLit in this repeat
          for (int i = numLit; i < pixelsPerChannel && (repeatStartIdx + i) < repeatEndIdx; ++i) {
            int pixelIdx = bandPixelIndices[repeatStartIdx + i];
      if (pixelIdx >= 0 && pixelIdx < totalPixelCount) {
              pixels->setPixelColor(pixelIdx, 0);
            }
          }
        }
      } else {
        // Mirrored: light pixels from both ends of each repeat
        // For each repeat, light numLit pixels from both start and end
        for (int repeatIdx = 0; repeatIdx < repeats; ++repeatIdx) {
          // Calculate start/end indices for this repeat within bandPixelIndices
          int repeatStartIdx = repeatIdx * pixelsPerChannel;
          int repeatEndIdx = repeatStartIdx + pixelsPerChannel - 1;
          if (repeatEndIdx >= bandPixelCount) repeatEndIdx = bandPixelCount - 1;
          
          // Light from start (forward)
          for (int i = 0; i < numLit && (repeatStartIdx + i) <= repeatEndIdx; ++i) {
            int pixelIdx = bandPixelIndices[repeatStartIdx + i];
            if (pixelIdx >= 0 && pixelIdx < totalPixelCount) {
              pixels->setPixelColor(pixelIdx, pixels->Color(redVal, greenVal, blueVal));
            }
          }
          
          // Light from end (backward) - always light from end if numLit > 0
          // This ensures mirrored effect works even when numLit equals pixelsPerChannel
          if (numLit > 0) {
            int pixelsToLightFromEnd = numLit;
            // Don't double-light the middle pixel if numLit is large
            if (numLit * 2 > pixelsPerChannel) {
              pixelsToLightFromEnd = pixelsPerChannel - numLit;
            }
            for (int i = 0; i < pixelsToLightFromEnd && (repeatEndIdx - i) >= repeatStartIdx; ++i) {
              int pixelIdx = bandPixelIndices[repeatEndIdx - i];
              if (pixelIdx >= 0 && pixelIdx < totalPixelCount) {
                pixels->setPixelColor(pixelIdx, pixels->Color(redVal, greenVal, blueVal));
              }
            }
          }
          
          // Turn off pixels in the middle that shouldn't be lit
          int middleStart = repeatStartIdx + numLit;
          int middleEnd = repeatEndIdx - numLit;
          if (middleEnd >= middleStart) {
            for (int i = middleStart; i <= middleEnd; ++i) {
              if (i < bandPixelCount) {
                int pixelIdx = bandPixelIndices[i];
                if (pixelIdx >= 0 && pixelIdx < totalPixelCount) {
                  pixels->setPixelColor(pixelIdx, 0);
                }
              }
            }
          }
        }
      }
    }
  }
  // After this loop, all LEDs in the operating area have been set with their colors
  
  // Explicitly clear all pixels beyond the operating area to prevent stranded pixels
  // This ensures that if we're using fewer pixels than configured, any pixels beyond
  // the active area are turned off (in case they were lit in a previous frame)
  for (int i = totalPixelsUsed; i < totalPixelCount; ++i) {
    pixels->setPixelColor(i, 0);  // Turn off pixels beyond operating area
  }

  // Send the color data to the LED strip
  // This actually updates the physical LEDs (takes a few milliseconds)
  // The NeoPixel library handles the timing-critical protocol
  pixels->show();
  // LEDs now display the computed colors based on current audio analysis
}

// ============================================================================
// WiFi SETUP
// ============================================================================

String generateUniqueHostname() {
  uint64_t mac = ESP.getEfuseMac();
  uint16_t suffix = (uint16_t)(mac & 0x0FFF);  // Use lower 12 bits for a short, semi-unique ID
  if (suffix == 0) {
    suffix = 1;  // Avoid bare base name when suffix would be zero
  }
  String hostname = String(HOSTNAME_BASE) + String(suffix, DEC);
  hostname.toLowerCase();
  return hostname;
}

// Connects to WiFi network and sets hostname
void setupWiFi() {
  // Set hostname before connecting
  WiFi.setHostname(deviceHostname.c_str());
  
  // Enable automatic reconnection (ESP32 WiFi library feature)
  // This will automatically reconnect if WiFi drops
  WiFi.setAutoReconnect(true);
  
  Serial.print("Connecting to WiFi: ");
  Serial.println(WIFI_SSID);
  
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  
  // Wait for connection with timeout
  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Serial.print(".");
    attempts++;
  }
  
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("");
    Serial.println("WiFi connected!");
    Serial.print("IP address: ");
    Serial.println(WiFi.localIP());
    Serial.print("Hostname: ");
    Serial.println(deviceHostname);
    Serial.println("Auto-reconnect enabled");
    
    // Start mDNS (multicast DNS) service
    // This allows accessing the device by hostname instead of IP address
    // Example: http://vTree-mini.local instead of http://192.168.1.100
    if (MDNS.begin(deviceHostname.c_str())) {
      Serial.println("mDNS responder started");
      Serial.print("Device accessible at: http://");
      Serial.print(deviceHostname);
      Serial.println(".local");
    } else {
      Serial.println("Error setting up mDNS responder!");
    }
  } else {
    Serial.println("");
    Serial.println("WiFi connection failed!");
    Serial.println("Will attempt to reconnect automatically");
  }
}

// Check WiFi connection status and reconnect if needed
// Call this periodically in loop() to monitor connection
void checkWiFiConnection() {
  static unsigned long lastCheck = 0;
  static bool wasConnected = false;
  
  unsigned long now = millis();
  // Check every 5 seconds
  if (now - lastCheck < 5000) return;
  lastCheck = now;
  
  bool isConnected = (WiFi.status() == WL_CONNECTED);
  
  if (!isConnected && wasConnected) {
    // Connection lost
    Serial.println("WiFi disconnected! Attempting to reconnect...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  } else if (isConnected && !wasConnected) {
    // Reconnected
    Serial.println("WiFi reconnected!");
    Serial.print("IP address: ");
    Serial.println(WiFi.localIP());
    // Restart mDNS after reconnection
    if (MDNS.begin(deviceHostname.c_str())) {
      Serial.println("mDNS responder restarted");
    }
  }
  
  wasConnected = isConnected;
}

// ============================================================================
// OVER-THE-AIR (OTA) UPDATE SUPPORT
// ============================================================================

// Setup ArduinoOTA - allows uploading firmware from Arduino IDE
// This enables "Upload Using Network" in Arduino IDE Tools menu
// Device must be on same WiFi network as your computer
void setupArduinoOTA() {
  ArduinoOTA.setHostname(deviceHostname.c_str());

  ArduinoOTA.setPassword(OTA_PASSWORD);  // defined in secrets.h

  ArduinoOTA.onStart([]() {
    String type;
    if (ArduinoOTA.getCommand() == U_FLASH) {
      type = "sketch";
    } else {
      type = "filesystem";
    }
    Serial.println("OTA Update Started: " + type);
    
    // ULTRA-FAST: Just clear the buffer in RAM (no show() — reboot wipes LEDs anyway)
    if (pixels != nullptr) {
      pixels->clear();  // Instant, no timing
      // NO pixels->show();  // Skip this — it's the potential blocker
    }
    
    // SKIP i2s_stop() and i2s_driver_uninstall() — they block 5-20ms and crash the handshake
    // Reboot will kill I2S hardware state instantly anyway
  });

  ArduinoOTA.onEnd([]() {
    Serial.println("\nOTA Update Finished!");
    Serial.println("Device will reboot...");
  });

  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    unsigned int percent = (progress / (total / 100));
    Serial.printf("OTA Progress: %u%%\r", percent);
  });

  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA Error[%u]: ", error);
    if (error == OTA_AUTH_ERROR) {
      Serial.println("Authentication Failed");
    } else if (error == OTA_BEGIN_ERROR) {
      Serial.println("Begin Failed");
    } else if (error == OTA_CONNECT_ERROR) {
      Serial.println("Connect Failed");
    } else if (error == OTA_RECEIVE_ERROR) {
      Serial.println("Receive Failed");
    } else if (error == OTA_END_ERROR) {
      Serial.println("End Failed");
    }
  });

  ArduinoOTA.begin();
  Serial.println("ArduinoOTA ready");
  Serial.print("Hostname: ");
  Serial.println(deviceHostname);
}

// Web-based OTA handler - allows uploading firmware via web browser
// Access at http://<device-ip>/update
void handleWebOTA() {
  server.sendHeader("Connection", "close");
  server.send(200, "text/html", 
    "<!DOCTYPE html><html><head><title>OTA Update - vTree-mini</title>"
    "<style>body { font-family: Arial, sans-serif; text-align: center; background: #1a1a1a; color: #fff; padding: 20px; }"
    "h1 { color: #4CAF50; }"
    "form { background: #333; padding: 20px; border-radius: 5px; display: inline-block; }"
    "input[type='file'] { margin: 10px; }"
    "input[type='submit'] { background: #4CAF50; color: white; border: none; padding: 10px 20px; font-size: 16px; cursor: pointer; border-radius: 5px; }"
    "input[type='submit']:hover { background: #45a049; }"
    ".back-btn { background: #666; color: white; border: none; padding: 10px 20px; margin: 10px; font-size: 16px; cursor: pointer; border-radius: 5px; text-decoration: none; display: inline-block; }"
    ".back-btn:hover { background: #555; }"
    "</style></head><body>"
    "<h1>Firmware Update (OTA)</h1>"
    "<form method='POST' action='/update' enctype='multipart/form-data'>"
    "<input type='file' name='update' accept='.bin'>"
    "<br><br>"
    "<input type='submit' value='Upload Firmware'>"
    "</form>"
    "<br><a href='/' class='back-btn'>Back to Main</a>"
    "</body></html>"
  );
}

// Handle firmware upload
void handleUpdate() {
  HTTPUpload& upload = server.upload();
  
  if (upload.status == UPLOAD_FILE_START) {
    Serial.printf("OTA Update: %s\n", upload.filename.c_str());
    
    // Stop I2S and clear LEDs to free resources
    // Try to stop first, then uninstall (safe to call even if not running)
    i2s_stop(I2S_PORT);  // Stop I2S (safe if already stopped)
    i2s_driver_uninstall(I2S_PORT);  // Uninstall driver (safe if not installed)
    if (pixels != nullptr) {
      pixels->clear();
      pixels->show();
    }
    
    // Start firmware update
    if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    // Write received data to flash
    if (Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      Update.printError(Serial);
    }
    Serial.printf("OTA Progress: %u%%\r", (upload.totalSize / (upload.currentSize / 100)));
  } else if (upload.status == UPLOAD_FILE_END) {
    // Finish update
    if (Update.end(true)) {
      Serial.printf("OTA Update Success: %u bytes\nRebooting...\n", upload.totalSize);
      server.sendHeader("Connection", "close");
      server.send(200, "text/plain", 
        "Update successful! Device will reboot in a few seconds.\n"
        "You can close this page."
      );
      delay(1000);
      ESP.restart();
    } else {
      Update.printError(Serial);
      server.send(500, "text/plain", "Update failed!");
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    Update.abort();
    Serial.println("OTA Update aborted");
    server.send(500, "text/plain", "Update aborted!");
  }
}

// Handle update completion
void handleUpdateComplete() {
  server.sendHeader("Connection", "close");
  server.send(200, "text/plain", "Update complete! Device will reboot.");
  delay(1000);
  ESP.restart();
}

// ============================================================================
// WEB SERVER HANDLERS
// ============================================================================

// Common CSS styles for all pages (static - doesn't change)
const char* COMMON_CSS = 
  "body { font-family: Arial, sans-serif; text-align: center; background: #1a1a1a; color: #fff; padding: 20px; }"
  "h1 { color: #4CAF50; }"
  "button { background: #4CAF50; color: white; border: none; padding: 20px 40px; margin: 10px; font-size: 18px; cursor: pointer; border-radius: 5px; }"
  "button:hover { background: #45a049; }"
  "button:active { background: #3d8b40; }"
  ".back-btn { background: #666; }"
  ".back-btn:hover { background: #555; }"
  ".off-btn { background: #f44336; }"
  ".off-btn:hover { background: #da190b; }"
  ".cycler-btn { background: #2196F3; }"
  ".cycler-btn:hover { background: #0b7dda; }"
  ".pixelchase-btn { background: #9C27B0; }"
  ".pixelchase-btn:hover { background: #7B1FA2; }"
  ".singlecolor-btn { background: #9C27B0; }"
  ".singlecolor-btn:hover { background: #7B1FA2; }"
  ".status { margin: 20px; padding: 10px; background: #333; border-radius: 5px; }"
  "input[type='range'] { width: 300px; margin: 10px; }"
  "input[type='color'] { width: 100px; height: 50px; margin: 10px; border: none; border-radius: 5px; cursor: pointer; }"
  "label { display: block; margin: 10px; }";

// Common CSS styles for all pages
String getCommonCSS() {
  return String(COMMON_CSS);
}

// Root page - shows all mode buttons
// Static HTML parts to reduce string concatenation overhead
const char* HTML_HEAD_START = "<!DOCTYPE html><html><head><title>vTree-mini Control</title><style>";
const char* HTML_HEAD_END = "</style></head><body><h1>vTree-mini Control</h1>";
const char* HTML_COLOR_ORDER_START = "<hr><h2>Color Order</h2><label>Pixel Color Order:</label>";
const char* HTML_COLOR_ORDER_SCRIPT = "<script>function saveColorOrder(order) { window.location.href='/?colorOrder=' + order; }</script>";
const char* HTML_MODE_SELECT = "<hr><p>Select a mode:</p>";
const char* HTML_BODY_END = "</body></html>";

String generateRootHTML() {
  String html;
  html.reserve(800);  // Pre-allocate space to reduce fragmentation
  
  html = HTML_HEAD_START;
  html += getCommonCSS();
  html += HTML_HEAD_END;
  html += HTML_COLOR_ORDER_START;
  html += "<input type='radio' id='colorOrderGRB' name='colorOrder' value='grb' ";
  html += (pixelColorOrder == COLOR_ORDER_GRB ? "checked" : "");
  html += " onchange='saveColorOrder(\"grb\")'><label for='colorOrderGRB'>RGB (Red-Green-Blue)</label><br>";
  html += "<input type='radio' id='colorOrderRGB' name='colorOrder' value='rgb' ";
  html += (pixelColorOrder == COLOR_ORDER_RGB ? "checked" : "");
  html += " onchange='saveColorOrder(\"rgb\")'><label for='colorOrderRGB'>GRB (Green-Red-Blue)</label><br>";
  html += HTML_COLOR_ORDER_SCRIPT;
  html += "<hr><h2>Global Brightness</h2>";
  html += "<label>Brightness: <span id='globalBrightnessValue'>" + String(globalBrightness) + "</span></label>";
  html += "<input type='range' id='globalBrightnessSlider' min='0' max='255' value='" + String(globalBrightness) + "' ";
  html += "oninput='updateGlobalBrightness(this.value)' onchange='saveGlobalBrightness(this.value)'>";
  html += "<label>Total Pixels (1-" + String(MAX_PIXELS) + "):</label>";
  html += "<input type='number' id='pixelCountInput' min='1' max='" + String(MAX_PIXELS) + "' value='" + String(totalPixelCount) + "' ";
  html += "onchange='savePixelCount(this.value)' inputmode='numeric' pattern='[0-9]*'>";
  html += "<script>";
  html += "function updateGlobalBrightness(val) { document.getElementById('globalBrightnessValue').textContent = val; }";
  html += "function saveGlobalBrightness(val) { window.location.href='/?globalBrightness=' + val; }";
  html += "function savePixelCount(val) {";
  html += "  var num = parseInt(val, 10);";
  html += "  if (isNaN(num)) num = " + String(totalPixelCount) + ";";
  html += "  if (num < 1) num = 1;";
  html += "  if (num > " + String(MAX_PIXELS) + ") num = " + String(MAX_PIXELS) + ";";
  html += "  document.getElementById('pixelCountInput').value = num;";
  html += "  window.location.href='/?pixels=' + num;";
  html += "}";
  html += "</script>";
  html += HTML_MODE_SELECT;
  html += "<button class='off-btn' onclick=\"window.location.href='/off?switch=1'\">OFF</button><br>";
  html += "<button onclick=\"window.location.href='/colororgan'\">COLOR ORGAN</button><br>";
  html += "<button class='cycler-btn' onclick=\"window.location.href='/cycler'\">CYCLER</button><br>";
  html += "<button class='pixelchase-btn' onclick=\"window.location.href='/pixelchase'\">PIXEL CHASE</button><br>";
  html += "<button class='singlecolor-btn' onclick=\"window.location.href='/singlecolor'\">SINGLE COLOR</button><br>";
  html += "<button onclick=\"window.location.href='/randomcolororgan'\">RANDOM COLOR ORGAN</button>";
  html += HTML_BODY_END;
  return html;
}

// Off mode configuration page
String generateOffHTML() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<title>Off Mode - vTree-mini</title>";
  html += "<style>" + getCommonCSS() + "</style></head><body>";
  html += "<h1>Off Mode</h1>";
  html += "<div class='status'>Status: All LEDs are off</div>";
  if (!isModeActive(MODE_OFF)) {
    html += "<p><button class='off-btn' onclick=\"window.location.href='/off?switch=1'\">Switch to OFF Mode</button></p>";
  } else {
    html += "<p>Currently active mode</p>";
  }
  html += "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p>";
  html += "</body></html>";
  return html;
}

// Color organ mode configuration page
String generateColorOrganHTML() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<title>Color Organ Mode - vTree-mini</title>";
  html += "<style>" + getCommonCSS() + "</style></head><body>";
  html += "<h1>Color Organ Mode</h1>";
  if (isModeActive(MODE_COLOR_ORGAN)) {
    html += "<div class='status'>Status: Active - Audio-reactive visualization running</div>";
  } else {
    html += "<div class='status'>Status: Inactive</div>";
    html += "<p><button onclick=\"window.location.href='/colororgan?switch=1'\">Switch to COLOR ORGAN Mode</button></p>";
  }
  
  // Generate color pickers for each band
  const char* bandNames[] = {"Low (Bass)", "Med-Low", "Med-High", "High (Treble)"};
  for (int b = 0; b < NUM_BANDS; ++b) {
    // Convert RGB to hex for color picker
    char hexColor[8];
    sprintf(hexColor, "#%02X%02X%02X", bandColor[b][0], bandColor[b][1], bandColor[b][2]);
    
    html += "<label>" + String(bandNames[b]) + ":</label>";
    html += "<input type='color' id='colorPicker" + String(b) + "' value='" + String(hexColor) + "' "
           "onchange='updateBandColor(" + String(b) + ", this.value)'>";
  }
  
  html += "<p><button onclick=\"window.location.href='/colororgan?reset=1'\">Reset to Default Colors</button></p>";
  
  // Configuration sliders and options
  html += "<hr><h2>Configuration</h2>";
  
  // Pixels per channel slider
  html += "<label>Pixels per Channel: <span id='pixelsPerChannelValue'>" + String(colorOrganPixelsPerChannel) + "</span></label>";
  html += "<input type='range' id='pixelsPerChannelSlider' min='1' max='60' value='" + String(colorOrganPixelsPerChannel) + "' "
         "oninput='updatePixelsPerChannel(this.value)' onchange='savePixelsPerChannel(this.value)'>";
  
  // Number of repeats slider
  html += "<label>Number of Repeats: <span id='repeatsValue'>" + String(colorOrganRepeats) + "</span></label>";
  html += "<input type='range' id='repeatsSlider' min='1' max='10' value='" + String(colorOrganRepeats) + "' "
         "oninput='updateRepeats(this.value)' onchange='saveRepeats(this.value)'>";
  
  // Color mode radio buttons
  html += "<label>Color Mode:</label>";
  html += "<input type='radio' id='colorMirrored' name='colorMode' value='mirrored' " + 
         String(colorOrganColorMode == COLOR_MIRRORED ? "checked" : "") + 
         " onchange='saveColorMode(\"mirrored\")'>";
  html += "<label for='colorMirrored'>Mirrored (a,b,c,d,d,c,b,a)</label><br>";
  html += "<input type='radio' id='colorContinuous' name='colorMode' value='continuous' " + 
         String(colorOrganColorMode == COLOR_CONTINUOUS ? "checked" : "") + 
         " onchange='saveColorMode(\"continuous\")'>";
  html += "<label for='colorContinuous'>Continuous (a,b,c,d,a,b,c,d)</label><br>";
  
  // Visual mode radio buttons
  html += "<label>Visual Mode:</label>";
  html += "<input type='radio' id='visualDimming' name='visualMode' value='dimming' " + 
         String(colorOrganVisualMode == VISUAL_DIMMING ? "checked" : "") + 
         " onchange='saveVisualMode(\"dimming\")'>";
  html += "<label for='visualDimming'>Dimming</label><br>";
  html += "<input type='radio' id='visualVU' name='visualMode' value='vu' " + 
         String(colorOrganVisualMode == VISUAL_VU ? "checked" : "") + 
         " onchange='saveVisualMode(\"vu\")'>";
  html += "<label for='visualVU'>VU Meter</label><br>";
  
  // Motion mode radio buttons
  html += "<label>Motion Mode:</label>";
  html += "<input type='radio' id='motionForward' name='motionMode' value='forward' " + 
         String(colorOrganMotionMode == MOTION_FORWARD ? "checked" : "") + 
         " onchange='saveMotionMode(\"forward\")'>";
  html += "<label for='motionForward'>Forward</label><br>";
  html += "<input type='radio' id='motionMirrored' name='motionMode' value='mirrored' " + 
         String(colorOrganMotionMode == MOTION_MIRRORED ? "checked" : "") + 
         " onchange='saveMotionMode(\"mirrored\")'>";
  html += "<label for='motionMirrored'>Mirrored</label><br>";
  
  html += "<script>";
  html += "function updateBandColor(band, hex) {";
  html += "  var r = parseInt(hex.substr(1, 2), 16);";
  html += "  var g = parseInt(hex.substr(3, 2), 16);";
  html += "  var b = parseInt(hex.substr(5, 2), 16);";
  html += "  window.location.href='/colororgan?band=' + band + '&r=' + r + '&g=' + g + '&b=' + b;";
  html += "}";
  html += "function updatePixelsPerChannel(val) { document.getElementById('pixelsPerChannelValue').textContent = val; }";
  html += "function savePixelsPerChannel(val) { window.location.href='/colororgan?pixelsPerChannel=' + val; }";
  html += "function updateRepeats(val) { document.getElementById('repeatsValue').textContent = val; }";
  html += "function saveRepeats(val) { window.location.href='/colororgan?repeats=' + val; }";
  html += "function saveColorMode(mode) { window.location.href='/colororgan?colorMode=' + mode; }";
  html += "function saveVisualMode(mode) { window.location.href='/colororgan?visualMode=' + mode; }";
  html += "function saveMotionMode(mode) { window.location.href='/colororgan?motionMode=' + mode; }";
  html += "</script>";
  
  html += "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p>";
  html += "</body></html>";
  return html;
}

// Cycler mode configuration page
String generateCyclerHTML() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<title>Cycler Mode - vTree-mini</title>";
  html += "<style>" + getCommonCSS() + "</style></head><body>";
  html += "<h1>Cycler Mode</h1>";
  if (isModeActive(MODE_CYCLER)) {
    html += "<div class='status'>Status: Active - Color chasing effect running</div>";
  } else {
    html += "<div class='status'>Status: Inactive</div>";
    html += "<p><button class='cycler-btn' onclick=\"window.location.href='/cycler?switch=1'\">Switch to CYCLER Mode</button></p>";
  }
  
  // Style selector
  html += "<h3>Cycler Style</h3>";
  html += "<select onchange=\"fetch('/cycler?style='+this.value)\">";
  html += "<option value='0'" + String(cyclerStyle == 0 ? " selected" : "") + ">Dreamy Pastel (original)</option>";
  html += "<option value='1'" + String(cyclerStyle == 1 ? " selected" : "") + ">Vibrant Rainbow</option>";
  html += "<option value='2'" + String(cyclerStyle == 2 ? " selected" : "") + ">Theater Chase Rainbow</option>";
  html += "<option value='3'" + String(cyclerStyle == 3 ? " selected" : "") + ">Rave Strobe Rainbow</option>";
  html += "<option value='4'" + String(cyclerStyle == 4 ? " selected" : "") + ">Custom Gradient</option>";
  html += "</select>";
  
  // Speed slider
  html += "<label>Speed (ms): <span id='speedValue'>" + String(cyclerSpeed) + "</span> (higher = slower)</label>";
  html += "<input type='range' id='speedSlider' min='25' max='150' value='" + String(cyclerSpeed) + "' "
         "oninput='updateSpeed(this.value)' onchange='saveSpeed(this.value)'>";
  
  // Density slider (affects all styles)
  html += "<label>Density / Stretch: <span id='dval'>" + String(cyclerDensity) + "</span></label>";
  html += "<input type='range' id='densitySlider' min='10' max='200' value='" + String(cyclerDensity) + "' "
         "oninput=\"document.getElementById('dval').textContent=this.value\" "
         "onchange=\"fetch('/cycler?density='+this.value)\">";
  
  // Direction buttons
  html += "<label>Direction:</label>";
  html += "<button onclick=\"fetch('/cycler?dir=1')\"" + String(cyclerDirection == 1 ? " style='background:#4CAF50;'" : "") + ">Left → Right</button>";
  html += "<button onclick=\"fetch('/cycler?dir=-1')\"" + String(cyclerDirection == -1 ? " style='background:#4CAF50;'" : "") + ">Right → Left</button>";
  
  // Brightness is controlled globally from main page
  
  // Pixels numeric entry
  html += "<label>Pixels (1-" + String(totalPixelCount) + "):</label>";
  html += "<input type='number' id='pixelsInput' min='1' max='" + String(MAX_PIXELS) + "' value='" + String(cyclerPixels) + "' "
         "onchange='savePixels(this.value)' inputmode='numeric' pattern='[0-9]*'>";
  
  // Custom gradient section (always visible)
  html += "<h3>Custom Gradient Settings</h3>";
  html += "<p><small>These settings only apply to 'Custom Gradient' style</small></p>";
  
  // Number of colors selector
  html += "<label>Number of Colors: <span id='numColorsValue'>" + String(cyclerGradientNumColors) + "</span></label>";
  html += "<input type='range' id='numColorsSlider' min='2' max='5' value='" + String(cyclerGradientNumColors) + "' "
         "oninput=\"document.getElementById('numColorsValue').textContent=this.value\" "
         "onchange=\"fetch('/cycler?gradient_colors='+this.value)\">";
  
  html += "<label>Gradient Blend Mode:</label>";
  html += "<select id='gradientBlendSelect' onchange='saveGradientBlend(this.value)'>";
  html += "<option value='hsv'" + String(cyclerGradientBlendMode == GRADIENT_BLEND_HSV ? " selected" : "") + ">HSV (smooth hue wrap)</option>";
  html += "<option value='rgb'" + String(cyclerGradientBlendMode == GRADIENT_BLEND_RGB ? " selected" : "") + ">Direct RGB (crossfade only)</option>";
  html += "</select>";
  
  // Color pickers for all 5 colors (always visible)
  html += "<h4>Gradient Colors</h4>";
  for (int i = 0; i < 5; i++) {
    // Convert RGB to hex string
    char hexColor[8];
    sprintf(hexColor, "#%02X%02X%02X", 
            cyclerGradientColors[i][0],
            cyclerGradientColors[i][1],
            cyclerGradientColors[i][2]);
    
    html += "<label>Color " + String(i + 1) + ": ";
    html += "<input type='color' id='colorPicker" + String(i) + "' value='" + String(hexColor) + "' ";
    html += "onchange=\"saveGradientColor(" + String(i) + ", this.value)\">";
    html += "</label><br>";
  }
  
  html += "<script>";
  html += "function updateSpeed(val) { document.getElementById('speedValue').textContent = val; }";
  html += "function saveSpeed(val) { window.location.href='/cycler?speed=' + val; }";
  html += "function savePixels(val) {";
  html += "  var num = parseInt(val, 10);";
  html += "  if (isNaN(num)) num = " + String(cyclerPixels) + ";";
  html += "  if (num < 1) num = 1;";
  html += "  if (num > " + String(MAX_PIXELS) + ") num = " + String(MAX_PIXELS) + ";";
  html += "  document.getElementById('pixelsInput').value = num;";
  html += "  window.location.href='/cycler?pixels=' + num;";
  html += "}";
  html += "function saveGradientColor(index, hexColor) { ";
  html += "  fetch('/cycler?gradient_color_' + index + '=' + hexColor.substring(1)); ";
  html += "}";
  html += "function saveGradientBlend(mode) { fetch('/cycler?gradient_blend=' + mode); }";
  html += "</script>";
  html += "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p>";
  html += "</body></html>";
  return html;
}

// Pixel chase mode configuration page
String generatePixelChaseHTML() {
  // Convert RGB to hex for color picker
  char hexColor[8];
  sprintf(hexColor, "#%02X%02X%02X", pixelChaseR, pixelChaseG, pixelChaseB);
  
  String html = "<!DOCTYPE html><html><head><title>Pixel Chase Mode</title>";
  html += "<style>";
  html += "body { font-family: Arial, sans-serif; margin: 20px; background: #f0f0f0; }";
  html += ".status { background: #4CAF50; color: white; padding: 10px; border-radius: 5px; margin: 10px 0; }";
  html += ".pixelchase-btn { background: #9C27B0; color: white; border: none; padding: 10px 20px; font-size: 16px; cursor: pointer; border-radius: 5px; }";
  html += ".pixelchase-btn:hover { background: #7B1FA2; }";
  html += ".back-btn { background: #757575; color: white; border: none; padding: 10px 20px; font-size: 16px; cursor: pointer; border-radius: 5px; margin-top: 20px; }";
  html += ".back-btn:hover { background: #616161; }";
  html += "label { display: block; margin: 15px 0 5px 0; font-weight: bold; }";
  html += "input[type='range'] { width: 300px; margin: 5px 0; }";
  html += "input[type='color'] { width: 100px; height: 50px; margin: 10px; border: none; border-radius: 5px; cursor: pointer; }";
  html += "</style></head><body>";
  html += "<h1>Pixel Chase Mode</h1>";
  
  if (isModeActive(MODE_PIXEL_CHASE)) {
    html += "<div class='status'>Status: Active - Cycling through LEDs</div>";
  } else {
    html += "<div class='status'>Status: Inactive</div>";
    html += "<p><button class='pixelchase-btn' onclick=\"window.location.href='/pixelchase?switch=1'\">Switch to PIXEL CHASE Mode</button></p>";
  }
  
  html += "<label>Color: <input type='color' id='colorPicker' value='" + String(hexColor) + "' ";
  html += "onchange='updateColor(this.value)'>";
  html += "<span id='colorValue'>" + String(hexColor) + "</span></label>";
  
  html += "<label>Speed (ms): <span id='speedValue'>" + String(pixelChaseSpeed) + "</span> (25-150ms)</label>";
  html += "<input type='range' id='speedSlider' min='25' max='150' value='" + String(pixelChaseSpeed) + "' ";
  html += "oninput='updateSpeed(this.value)' onchange='saveSpeed(this.value)'>";
  
  html += "<label>Pixels: <span id='pixelsValue'>" + String(pixelChasePixelCount) + "</span></label>";
  html += "<input type='range' id='pixelsSlider' min='1' max='" + String(MAX_PIXELS) + "' value='" + String(pixelChasePixelCount) + "' ";
  html += "oninput='updatePixels(this.value)' onchange='savePixels(this.value)'>";
  
  html += "<script>";
  html += "function updateColor(hex) { document.getElementById('colorValue').textContent = hex; saveColor(hex); }";
  html += "function saveColor(hex) { window.location.href='/pixelchase?color=' + hex.substring(1); }";
  html += "function updateSpeed(val) { document.getElementById('speedValue').textContent = val; }";
  html += "function saveSpeed(val) { window.location.href='/pixelchase?speed=' + val; }";
  html += "function updatePixels(val) { document.getElementById('pixelsValue').textContent = val; }";
  html += "function savePixels(val) { window.location.href='/pixelchase?pixels=' + val; }";
  html += "</script>";
  html += "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p>";
  html += "</body></html>";
  return html;
}

// Single color mode configuration page
// Helper to build single color HTML body
String __attribute__((noinline)) buildSingleColorHTMLBody(const char* hexColor) {
  String html = "<label>Color:</label>";
  html += "<input type='color' id='colorPicker' value='" + String(hexColor) + "' "
         "onchange='updateColor(this.value)'>";
  html += "<label>Pixels: <span id='pixelsValue'>" + String(singleColorPixels) + "</span></label>";
  html += "<input type='range' id='pixelsSlider' min='1' max='" + String(MAX_PIXELS) + "' value='" + String(singleColorPixels) + "' "
         "oninput='updatePixels(this.value)' onchange='savePixels(this.value)'>";
  return html;
}

// Helper to build single color HTML scripts
String __attribute__((noinline)) buildSingleColorHTMLScripts() {
  String html = "<script>";
  html += "function updateColor(hex) {";
  html += "  var r = parseInt(hex.substr(1, 2), 16);";
  html += "  var g = parseInt(hex.substr(3, 2), 16);";
  html += "  var b = parseInt(hex.substr(5, 2), 16);";
  html += "  window.location.href='/singlecolor?r=' + r + '&g=' + g + '&b=' + b + '&pixels=' + document.getElementById('pixelsSlider').value;";
  html += "}";
  html += "function updatePixels(val) { document.getElementById('pixelsValue').textContent = val; }";
  html += "function savePixels(val) {";
  html += "  var hex = document.getElementById('colorPicker').value;";
  html += "  var r = parseInt(hex.substr(1, 2), 16);";
  html += "  var g = parseInt(hex.substr(3, 2), 16);";
  html += "  var b = parseInt(hex.substr(5, 2), 16);";
  html += "  window.location.href='/singlecolor?r=' + r + '&g=' + g + '&b=' + b + '&pixels=' + val;";
  html += "}";
  html += "</script>";
  return html;
}

String generateSingleColorHTML() {
  char hexColor[8];
  sprintf(hexColor, "#%02X%02X%02X", singleColorR, singleColorG, singleColorB);
  
  String html = "<!DOCTYPE html><html><head>";
  html += "<title>Single Color Mode - vTree-mini</title>";
  html += "<style>" + getCommonCSS() + "</style></head><body>";
  html += "<h1>Single Color Mode</h1>";
  if (isModeActive(MODE_SINGLE_COLOR)) {
    html += "<div class='status'>Status: Active - Solid color display</div>";
  } else {
    html += "<div class='status'>Status: Inactive</div>";
    html += "<p><button class='singlecolor-btn' onclick=\"window.location.href='/singlecolor?switch=1'\">Switch to SINGLE COLOR Mode</button></p>";
  }
  html += buildSingleColorHTMLBody(hexColor);
  html += buildSingleColorHTMLScripts();
  html += "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p>";
  html += "</body></html>";
  return html;
}

// Reinitialize NeoPixel object with new color order
void reinitializePixels() {
  // Delete old object if it exists
  if (pixels != nullptr) {
    delete pixels;
    pixels = nullptr;
  }
  
  // Create new object with current color order
  uint8_t colorOrder = (pixelColorOrder == COLOR_ORDER_GRB) ? NEO_GRB : NEO_RGB;
  pixels = new Adafruit_NeoPixel(totalPixelCount, NEO_PIN, colorOrder + NEO_KHZ800);
  pixels->begin();
  pixels->setBrightness(255);
  
  // Show red feedback during reinitialization
  for (int i = 0; i < totalPixelCount; ++i) {
    pixels->setPixelColor(i, pixels->Color(128, 0, 0));  // Red at half brightness
  }
  pixels->show();
  delay(MODE_SWITCH_RED_DURATION_MS);  // 1 second red feedback
  
  // Ensure all configured LEDs are off
  for (int i = 0; i < totalPixelCount; i++) {
    pixels->setPixelColor(i, 0);
  }
  pixels->show();
  
  Serial.print("NeoPixel reinitialized with color order: ");
  Serial.println(pixelColorOrder == COLOR_ORDER_GRB ? "GRB" : "RGB");
}

// Reconfigure button interrupt (fixes OTA issues after mode switches)
void reconfigureButton() {
  detachInterrupt(digitalPinToInterrupt(BUTTON_PIN)); // safety first
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), onButtonISR, FALLING);
  Serial.printf("Button reconfigured on GPIO %d\n", BUTTON_PIN);
}

// Root handler - serves the main control page
void handleRoot() {
  // Check for color order change
  if (server.hasArg("colorOrder")) {
    String order = server.arg("colorOrder");
    ColorOrderMode newOrder = pixelColorOrder;
    if (order == "grb") {
      newOrder = COLOR_ORDER_GRB;
    } else if (order == "rgb") {
      newOrder = COLOR_ORDER_RGB;
    }
    
    // Only reinitialize if order actually changed
    if (newOrder != pixelColorOrder) {
      pixelColorOrder = newOrder;
      reinitializePixels();
      saveSettings();  // Save to EEPROM
    }
  }
  
  // Check for global brightness change
  if (server.hasArg("globalBrightness")) {
    int brightness = server.arg("globalBrightness").toInt();
    if (brightness >= 0 && brightness <= 255) {
      globalBrightness = brightness;
      Serial.print("Global brightness set to: ");
      Serial.println(globalBrightness);
      saveSettings();  // Save to EEPROM
    }
  }

  // Check for total pixel count change
  if (server.hasArg("pixels")) {
    int requestedPixels = server.arg("pixels").toInt();
    if (requestedPixels >= 1 && requestedPixels <= MAX_PIXELS) {
      if (requestedPixels != totalPixelCount) {
        totalPixelCount = requestedPixels;
        clampPixelDependentValues();
        reinitializePixels();
        randomColorOrganLastReshuffle = 0;  // Force reshuffle with new length
        Serial.print("Total pixel count set to: ");
        Serial.println(totalPixelCount);
        saveSettings();  // Save to EEPROM
      }
    }
  }
  server.send(200, "text/html", generateRootHTML());
}

// Off mode handler
void handleOff() {
  // Always turn off all LEDs immediately
  pixels->clear();
  pixels->show();
  
  // Check if this is a web interface call (has switch parameter OR User-Agent contains "Mozilla")
  bool isWebRequest = server.hasArg("switch");
  if (!isWebRequest) {
    String userAgent = server.header("User-Agent");
    isWebRequest = userAgent.length() > 0 && userAgent.indexOf("Mozilla") >= 0;
  }
  
  if (!isWebRequest) {
    // API call - return simple response
    server.send(200, "text/plain", "OK");
    Serial.println("All LEDs turned off (API call)");
    return;
  }
  
  // Web interface call - always switch to OFF mode when accessed from web
  // (whether switch=1 is present or not, if it's a web request, switch to OFF)
  if (!isModeActive(MODE_OFF) || server.hasArg("switch")) {
    switchMode(MODE_OFF);
  }
  
  // Return HTML page
  server.send(200, "text/html", generateOffHTML());
}

// Pulse handler for VpixelMapper iOS app (backward compatibility)
// API endpoint: /pulse?index=X
// Pulses a single LED at the specified index (0-299) bright green
void handlePulse() {
  // Turn off all LEDs first
  pixels->clear();
  
  // Get index parameter
  if (server.hasArg("index")) {
    int index = server.arg("index").toInt();
    
    // Validate index range
    if (index >= 0 && index < totalPixelCount) {
      // Pulse the LED bright green (0,255,0) for better detection
      pixels->setPixelColor(index, pixels->Color(0, 255, 0));
      pixels->show();
      
      // Send success response
      server.send(200, "text/plain", "OK");
      Serial.printf("Pulsed LED %d (green)\n", index);
    } else {
      // Invalid index
      server.send(400, "text/plain", "Invalid index. Must be 0-" + String(totalPixelCount - 1));
    }
  } else {
    // Missing index parameter
    server.send(400, "text/plain", "Missing index parameter");
  }
}

// Start mapping mode handler
// API endpoint: /startmapping?count=X
// Enters mapping mode, stores pixel count, temporarily overrides current mode
void handleStartMapping() {
  if (server.hasArg("count")) {
    int count = server.arg("count").toInt();
    
    if (count > 0 && count <= totalPixelCount) {
      // Save current mode
      previousMode = currentMode;
      
      // Enter mapping mode
      isMappingMode = true;
      mappingTotalCount = count;
      mappingCurrentIndex = -1;
      
      // Turn off all LEDs
      pixels->clear();
      pixels->show();
      stopMappingFlash();
      
      // Stop current mode processing (mapping mode will override)
      modeSwitching = false;
      
      server.send(200, "text/plain", "OK");
      Serial.printf("Mapping mode started: %d pixels\n", count);
    } else {
      server.send(400, "text/plain", "Invalid count. Must be 1-" + String(totalPixelCount));
    }
  } else {
    server.send(400, "text/plain", "Missing count parameter");
  }
}

void setMappingLED(bool on) {
  if (!pixels || mappingCurrentIndex < 0) return;
  if (!on) {
    pixels->setPixelColor(mappingCurrentIndex, 0);
  } else {
    if (pixelColorOrder == COLOR_ORDER_RGB) {
      pixels->setPixelColor(mappingCurrentIndex, pixels->Color(0, 255, 0));
    } else {
      pixels->setPixelColor(mappingCurrentIndex, pixels->Color(255, 0, 0));
    }
  }
  pixels->show();
}

void stopMappingFlash() {
  mappingFlashActive = false;
  mappingFlashLEDState = false;
  mappingFlashLastChange = 0;
  mappingFlashCyclesRemaining = 0;
  if (mappingCurrentIndex >= 0) {
    pixels->setPixelColor(mappingCurrentIndex, 0);
    pixels->show();
  }
}

void startMappingFlash(int index) {
  mappingCurrentIndex = index;
  mappingFlashActive = true;
  mappingFlashLEDState = false;
  mappingFlashCyclesRemaining = MAPPING_FLASH_CYCLES;
  mappingFlashLastChange = millis() - MAPPING_FLASH_OFF_MS; // trigger immediate ON
  setMappingLED(false);
}

void updateMappingFlash() {
  if (!mappingFlashActive || mappingCurrentIndex < 0) {
    return;
  }
  unsigned long now = millis();
  unsigned long interval = mappingFlashLEDState ? MAPPING_FLASH_ON_MS : MAPPING_FLASH_OFF_MS;
  if (mappingFlashLastChange == 0) {
    mappingFlashLastChange = now;
    mappingFlashLEDState = false;
  }
  if (now - mappingFlashLastChange >= interval) {
    mappingFlashLEDState = !mappingFlashLEDState;
    mappingFlashLastChange = now;
    if (mappingFlashLEDState) {
      if (mappingFlashCyclesRemaining > 0) {
        mappingFlashCyclesRemaining--;
      }
      setMappingLED(true);
      if (mappingFlashCyclesRemaining == 0) {
        // ensure we still turn off on next cycle
      }
    } else {
      setMappingLED(false);
      if (mappingFlashCyclesRemaining == 0) {
        mappingFlashActive = false;
      }
    }
  }
}

// Light on handler - turn on specific LED bright green
// API endpoint: /lighton?index=X
// Turns on LED at index and keeps it on until /next is called
void handleLightOn() {
  if (!isMappingMode) {
    server.send(400, "text/plain", "Not in mapping mode. Call /startmapping first");
    return;
  }
  
  if (server.hasArg("index")) {
    int index = server.arg("index").toInt();
    
    if (index >= 0 && index < totalPixelCount) {
      // Turn off all LEDs first and start flash pattern
      pixels->clear();
      pixels->show();
      startMappingFlash(index);
      
      server.send(200, "text/plain", "OK");
      Serial.printf("LED %d flash pattern started\n", index);
    } else {
      server.send(400, "text/plain", "Invalid index. Must be 0-" + String(totalPixelCount - 1));
    }
  } else {
    server.send(400, "text/plain", "Missing index parameter");
  }
}

// Next handler - turn off current LED, ready for next
// API endpoint: /next
void handleNext() {
  if (!isMappingMode) {
    server.send(400, "text/plain", "Not in mapping mode");
    return;
  }
  
  // Turn off current LED
  pixels->clear();
  pixels->show();
  stopMappingFlash();
  
  mappingCurrentIndex = -1;
  
  server.send(200, "text/plain", "OK");
  Serial.println("LED turned off, ready for next");
}

// Stop mapping mode handler
// API endpoint: /stopmapping
// Exits mapping mode and restores previous mode
void handleStopMapping() {
  if (!isMappingMode) {
    server.send(400, "text/plain", "Not in mapping mode");
    return;
  }
  
  // Turn off all LEDs
  pixels->clear();
  pixels->show();
  stopMappingFlash();
  
  // Exit mapping mode
  isMappingMode = false;
  mappingCurrentIndex = -1;
  mappingTotalCount = 0;
  
  // Restore previous mode
  if (previousMode != MODE_OFF) {
    switchMode(previousMode);
  } else {
    currentMode = MODE_OFF;
  }
  
  server.send(200, "text/plain", "OK");
  Serial.println("Mapping mode stopped");
}

// Reset color organ colors to defaults
void resetColorOrganColors() {
  for (int b = 0; b < NUM_BANDS; ++b) {
    bandColor[b][0] = bandColorDefault[b][0];
    bandColor[b][1] = bandColorDefault[b][1];
    bandColor[b][2] = bandColorDefault[b][2];
  }
  Serial.println("Color organ colors reset to defaults");
}

// Color organ mode handler
void handleColorOrgan() {
  // 1. Handle mode switch if requested
  if (server.hasArg("switch") && server.arg("switch") == "1") {
    if (!isModeActive(MODE_COLOR_ORGAN)) {
      switchMode(MODE_COLOR_ORGAN);
    }
  }
  
  // 2. Process parameter updates
  if (server.hasArg("reset") && server.arg("reset") == "1") {
    resetColorOrganColors();
  }
  if (server.hasArg("band") && server.hasArg("r") && server.hasArg("g") && server.hasArg("b")) {
    int band = server.arg("band").toInt();
    int r = server.arg("r").toInt();
    int g = server.arg("g").toInt();
    int b = server.arg("b").toInt();
    if (band >= 0 && band < NUM_BANDS && 
        r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255) {
      bandColor[band][0] = r;
      bandColor[band][1] = g;
      bandColor[band][2] = b;
      Serial.printf("Band %d color set to RGB(%d, %d, %d)\n", band, r, g, b);
      saveSettings();
    }
  }
  if (server.hasArg("pixelsPerChannel")) {
    int val = server.arg("pixelsPerChannel").toInt();
    if (val >= 1 && val <= 60) {
      colorOrganPixelsPerChannel = val;
      Serial.print("Color organ pixels per channel set to: ");
      Serial.println(val);
      saveSettings();
    }
  }
  if (server.hasArg("repeats")) {
    int val = server.arg("repeats").toInt();
    if (val >= 1 && val <= 10) {
      colorOrganRepeats = val;
      Serial.print("Color organ repeats set to: ");
      Serial.println(val);
      saveSettings();
    }
  }
  if (server.hasArg("colorMode")) {
    String mode = server.arg("colorMode");
    if (mode == "mirrored") {
      colorOrganColorMode = COLOR_MIRRORED;
      Serial.println("Color organ color mode set to: Mirrored");
      saveSettings();
    } else if (mode == "continuous") {
      colorOrganColorMode = COLOR_CONTINUOUS;
      Serial.println("Color organ color mode set to: Continuous");
      saveSettings();
    }
  }
  if (server.hasArg("visualMode")) {
    String mode = server.arg("visualMode");
    if (mode == "dimming") {
      colorOrganVisualMode = VISUAL_DIMMING;
      Serial.println("Color organ visual mode set to: Dimming");
      saveSettings();
    } else if (mode == "vu") {
      colorOrganVisualMode = VISUAL_VU;
      Serial.println("Color organ visual mode set to: VU Meter");
      saveSettings();
    }
  }
  if (server.hasArg("motionMode")) {
    String mode = server.arg("motionMode");
    if (mode == "forward") {
      colorOrganMotionMode = MOTION_FORWARD;
      Serial.println("Color organ motion mode set to: Forward");
      saveSettings();
    } else if (mode == "mirrored") {
      colorOrganMotionMode = MOTION_MIRRORED;
      Serial.println("Color organ motion mode set to: Mirrored");
      saveSettings();
    }
  }
  
  // 3. Return appropriate response
  if (server.args() > 0 && !server.hasArg("switch")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.send(200, "text/html", generateColorOrganHTML());
  }
}

// Cycler mode handler
// Helper function to process cycler gradient colors
void __attribute__((noinline)) processCyclerGradientColors() {
  for (int i = 0; i < 5; i++) {
    String argName = "gradient_color_" + String(i);
    if (server.hasArg(argName)) {
      String hexColor = server.arg(argName);
      if (hexColor.length() > 0 && hexColor.charAt(0) == '#') {
        hexColor = hexColor.substring(1);
      }
      if (hexColor.length() == 6) {
        char hexStr[7];
        hexColor.toCharArray(hexStr, 7);
        uint32_t colorVal = strtoul(hexStr, NULL, 16);
        cyclerGradientColors[i][0] = (colorVal >> 16) & 0xFF;
        cyclerGradientColors[i][1] = (colorVal >> 8) & 0xFF;
        cyclerGradientColors[i][2] = colorVal & 0xFF;
        Serial.print("Gradient color ");
        Serial.print(i);
        Serial.print(" set to RGB(");
        Serial.print(cyclerGradientColors[i][0]);
        Serial.print(",");
        Serial.print(cyclerGradientColors[i][1]);
        Serial.print(",");
        Serial.print(cyclerGradientColors[i][2]);
        Serial.println(")");
        saveSettings();
      }
    }
  }
}

// Helper function to process cycler basic parameters
void __attribute__((noinline)) processCyclerBasicParams() {
  if (server.hasArg("style")) {
    int style = server.arg("style").toInt();
    if (style >= 0 && style <= 4) {
      cyclerStyle = style;
      Serial.print("Cycler style set to: ");
      Serial.println(cyclerStyle);
      saveSettings();
    }
  }
  
  if (server.hasArg("speed")) {
    int speed = server.arg("speed").toInt();
    if (speed >= 25 && speed <= 150) {
      cyclerSpeed = speed;
      Serial.print("Cycler speed set to: ");
      Serial.print(cyclerSpeed);
      Serial.println(" ms");
      saveSettings();
    }
  }
  
  if (server.hasArg("density")) {
    int density = server.arg("density").toInt();
    if (density >= 10 && density <= 200) {
      cyclerDensity = density;
      Serial.print("Cycler density set to: ");
      Serial.println(cyclerDensity);
      saveSettings();
    }
  }
  
  
  if (server.hasArg("dir")) {
    int dir = server.arg("dir").toInt();
    if (dir == 1 || dir == -1) {
      cyclerDirection = dir;
      Serial.print("Cycler direction set to: ");
      Serial.println(cyclerDirection);
      saveSettings();
    }
  }
  
  if (server.hasArg("pixels")) {
    int pixels = server.arg("pixels").toInt();
    // Clamp to MAX_PIXELS
    if (pixels < 1) pixels = 1;
    if (pixels > MAX_PIXELS) pixels = MAX_PIXELS;
    cyclerPixels = pixels;
    Serial.print("Cycler pixels set to: ");
    Serial.println(cyclerPixels);
    saveSettings();
  }
}

// Helper function to process cycler gradient parameters
void __attribute__((noinline)) processCyclerGradientParams() {
  if (server.hasArg("gradient_colors")) {
    int numColors = server.arg("gradient_colors").toInt();
    if (numColors >= 2 && numColors <= 5) {
      cyclerGradientNumColors = numColors;
      Serial.print("Gradient num colors set to: ");
      Serial.println(cyclerGradientNumColors);
      saveSettings();
    }
  }
  
  if (server.hasArg("gradient_pixels")) {
    int pixelsPerSeg = server.arg("gradient_pixels").toInt();
    if (pixelsPerSeg >= 0 && pixelsPerSeg <= 20) {
      cyclerGradientPixelsPerSegment = pixelsPerSeg;
      Serial.print("Gradient pixels per segment set to: ");
      Serial.println(cyclerGradientPixelsPerSegment);
      saveSettings();
    }
  }

  if (server.hasArg("gradient_blend")) {
    String blend = server.arg("gradient_blend");
    uint8_t newMode = cyclerGradientBlendMode;
    if (blend == "rgb") {
      newMode = GRADIENT_BLEND_RGB;
    } else if (blend == "hsv") {
      newMode = GRADIENT_BLEND_HSV;
    }
    if (newMode != cyclerGradientBlendMode) {
      cyclerGradientBlendMode = newMode;
      Serial.print("Gradient blend mode set to: ");
      Serial.println(cyclerGradientBlendMode == GRADIENT_BLEND_RGB ? "RGB" : "HSV");
      saveSettings();
    }
  }
}

void handleCycler() {
  // Check if user wants to switch to this mode
  if (server.hasArg("switch") && server.arg("switch") == "1") {
    if (!isModeActive(MODE_CYCLER)) {
      switchMode(MODE_CYCLER);
    }
  }
  
  // Process any parameter updates
  processCyclerBasicParams();
  processCyclerGradientParams();
  processCyclerGradientColors();
  
  // Check if this is a fetch() call for parameter updates (has params but no switch)
  bool isFetchUpdate = server.args() > 0 && !server.hasArg("switch");
  
  // If this is a fetch() call, just return OK (don't regenerate full page)
  if (isFetchUpdate) {
    server.send(200, "text/plain", "OK");
  } else {
    server.send(200, "text/html", generateCyclerHTML());
  }
}

// Pixel chase mode handler
void handlePixelChase() {
  // 1. Handle mode switch if requested
  if (server.hasArg("switch") && server.arg("switch") == "1") {
    if (!isModeActive(MODE_PIXEL_CHASE)) {
      switchMode(MODE_PIXEL_CHASE);
    }
  }
  
  // 2. Process parameter updates
  if (server.hasArg("speed")) {
    int speed = server.arg("speed").toInt();
    if (speed >= 25 && speed <= 150) {
      pixelChaseSpeed = speed;
      Serial.print("Pixel chase speed set to: ");
      Serial.print(pixelChaseSpeed);
      Serial.println(" ms");
      saveSettings();
    }
  }
  if (server.hasArg("color")) {
    String hexColor = server.arg("color");
    if (hexColor.length() == 6) {
      long color = strtol(hexColor.c_str(), NULL, 16);
      pixelChaseR = (color >> 16) & 0xFF;
      pixelChaseG = (color >> 8) & 0xFF;
      pixelChaseB = color & 0xFF;
      Serial.print("Pixel chase color set to: R=");
      Serial.print(pixelChaseR);
      Serial.print(" G=");
      Serial.print(pixelChaseG);
      Serial.print(" B=");
      Serial.println(pixelChaseB);
      saveSettings();
    }
  }
  if (server.hasArg("pixels")) {
    int pixels = server.arg("pixels").toInt();
    if (pixels < 1) pixels = 1;
    if (pixels > MAX_PIXELS) pixels = MAX_PIXELS;
    pixelChasePixelCount = pixels;
    Serial.print("Pixel chase pixels set to: ");
    Serial.println(pixelChasePixelCount);
    saveSettings();
  }
  
  // 3. Return appropriate response
  if (server.args() > 0 && !server.hasArg("switch")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.send(200, "text/html", generatePixelChaseHTML());
  }
}

// Single color mode handler
void handleSingleColor() {
  // 1. Handle mode switch if requested
  if (server.hasArg("switch") && server.arg("switch") == "1") {
    if (!isModeActive(MODE_SINGLE_COLOR)) {
      switchMode(MODE_SINGLE_COLOR);
    }
  }
  
  // 2. Process parameter updates
  bool updated = false;
  if (server.hasArg("r") && server.hasArg("g") && server.hasArg("b")) {
    int r = server.arg("r").toInt();
    int g = server.arg("g").toInt();
    int b = server.arg("b").toInt();
    if (r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255) {
      singleColorR = r;
      singleColorG = g;
      singleColorB = b;
      updated = true;
    }
  }
  if (server.hasArg("pixels")) {
    int pixels = server.arg("pixels").toInt();
    if (pixels < 1) pixels = 1;
    if (pixels > MAX_PIXELS) pixels = MAX_PIXELS;
    singleColorPixels = pixels;
    updated = true;
    Serial.print("Single color pixels set to: ");
    Serial.println(singleColorPixels);
  }
  if (updated) {
    if (isModeActive(MODE_SINGLE_COLOR)) {
      modeSingleColor();
    }
    saveSettings();
  }
  
  // 3. Return appropriate response
  if (server.args() > 0 && !server.hasArg("switch")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.send(200, "text/html", generateSingleColorHTML());
  }
}

// Random color organ mode configuration page
String generateRandomColorOrganHTML() {
  String html = "<!DOCTYPE html><html><head>";
  html += "<title>Random Color Organ Mode - vTree-mini</title>";
  html += "<style>" + getCommonCSS() + "</style></head><body>";
  html += "<h1>Random Color Organ Mode</h1>";
  if (isModeActive(MODE_RANDOM_COLOR_ORGAN)) {
    html += "<div class='status'>Status: Active - Audio-reactive visualization with random pixel distribution</div>";
  } else {
    html += "<div class='status'>Status: Inactive</div>";
    html += "<p><button onclick=\"window.location.href='/randomcolororgan?switch=1'\">Switch to RANDOM COLOR ORGAN Mode</button></p>";
  }
  
  // Generate color pickers for each band
  const char* bandNames[] = {"Low (Bass)", "Med-Low", "Med-High", "High (Treble)"};
  for (int b = 0; b < NUM_BANDS; ++b) {
    // Convert RGB to hex for color picker
    char hexColor[8];
    sprintf(hexColor, "#%02X%02X%02X", bandColor[b][0], bandColor[b][1], bandColor[b][2]);
    
    html += "<label>" + String(bandNames[b]) + ":</label>";
    html += "<input type='color' id='colorPicker" + String(b) + "' value='" + String(hexColor) + "' "
           "onchange='updateBandColor(" + String(b) + ", this.value)'>";
  }
  
  html += "<p><small>Uses all " + String(totalPixelCount) + " pixels. Pixels are randomly distributed among the 4 bands and reshuffled every 10 seconds.</small></p>";
  
  html += "<script>";
  html += "function updateBandColor(band, hex) {";
  html += "  var r = parseInt(hex.substr(1, 2), 16);";
  html += "  var g = parseInt(hex.substr(3, 2), 16);";
  html += "  var b = parseInt(hex.substr(5, 2), 16);";
  html += "  window.location.href='/randomcolororgan?band=' + band + '&r=' + r + '&g=' + g + '&b=' + b;";
  html += "}";
  html += "</script>";
  
  html += "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p>";
  html += "</body></html>";
  return html;
}

// Random color organ mode handler
void handleRandomColorOrgan() {
  // 1. Handle mode switch if requested
  if (server.hasArg("switch") && server.arg("switch") == "1") {
    if (!isModeActive(MODE_RANDOM_COLOR_ORGAN)) {
      switchMode(MODE_RANDOM_COLOR_ORGAN);
    }
  }
  
  // 2. Process parameter updates
  if (server.hasArg("band") && server.hasArg("r") && server.hasArg("g") && server.hasArg("b")) {
    int band = server.arg("band").toInt();
    int r = server.arg("r").toInt();
    int g = server.arg("g").toInt();
    int b = server.arg("b").toInt();
    if (band >= 0 && band < NUM_BANDS && 
        r >= 0 && r <= 255 && g >= 0 && g <= 255 && b >= 0 && b <= 255) {
      bandColor[band][0] = r;
      bandColor[band][1] = g;
      bandColor[band][2] = b;
      Serial.printf("Band %d color set to RGB(%d, %d, %d)\n", band, r, g, b);
      saveSettings();
    }
  }
  
  // 3. Return appropriate response
  if (server.args() > 0 && !server.hasArg("switch")) {
    server.send(200, "text/plain", "OK");
  } else {
    server.send(200, "text/html", generateRandomColorOrganHTML());
  }
}

// Setup web server routes
void setupWebServer() {
  server.on("/", handleRoot);
  server.on("/off", handleOff);
  server.on("/pulse", handlePulse);  // VpixelMapper API endpoint (backward compatibility)
  server.on("/colororgan", handleColorOrgan);
  server.on("/cycler", handleCycler);
  server.on("/pixelchase", handlePixelChase);
  server.on("/singlecolor", handleSingleColor);
  server.on("/randomcolororgan", handleRandomColorOrgan);
  
  // VpixelMapper mapping mode endpoints
  server.on("/startmapping", handleStartMapping);
  server.on("/lighton", handleLightOn);
  server.on("/next", handleNext);
  server.on("/stopmapping", handleStopMapping);
  
  // OTA update routes
  server.on("/update", HTTP_GET, handleWebOTA);           // Show upload form
  server.on("/update", HTTP_POST, handleUpdateComplete, handleUpdate);  // Handle upload
  
  server.begin();
  Serial.println("Web server started");
  Serial.println("OTA Update available at: http://<device-ip>/update");
  Serial.println("VpixelMapper API: /startmapping, /lighton, /next, /stopmapping");
}

// ============================================================================
// MODE MANAGEMENT
// ============================================================================

// Helper function to check if a mode is currently active
// Returns true if the mode is active and not in switching state
bool isModeActive(Mode mode) {
  return (currentMode == mode && !modeSwitching);
}

// Switches to a new mode with red feedback
// Sets all LEDs red immediately, records timestamp, stops current mode,
// initializes new mode, then switches after 1 second
// Directly activate a mode without red feedback (used during startup)
void activateModeDirect(Mode newMode) {
  // Stop current mode's processing
  if (currentMode == MODE_COLOR_ORGAN || currentMode == MODE_RANDOM_COLOR_ORGAN) {
    // Stop I2S when leaving color organ modes
    i2s_driver_uninstall(I2S_PORT);
    Serial.println("I2S stopped (leaving color organ mode)");
  }
  
  // Switch to new mode immediately
  currentMode = newMode;
  modeSwitching = false;
  
  // Ensure all configured LEDs turn off
  for (int i = 0; i < totalPixelCount; i++) {
    pixels->setPixelColor(i, 0);  // Set to black (off)
  }
  pixels->show();  // Update the strip
  
  // Complete initialization of new mode
  if (currentMode == MODE_COLOR_ORGAN) {
    setupI2S();  // Initialize I2S for color organ mode
    Serial.println("Color organ mode active (I2S started)");
  } else if (currentMode == MODE_CYCLER) {
    cyclerTimeBase = 0;  // Reset cycler time base
    Serial.println("Cycler mode active");
  } else if (currentMode == MODE_PIXEL_CHASE) {
    pixelChaseCurrentIndex = 0;  // Reset to first LED
    Serial.println("Pixel chase mode active");
  } else if (currentMode == MODE_OFF) {
    pixels->clear();
    pixels->show();
    Serial.println("Off mode active");
  } else if (currentMode == MODE_SINGLE_COLOR) {
    // Update LEDs immediately with current color settings
    modeSingleColor();
    Serial.println("Single color mode active");
  } else if (currentMode == MODE_RANDOM_COLOR_ORGAN) {
    setupI2S();  // Initialize I2S for random color organ mode
    randomColorOrganLastReshuffle = 0;  // Force immediate reshuffle
    Serial.println("Random color organ mode active (I2S started)");
  }
  
  // Reconfigure button (fixes OTA when booting directly into a saved mode)
  reconfigureButton();
  
  // Save mode to EEPROM
  saveSettings();
}

void switchMode(Mode newMode) {
  // Immediately set all LEDs to red (128 brightness) for visual feedback
  for (int i = 0; i < totalPixelCount; ++i) {
    pixels->setPixelColor(i, pixels->Color(128, 0, 0));  // Red at half brightness
  }
  pixels->show();

  // Record the switch request time
  modeSwitchTime = millis();
  pendingMode = newMode;
  modeSwitching = true;
  
  // Stop current mode's processing
  if (currentMode == MODE_COLOR_ORGAN || currentMode == MODE_RANDOM_COLOR_ORGAN) {
    // Stop I2S when leaving color organ modes
    i2s_driver_uninstall(I2S_PORT);
    Serial.println("I2S stopped (leaving color organ mode)");
  }
  
  // Initialize new mode (but don't activate yet - wait for red feedback)
  if (newMode == MODE_COLOR_ORGAN) {
    // I2S will be initialized after red feedback completes
    Serial.println("Color organ mode queued (I2S will start after feedback)");
  } else if (newMode == MODE_CYCLER) {
    cyclerTimeBase = 0;  // Reset cycler time base
    Serial.println("Cycler mode queued");
  } else if (newMode == MODE_PIXEL_CHASE) {
    pixelChaseCurrentIndex = 0;  // Reset to first LED
    Serial.println("Pixel chase mode queued");
  } else if (newMode == MODE_OFF) {
    Serial.println("Off mode queued");
  } else if (newMode == MODE_SINGLE_COLOR) {
    Serial.println("Single color mode queued");
  } else if (newMode == MODE_RANDOM_COLOR_ORGAN) {
    // Initialize random pixel map on first entry
    randomColorOrganLastReshuffle = 0;  // Force immediate reshuffle
    Serial.println("Random color organ mode queued");
  }
  
  // Save mode to EEPROM (will be saved again when it actually activates, but save now too)
  saveSettings();
}

// Checks if mode switch red feedback period has elapsed and completes the switch
void checkModeSwitch() {
  if (modeSwitching) {
    unsigned long elapsed = millis() - modeSwitchTime;
    if (elapsed >= MODE_SWITCH_RED_DURATION_MS) {
      // Red feedback period complete - switch to new mode
      currentMode = pendingMode;
      modeSwitching = false;
      
      // Ensure all configured LEDs turn off before activating next mode
      for (int i = 0; i < totalPixelCount; i++) {
        pixels->setPixelColor(i, 0);  // Set to black (off)
      }
      pixels->show();  // Update the strip
      
      // Complete initialization of new mode
      if (currentMode == MODE_COLOR_ORGAN) {
        setupI2S();  // Initialize I2S for color organ mode
        Serial.println("Color organ mode active (I2S started)");
      } else if (currentMode == MODE_CYCLER) {
        Serial.println("Cycler mode active");
      } else if (currentMode == MODE_PIXEL_CHASE) {
        pixelChaseCurrentIndex = 0;  // Reset to first LED
        Serial.println("Pixel chase mode active");
      } else if (currentMode == MODE_OFF) {
        pixels->clear();
        pixels->show();
        Serial.println("Off mode active");
      } else if (currentMode == MODE_SINGLE_COLOR) {
        // Update LEDs immediately with current color settings
        modeSingleColor();
        Serial.println("Single color mode active");
      } else if (currentMode == MODE_RANDOM_COLOR_ORGAN) {
        setupI2S();  // Initialize I2S for random color organ mode
        // Force immediate reshuffle of pixel assignments
        randomColorOrganLastReshuffle = 0;
        Serial.println("Random color organ mode active (I2S started)");
      }
      
      // Reconfigure button (fixes OTA after normal mode switches)
      reconfigureButton();
      
      // Save mode to EEPROM when it actually activates
      saveSettings();
    }
  }
}

// ============================================================================
// MODE HANDLERS
// ============================================================================

// Off mode: all LEDs off
void modeOff() {
  pixels->clear();
  pixels->show();
}

// ============================================================================
// HSV COLOR CONVERSION FUNCTIONS
// ============================================================================

// Convert HSV to RGB
// hue: 0-360, saturation: 0-255, value: 0-255
// Output: r, g, b (0-255 each)
void hsvToRgb(uint16_t hue, uint8_t saturation, uint8_t value, uint8_t &r, uint8_t &g, uint8_t &b) {
  // Normalize hue to 0-360
  hue = hue % 360;
  
  // Normalize saturation and value to 0-1
  float s = (float)saturation / 255.0f;
  float v = (float)value / 255.0f;
  
  // Calculate chroma
  float c = v * s;
  float x = c * (1.0f - fabsf(fmodf((float)hue / 60.0f, 2.0f) - 1.0f));
  float m = v - c;
  
  float r_f, g_f, b_f;
  
  if (hue < 60) {
    r_f = c; g_f = x; b_f = 0;
  } else if (hue < 120) {
    r_f = x; g_f = c; b_f = 0;
  } else if (hue < 180) {
    r_f = 0; g_f = c; b_f = x;
  } else if (hue < 240) {
    r_f = 0; g_f = x; b_f = c;
  } else if (hue < 300) {
    r_f = x; g_f = 0; b_f = c;
  } else {
    r_f = c; g_f = 0; b_f = x;
  }
  
  r = (uint8_t)((r_f + m) * 255.0f);
  g = (uint8_t)((g_f + m) * 255.0f);
  b = (uint8_t)((b_f + m) * 255.0f);
}

// Convert RGB to HSV
// r, g, b: 0-255 each
// Output: hue (0-360), saturation (0-255), value (0-255)
void rgbToHsv(uint8_t r, uint8_t g, uint8_t b, uint16_t &hue, uint8_t &saturation, uint8_t &value) {
  float r_f = (float)r / 255.0f;
  float g_f = (float)g / 255.0f;
  float b_f = (float)b / 255.0f;
  
  float max_val = fmaxf(fmaxf(r_f, g_f), b_f);
  float min_val = fminf(fminf(r_f, g_f), b_f);
  float delta = max_val - min_val;
  
  // Value
  value = (uint8_t)(max_val * 255.0f);
  
  // Saturation
  if (max_val < 0.0001f) {
    saturation = 0;
    hue = 0;
    return;
  }
  saturation = (uint8_t)((delta / max_val) * 255.0f);
  
  // Hue
  if (delta < 0.0001f) {
    hue = 0;
    return;
  }
  
  if (max_val == r_f) {
    hue = (uint16_t)(60.0f * fmodf((g_f - b_f) / delta + 6.0f, 6.0f));
  } else if (max_val == g_f) {
    hue = (uint16_t)(60.0f * (((b_f - r_f) / delta) + 2.0f));
  } else {
    hue = (uint16_t)(60.0f * (((r_f - g_f) / delta) + 4.0f));
  }
  
  if (hue >= 360) hue = 0;
}

// Interpolate between two RGB colors in HSV space for smooth transitions
// color1, color2: RGB arrays [r, g, b]
// t: interpolation factor (0.0 = color1, 1.0 = color2)
// Output: interpolated RGB in result
void interpolateColorHSV(uint8_t color1[3], uint8_t color2[3], float t, uint8_t result[3]) {
  // Clamp t to [0, 1]
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  
  // Convert both colors to HSV
  uint16_t h1, h2;
  uint8_t s1, s2, v1, v2;
  rgbToHsv(color1[0], color1[1], color1[2], h1, s1, v1);
  rgbToHsv(color2[0], color2[1], color2[2], h2, s2, v2);
  
  // Interpolate hue (handle wraparound at 360)
  float h_diff = (float)h2 - (float)h1;
  if (h_diff > 180.0f) h_diff -= 360.0f;
  if (h_diff < -180.0f) h_diff += 360.0f;
  float h_interp = (float)h1 + h_diff * t;
  if (h_interp < 0.0f) h_interp += 360.0f;
  if (h_interp >= 360.0f) h_interp -= 360.0f;
  
  // Interpolate saturation and value linearly
  float s_interp = (float)s1 + ((float)s2 - (float)s1) * t;
  float v_interp = (float)v1 + ((float)v2 - (float)v1) * t;
  
  // Convert back to RGB
  hsvToRgb((uint16_t)h_interp, (uint8_t)s_interp, (uint8_t)v_interp, result[0], result[1], result[2]);
}

// Interpolate directly in RGB space (no new hues)
void interpolateColorRGB(uint8_t color1[3], uint8_t color2[3], float t, uint8_t result[3]) {
  if (t < 0.0f) t = 0.0f;
  if (t > 1.0f) t = 1.0f;
  for (int c = 0; c < 3; ++c) {
    float start = (float)color1[c];
    float end = (float)color2[c];
    float val = start + (end - start) * t;
    if (val < 0.0f) val = 0.0f;
    if (val > 255.0f) val = 255.0f;
    result[c] = (uint8_t)(val + 0.5f);
  }
}

// Color organ mode: audio-reactive visualization
void modeColorOrgan() {
  frameCount++;  // Increment frame counter (used for debug output throttling)

  // Capture audio frame
  captureAudioFrame();

  // Compute FFT and band energies
  float energy[NUM_BANDS];
  computeBandEnergies(energy);

  // Update band levels with auto-EQ
  updateBandLevels(energy);

  // Apply global auto-gain
  float scaledLevel[NUM_BANDS];
  applyAutoGain(scaledLevel);

  // Map to LEDs and update display
  updateLEDs(scaledLevel);
}

// Cycler mode: color chasing effect
void modeCycler() {
  static unsigned long lastUpdate = 0;
  unsigned long now = millis();
  if (now - lastUpdate < cyclerSpeed) return;
  lastUpdate = now;
  
  cyclerTimeBase += 3;  // Normal speed increment
  
  // Use ALL pixels defined in totalPixelCount
  int pixelsToUse = totalPixelCount;
  
  for (int i = 0; i < pixelsToUse; i++) {
    uint32_t color = 0;
    
    // ── STYLE 0 ── Original dreamy pastel (smooth flowing wave)
    if (cyclerStyle == 0) {
      // Each pixel has a base position in the color cycle
      // Time slowly shifts all pixels through the color spectrum
      // Density controls how many color bands are visible across the strip
      float pixelPosition = (float)i / (float)pixelsToUse;  // 0.0 to 1.0
      float numBands = cyclerDensity / 10.0f;  // How many color cycles across the strip
      
      // Calculate this pixel's phase with smooth temporal progression
      // The key: time increment is VERY small relative to 360 degrees
      float phase = fmodf((cyclerTimeBase * 0.1f * (cyclerDirection > 0 ? 1.0f : -1.0f)) + (pixelPosition * numBands * 360.0f), 360.0f);
      if (phase < 0) phase += 360.0f;
      
      // Use floating point for smooth interpolation between sine table entries
      int phase1 = (int)phase;
      int phase2 = (phase1 + 1) % 360;
      float frac = phase - phase1;
      
      // Interpolate between adjacent sine table values for ultra-smooth transitions
      float r = sineTable[phase1] * (1.0f - frac) + sineTable[phase2] * frac;
      float g = sineTable[(phase1 + 120) % 360] * (1.0f - frac) + sineTable[(phase2 + 120) % 360] * frac;
      float b = sineTable[(phase1 + 240) % 360] * (1.0f - frac) + sineTable[(phase2 + 240) % 360] * frac;
      
      color = pixels->Color((uint8_t)r, (uint8_t)g, (uint8_t)b);
    }
    
    // ── STYLE 1 ── Vibrant rainbow (smooth moving HSV rainbow)
    else if (cyclerStyle == 1) {
      // Smooth HSV rainbow with gradual color transitions
      float pixelPosition = (float)i / (float)pixelsToUse;
      float numBands = cyclerDensity / 10.0f;
      
      // Very slow temporal progression for smooth pixel-by-pixel changes
      float hue = fmodf((cyclerTimeBase * 0.1f * (cyclerDirection > 0 ? 1.0f : -1.0f)) + (pixelPosition * numBands * 360.0f), 360.0f);
      if (hue < 0) hue += 360.0f;
      
      // Convert HSV to RGB with smooth interpolation
      float c = 255.0f;
      float h = hue / 60.0f;
      float x = c * (1.0f - fabsf(fmodf(h, 2.0f) - 1.0f));
      int sector = (int)h % 6;
      
      float r, g, b;
      if (sector == 0) {
        r = c; g = x; b = 0;
      } else if (sector == 1) {
        r = x; g = c; b = 0;
      } else if (sector == 2) {
        r = 0; g = c; b = x;
      } else if (sector == 3) {
        r = 0; g = x; b = c;
      } else if (sector == 4) {
        r = x; g = 0; b = c;
      } else {
        r = c; g = 0; b = x;
      }
      
      color = pixels->Color((uint8_t)r, (uint8_t)g, (uint8_t)b);
    }
    
    // ── STYLE 2 ── Theater chase rainbow
    else if (cyclerStyle == 2) {
      float pixelPosition = (float)i / (float)pixelsToUse;
      float numBands = cyclerDensity / 10.0f;
      
      // Medium speed with smooth transitions
      float hue = fmodf((cyclerTimeBase * 0.2f * (cyclerDirection > 0 ? 1.0f : -1.0f)) + (pixelPosition * numBands * 360.0f), 360.0f);
      if (hue < 0) hue += 360.0f;
      
      uint8_t r, g, b;
      hsvToRgb((int)hue, 255, 255, r, g, b);
      color = pixels->Color(r, g, b);
    }
    
    // ── STYLE 3 ── Fast rainbow wave
    else if (cyclerStyle == 3) {
      float pixelPosition = (float)i / (float)pixelsToUse;
      float numBands = cyclerDensity / 10.0f;
      
      // Faster but still smooth
      float hue = fmodf((cyclerTimeBase * 0.4f * (cyclerDirection > 0 ? 1.0f : -1.0f)) + (pixelPosition * numBands * 360.0f), 360.0f);
      if (hue < 0) hue += 360.0f;
      
      uint8_t r, g, b;
      hsvToRgb((int)hue, 255, 255, r, g, b);
      color = pixels->Color(r, g, b);
    }
    
    // ── STYLE 4 ── Custom gradient mode (ultra-smooth flowing gradient)
    else if (cyclerStyle == 4) {
      uint8_t numColors = cyclerGradientNumColors;
      if (numColors < 2) numColors = 2;
      if (numColors > 5) numColors = 5;
      
      // Each pixel has a position in the gradient cycle
      float pixelPosition = (float)i / (float)pixelsToUse;
      float numBands = cyclerDensity / 10.0f;  // How many gradient cycles across the strip
      
      // Calculate smooth position in gradient (0.0 to numColors)
      // Time progresses very slowly for smooth transitions
      float gradientPos = fmodf((cyclerTimeBase * 0.05f * (cyclerDirection > 0 ? 1.0f : -1.0f)) + (pixelPosition * numBands * numColors), (float)numColors);
      if (gradientPos < 0) gradientPos += numColors;
      
      // Determine which two colors to interpolate between
      int colorIndex1 = (int)gradientPos;
      int colorIndex2 = (colorIndex1 + 1) % numColors;
      
      // Smooth interpolation factor (0.0 to 1.0)
      float t = gradientPos - colorIndex1;
      
      // Get the two colors
      uint8_t color1[3] = {
        cyclerGradientColors[colorIndex1][0],
        cyclerGradientColors[colorIndex1][1],
        cyclerGradientColors[colorIndex1][2]
      };
      
      uint8_t color2[3] = {
        cyclerGradientColors[colorIndex2][0],
        cyclerGradientColors[colorIndex2][1],
        cyclerGradientColors[colorIndex2][2]
      };
      
      // Interpolate colors using selected blend mode
      uint8_t result[3];
      if (cyclerGradientBlendMode == GRADIENT_BLEND_RGB) {
        interpolateColorRGB(color1, color2, t, result);
      } else {
        interpolateColorHSV(color1, color2, t, result);
      }
      color = pixels->Color(result[0], result[1], result[2]);
    }
    
    // Apply global brightness
    float brightnessScale = (float)globalBrightness / 255.0f;
    uint8_t r = (uint8_t)((color >> 16 & 0xFF) * brightnessScale);
    uint8_t g = (uint8_t)((color >> 8  & 0xFF) * brightnessScale);
    uint8_t b = (uint8_t)((color       & 0xFF) * brightnessScale);
    pixels->setPixelColor(i, r, g, b);
  }
  
  pixels->show();
}

// Pixel chase mode: cycles through LEDs one at a time
void modePixelChase() {
  // Use ALL pixels defined in totalPixelCount
  int pixelsToUse = totalPixelCount;
  
  // Non-blocking timing: only update if enough time has passed
  static unsigned long lastUpdate = 0;
  unsigned long now = millis();
  
  // Check if it's time to update (pixelChaseSpeed controls update rate)
  if (now - lastUpdate >= pixelChaseSpeed) {
    lastUpdate = now;
    
    // Clear all LEDs first
    pixels->clear();
    
    // Light the current LED with selected color
    if (pixelChaseCurrentIndex < pixelsToUse) {
      pixels->setPixelColor(pixelChaseCurrentIndex, pixels->Color(pixelChaseR, pixelChaseG, pixelChaseB));
    }
    
    // Increment index and wrap around
    pixelChaseCurrentIndex = (pixelChaseCurrentIndex + 1) % pixelsToUse;
    
    pixels->show();  // Update the strip
  }
}

// Single color mode: solid color across all LEDs
void modeSingleColor() {
  // Calculate final RGB values scaled by global brightness
  // Brightness is 0-255, so we scale each color component
  float brightnessScale = (float)globalBrightness / 255.0f;
  uint8_t r = (uint8_t)(singleColorR * brightnessScale);
  uint8_t g = (uint8_t)(singleColorG * brightnessScale);
  uint8_t b = (uint8_t)(singleColorB * brightnessScale);
  
  // Use ALL pixels defined in totalPixelCount
  for (int i = 0; i < totalPixelCount; ++i) {
    pixels->setPixelColor(i, pixels->Color(r, g, b));
  }
  
  pixels->show();  // Update the strip
}

// Random color organ mode: audio-reactive visualization with random pixel distribution
void modeRandomColorOrgan() {
  frameCount++;  // Increment frame counter (used for debug output throttling)

  // Check if it's time to reshuffle pixel assignments (every 10 seconds)
  unsigned long now = millis();
  if (now - randomColorOrganLastReshuffle >= RANDOM_COLOR_ORGAN_RESHUFFLE_INTERVAL_MS) {
    // Time to reshuffle - randomly assign pixels to bands
    randomColorOrganLastReshuffle = now;
    
    // Initialize all pixels as unused
    for (int i = 0; i < MAX_PIXELS; ++i) {
      randomColorOrganPixelMap[i] = -1;  // -1 means unused
    }
    
    // Use ALL pixels defined in totalPixelCount
    int pixelsToUse = totalPixelCount;
    
    // Distribute pixels to bands: n/4 per band, remainder distributed 1,1,2 or 1,2,3
    int basePixelsPerBand = pixelsToUse / NUM_BANDS;
    int remainder = pixelsToUse % NUM_BANDS;
    
    int pixelsPerBand[NUM_BANDS];
    for (int b = 0; b < NUM_BANDS; ++b) {
      pixelsPerBand[b] = basePixelsPerBand;
      // Distribute remainder: first bands get +1
      if (b < remainder) {
        pixelsPerBand[b]++;
      }
    }
    
    // Create array of all pixel indices to shuffle
    int availablePixels[MAX_PIXELS];
    for (int i = 0; i < pixelsToUse; ++i) {
      availablePixels[i] = i;
    }
    
    // Shuffle the array using Fisher-Yates algorithm
    for (int i = pixelsToUse - 1; i > 0; --i) {
      int j = random(0, i + 1);  // Random index from 0 to i
      int temp = availablePixels[i];
      availablePixels[i] = availablePixels[j];
      availablePixels[j] = temp;
    }
    
    // Assign shuffled pixels to bands
    int pixelIdx = 0;
    for (int b = 0; b < NUM_BANDS; ++b) {
      for (int p = 0; p < pixelsPerBand[b] && pixelIdx < pixelsToUse; ++p) {
        randomColorOrganPixelMap[availablePixels[pixelIdx++]] = b;
      }
    }
    
    Serial.print("Random color organ reshuffled: ");
    Serial.print(pixelsToUse);
    Serial.println(" pixels");
  }

  // Capture audio frame
  captureAudioFrame();

  // Compute FFT and band energies
  float energy[NUM_BANDS];
  computeBandEnergies(energy);

  // Update band levels with auto-EQ
  updateBandLevels(energy);

  // Apply global auto-gain
  float scaledLevel[NUM_BANDS];
  applyAutoGain(scaledLevel);

  // Map each band's level to its randomly assigned pixels using dimming mode
  // First, turn off all pixels that were previously lit
  for (int i = 0; i < totalPixelCount; ++i) {
    if (randomColorOrganPixelMap[i] < 0) {
      pixels->setPixelColor(i, 0);  // Turn off pixels not assigned to any band
    }
  }
  
  // Then light up pixels based on their assigned bands
  for (int i = 0; i < totalPixelCount; ++i) {
    int band = randomColorOrganPixelMap[i];
    if (band >= 0 && band < NUM_BANDS) {
      // This pixel belongs to this band
      float level = scaledLevel[band];
  if (level < 0.0f) level = 0.0f;
      if (level > 1.0f) level = 1.0f;
      
      // Apply gamma correction
      float gval = powf(level, LED_GAMMA);
      float brightness = gval * 255.0f;
      float globalBrightnessScale = (float)globalBrightness / 255.0f;
      brightness = brightness * globalBrightnessScale;
      
      // Calculate RGB values scaled by brightness
      uint8_t r = (uint8_t)((bandColor[band][0] * brightness) / 255.0f);
      uint8_t g = (uint8_t)((bandColor[band][1] * brightness) / 255.0f);
      uint8_t bl = (uint8_t)((bandColor[band][2] * brightness) / 255.0f);
      
      pixels->setPixelColor(i, pixels->Color(r, g, bl));
    }
  }
  
  pixels->show();  // Update the strip
}

// Future mode handlers (placeholders for expansion)
// void modeColorWheel() { ... }
// void modePastelRainbow() { ... }

// ============================================================================
// EEPROM PERSISTENT STORAGE
// ============================================================================

// Load all settings from EEPROM
void loadSettings() {
  // Check if EEPROM has been initialized (magic number check)
  uint16_t magic = EEPROM.read(EEPROM_ADDR_MAGIC) | (EEPROM.read(EEPROM_ADDR_MAGIC + 1) << 8);
  
  if (magic != EEPROM_MAGIC) {
    // EEPROM not initialized - use defaults
    Serial.println("EEPROM not initialized, using defaults");
    return;
  }
  
  // Load current mode
  uint8_t savedMode = EEPROM.read(EEPROM_ADDR_CURRENT_MODE);
  if (savedMode >= MODE_OFF && savedMode <= MODE_RANDOM_COLOR_ORGAN) {
    currentMode = (Mode)savedMode;
    Serial.print("Loaded saved mode: ");
    Serial.println(currentMode);
  }
  
  // Load global brightness
  uint8_t savedBrightness = EEPROM.read(EEPROM_ADDR_GLOBAL_BRIGHTNESS);
  if (savedBrightness <= 255) {
    globalBrightness = savedBrightness;
    Serial.print("Loaded global brightness: ");
    Serial.println(globalBrightness);
  }
  
  // Load pixel color order
  uint8_t colorOrder = EEPROM.read(EEPROM_ADDR_COLOR_ORDER);
  if (colorOrder == COLOR_ORDER_GRB || colorOrder == COLOR_ORDER_RGB) {
    pixelColorOrder = (ColorOrderMode)colorOrder;
    Serial.print("Loaded color order: ");
    Serial.println(pixelColorOrder == COLOR_ORDER_GRB ? "GRB" : "RGB");
  }

  // Load total pixel count (2 bytes, little endian)
  uint16_t savedPixelCount = EEPROM.read(EEPROM_ADDR_TOTAL_PIXEL_COUNT) |
                             (EEPROM.read(EEPROM_ADDR_TOTAL_PIXEL_COUNT + 1) << 8);
  if (savedPixelCount >= 1 && savedPixelCount <= MAX_PIXELS) {
    totalPixelCount = savedPixelCount;
  } else {
    totalPixelCount = 120;  // Default
  }
  Serial.print("Loaded total pixel count: ");
  Serial.println(totalPixelCount);
  
  // Load band colors (4 bands * 3 RGB = 12 bytes)
  for (int b = 0; b < NUM_BANDS; ++b) {
    bandColor[b][0] = EEPROM.read(EEPROM_ADDR_BAND_COLORS + (b * 3) + 0);
    bandColor[b][1] = EEPROM.read(EEPROM_ADDR_BAND_COLORS + (b * 3) + 1);
    bandColor[b][2] = EEPROM.read(EEPROM_ADDR_BAND_COLORS + (b * 3) + 2);
  }
  Serial.println("Loaded band colors from EEPROM");
  
  // Load color organ config
  colorOrganPixelsPerChannel = EEPROM.read(EEPROM_ADDR_COLOR_ORGAN_CONFIG);
  if (colorOrganPixelsPerChannel < 1 || colorOrganPixelsPerChannel > 60) {
    colorOrganPixelsPerChannel = 15;  // Default
  }
  colorOrganRepeats = EEPROM.read(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 1);
  if (colorOrganRepeats < 1 || colorOrganRepeats > 10) {
    colorOrganRepeats = 2;  // Default
  }
  uint8_t colorMode = EEPROM.read(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 2);
  if (colorMode == COLOR_MIRRORED || colorMode == COLOR_CONTINUOUS) {
    colorOrganColorMode = (ColorRepeatMode)colorMode;
  }
  uint8_t visualMode = EEPROM.read(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 3);
  if (visualMode == VISUAL_DIMMING || visualMode == VISUAL_VU) {
    colorOrganVisualMode = (VisualMode)visualMode;
  }
  uint8_t motionMode = EEPROM.read(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 4);
  if (motionMode == MOTION_FORWARD || motionMode == MOTION_MIRRORED) {
    colorOrganMotionMode = (MotionMode)motionMode;
  }
  
  // Load cycler config
  cyclerSpeed = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG);
  if (cyclerSpeed < 25 || cyclerSpeed > 150) {
    cyclerSpeed = 50;  // Default
  }
  cyclerPixels = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 2) | (EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 3) << 8);
  if (cyclerPixels < 1 || cyclerPixels > MAX_PIXELS) {
    cyclerPixels = min(MAX_PIXELS, 120);  // Default within bounds
  }
  
  // Load new cycler parameters (with backward compatibility)
  uint8_t style = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 4);
  if (style <= 4) {
    cyclerStyle = style;
  } else {
    cyclerStyle = 0;  // Default
  }
  
  uint8_t density = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 5);
  if (density >= 10 && density <= 200) {
    cyclerDensity = density;
  } else {
    cyclerDensity = 80;  // Default
  }
  
  int8_t dir = (int8_t)EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 6);
  if (dir == 1 || dir == -1) {
    cyclerDirection = dir;
  } else {
    cyclerDirection = 1;  // Default
  }
  
  // Load gradient settings
  uint8_t numColors = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 7);
  if (numColors >= 2 && numColors <= 5) {
    cyclerGradientNumColors = numColors;
  } else {
    cyclerGradientNumColors = 2;  // Default
  }
  
  uint8_t pixelsPerSeg = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 8);
  if (pixelsPerSeg <= 20) {
    cyclerGradientPixelsPerSegment = pixelsPerSeg;
  } else {
    cyclerGradientPixelsPerSegment = 8;  // Default
  }
  
  // Load gradient colors (5 colors × 3 RGB = 15 bytes)
  for (int i = 0; i < 5; i++) {
    for (int j = 0; j < 3; j++) {
      cyclerGradientColors[i][j] = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 9 + (i * 3) + j);
    }
  }
  uint8_t blendMode = EEPROM.read(EEPROM_ADDR_CYCLER_CONFIG + 24);
  if (blendMode == GRADIENT_BLEND_RGB) {
    cyclerGradientBlendMode = GRADIENT_BLEND_RGB;
  } else {
    cyclerGradientBlendMode = GRADIENT_BLEND_HSV;
  }
  
  // Load single color config
  singleColorR = EEPROM.read(EEPROM_ADDR_SINGLE_COLOR_CONFIG);
  singleColorG = EEPROM.read(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 1);
  singleColorB = EEPROM.read(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 2);
  singleColorPixels = EEPROM.read(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 4) | (EEPROM.read(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 5) << 8);
  if (singleColorPixels < 1 || singleColorPixels > MAX_PIXELS) {
    singleColorPixels = min(MAX_PIXELS, 120);  // Default
  }
  
  // Load pixel chase config
  pixelChaseSpeed = EEPROM.read(EEPROM_ADDR_PIXEL_CHASE_CONFIG);
  if (pixelChaseSpeed < 25 || pixelChaseSpeed > 150) {
    pixelChaseSpeed = 50;  // Default
  }
  pixelChaseR = EEPROM.read(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 1);
  pixelChaseG = EEPROM.read(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 2);
  pixelChaseB = EEPROM.read(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 3);
  pixelChasePixelCount = EEPROM.read(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 4) | (EEPROM.read(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 5) << 8);
  if (pixelChasePixelCount < 1 || pixelChasePixelCount > MAX_PIXELS) {
    pixelChasePixelCount = min(MAX_PIXELS, 10);  // Default
  }
  
  clampPixelDependentValues();

  Serial.println("Settings loaded from EEPROM");
}

// Save all settings to EEPROM
void saveSettings() {
  // Write magic number to indicate EEPROM is initialized
  EEPROM.write(EEPROM_ADDR_MAGIC, EEPROM_MAGIC & 0xFF);
  EEPROM.write(EEPROM_ADDR_MAGIC + 1, (EEPROM_MAGIC >> 8) & 0xFF);
  
  // Save current mode
  EEPROM.write(EEPROM_ADDR_CURRENT_MODE, currentMode);
  
  // Save global brightness
  EEPROM.write(EEPROM_ADDR_GLOBAL_BRIGHTNESS, globalBrightness);
  
  // Save pixel color order
  EEPROM.write(EEPROM_ADDR_COLOR_ORDER, pixelColorOrder);
  
  // Save total pixel count
  EEPROM.write(EEPROM_ADDR_TOTAL_PIXEL_COUNT, totalPixelCount & 0xFF);
  EEPROM.write(EEPROM_ADDR_TOTAL_PIXEL_COUNT + 1, (totalPixelCount >> 8) & 0xFF);
  
  // Save band colors
  for (int b = 0; b < NUM_BANDS; ++b) {
    EEPROM.write(EEPROM_ADDR_BAND_COLORS + (b * 3) + 0, bandColor[b][0]);
    EEPROM.write(EEPROM_ADDR_BAND_COLORS + (b * 3) + 1, bandColor[b][1]);
    EEPROM.write(EEPROM_ADDR_BAND_COLORS + (b * 3) + 2, bandColor[b][2]);
  }
  
  // Save color organ config
  EEPROM.write(EEPROM_ADDR_COLOR_ORGAN_CONFIG, colorOrganPixelsPerChannel);
  EEPROM.write(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 1, colorOrganRepeats);
  EEPROM.write(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 2, colorOrganColorMode);
  EEPROM.write(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 3, colorOrganVisualMode);
  EEPROM.write(EEPROM_ADDR_COLOR_ORGAN_CONFIG + 4, colorOrganMotionMode);
  
  // Save cycler config
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG, cyclerSpeed);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 2, cyclerPixels & 0xFF);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 3, (cyclerPixels >> 8) & 0xFF);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 4, cyclerStyle);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 5, cyclerDensity);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 6, (uint8_t)cyclerDirection);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 7, cyclerGradientNumColors);
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 8, cyclerGradientPixelsPerSegment);
  
  // Save gradient colors (5 colors × 3 RGB = 15 bytes)
  for (int i = 0; i < 5; i++) {
    for (int j = 0; j < 3; j++) {
      EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 9 + (i * 3) + j, cyclerGradientColors[i][j]);
    }
  }
  EEPROM.write(EEPROM_ADDR_CYCLER_CONFIG + 24, cyclerGradientBlendMode);
  
  // Save single color config
  EEPROM.write(EEPROM_ADDR_SINGLE_COLOR_CONFIG, singleColorR);
  EEPROM.write(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 1, singleColorG);
  EEPROM.write(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 2, singleColorB);
  EEPROM.write(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 4, singleColorPixels & 0xFF);
  EEPROM.write(EEPROM_ADDR_SINGLE_COLOR_CONFIG + 5, (singleColorPixels >> 8) & 0xFF);
  
  // Save pixel chase config
  EEPROM.write(EEPROM_ADDR_PIXEL_CHASE_CONFIG, pixelChaseSpeed);
  EEPROM.write(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 1, pixelChaseR);
  EEPROM.write(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 2, pixelChaseG);
  EEPROM.write(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 3, pixelChaseB);
  EEPROM.write(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 4, pixelChasePixelCount & 0xFF);
  EEPROM.write(EEPROM_ADDR_PIXEL_CHASE_CONFIG + 5, (pixelChasePixelCount >> 8) & 0xFF);
  
  // Commit changes to EEPROM
  EEPROM.commit();
  Serial.println("Settings saved to EEPROM");
}

// ============================================================================
// SETUP
// ============================================================================

void setup() {
  // ============================================================================
  // ARDUINO SETUP FUNCTION - Runs once at startup
  // ============================================================================
  // This function initializes all hardware and prepares the system for operation
  
  // Initialize Serial communication for debugging
  // 115200 baud = 115,200 bits per second (fast enough for debug output)
  Serial.begin(115200);
  delay(SERIAL_INIT_DELAY_MS);  // Wait for Serial to initialize (some boards need this)
  Serial.println("ESP32-C3 Color-Organ (Auto-EQ + Auto-Gain)");
  // Print startup message so we know the program is running

  deviceHostname = generateUniqueHostname();
  Serial.print("Device hostname initialized to: ");
  Serial.println(deviceHostname);

  // Initialize EEPROM for persistent storage
  EEPROM.begin(EEPROM_SIZE);
  loadSettings();  // Load saved settings from EEPROM
  clampPixelDependentValues();  // Ensure defaults are within valid bounds

  // Initialize NeoPixel library and LED strip
  // Create pixels object with current color order
  uint8_t colorOrder = (pixelColorOrder == COLOR_ORDER_GRB) ? NEO_GRB : NEO_RGB;
  pixels = new Adafruit_NeoPixel(totalPixelCount, NEO_PIN, colorOrder + NEO_KHZ800);
  pixels->begin();  // Start the NeoPixel library (sets up timing, etc.)
  pixels->setBrightness(255);  // Set global brightness to maximum (255 = 100%)
                               // Note: We still cap individual pixels at MAX_BRIGHT (128)
                               // This global setting is a library-level limit
                               // Per-pixel brightness (in updateLEDs) is what actually controls LEDs

  // Quick self-test: flash all LEDs dim red to verify they're working
  // This helps diagnose hardware issues before audio processing starts
  pixels->clear();  // Turn off all LEDs first
  for (int i = 0; i < totalPixelCount; ++i) {
    pixels->setPixelColor(i, pixels->Color(LED_SELF_TEST_RED, LED_SELF_TEST_GREEN, LED_SELF_TEST_BLUE));
  }
  pixels->show();  // Update LEDs (they should all glow dim red)
  delay(TEST_LED_DELAY_MS);    // Wait so user can see the test
  pixels->clear(); // Turn off all LEDs
  pixels->show();  // Update LEDs (they should all turn off)
  // If LEDs don't light up here, there's a hardware/wiring problem

  // Initialize button for mode cycling
  // Button connects to GND, uses internal pull-up resistor
  // Pressing button pulls pin LOW, triggering FALLING edge interrupt
  // DISABLED - power sag causing spurious triggers
  // pinMode(BUTTON_PIN, INPUT_PULLUP);
  // attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), onButtonISR, FALLING);
  Serial.println("Button DISABLED - use web interface for mode switching");

  // Initialize WiFi and web server
  // This enables remote control via web interface
  setupWiFi();
  setupWebServer();
  
  // Initialize OTA (Over-The-Air) update support
  // This allows uploading new firmware wirelessly without USB cable
  setupArduinoOTA();
  // After this, device supports:
  // 1. Arduino IDE: Tools -> Upload Using Network (select device from list)
  // 2. Web browser: http://<device-ip>/update (upload .bin file)
  
  // After this, device is accessible via web browser at the IP address shown

  // Initialize per-band history buffers to zero
  // This ensures we start with clean state (no garbage from memory)
  // History will fill up as audio is processed
  for (int b = 0; b < NUM_BANDS; ++b) {
    // Clear the history ring buffer for this band
    for (int i = 0; i < HISTORY_LEN; ++i) {
      bandHistory[b][i] = 0.0f;  // Set each history slot to zero
    }
    histIndex[b] = 0;   // Reset write pointer to start of buffer
    histCount[b] = 0;   // Reset count (no valid samples yet)
  }
  // After this, all bands start with empty history (will use fallback normalization)

  // Initialize random number generator for random color organ mode
  randomSeed(analogRead(0));  // Use unconnected analog pin for seed
  
  // Initialize random color organ pixel map (all unused initially)
  for (int i = 0; i < MAX_PIXELS; ++i) {
    randomColorOrganPixelMap[i] = -1;  // -1 means unused
  }
  
  // Load saved mode from EEPROM (already loaded in loadSettings())
  // If a mode was saved, activate it directly without red feedback delay
  // Otherwise start in OFF mode
  if (currentMode == MODE_OFF) {
    // No saved mode or saved mode was OFF - start normally
    pixels->clear();
    pixels->show();
  } else {
    // Restore saved mode (activate directly without red feedback on startup)
    Serial.print("Restoring saved mode: ");
    Serial.println(currentMode);
    activateModeDirect(currentMode);
  }

  Serial.println("Ready. Access web interface at http://");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.print(WiFi.localIP().toString());
  } else {
    Serial.print("(WiFi not connected)");
  }
  Serial.println();
  // Print ready message - system is now initialized and waiting for commands
}

// ============================================================================
// MAIN LOOP
// ============================================================================

void loop() {
  // ============================================================================
  // ARDUINO MAIN LOOP - Runs continuously
  // ============================================================================
  // This function handles web server requests and runs the appropriate mode handler
  // Mode switching is handled with visual feedback (1 second red display)
  
  // Handle web server requests (non-blocking)
  // This checks for incoming HTTP requests and processes them
  server.handleClient();
  
  // Handle OTA (Over-The-Air) update requests (non-blocking)
  // This checks for incoming OTA uploads from Arduino IDE or web browser
  // Must be called frequently in loop() to process OTA packets
  ArduinoOTA.handle();
  
  // Yield to WiFi/OTA every loop (prevents timeout during heavy audio/LED updates)
  yield();  // Arduino yield
  vTaskDelay(1 / portTICK_PERIOD_MS);  // FreeRTOS yield (safer for C3)
  
  // Note: mDNS runs automatically after MDNS.begin() - no update() call needed
  
  // Check WiFi connection status periodically
  checkWiFiConnection();
  
  // Check for button press (mode cycling)
  // Button ISR sets flag, we process it here in main loop
  if (g_buttonPressed) {
    g_buttonPressed = false;  // Clear flag
    
    // If we're in mapping mode, exit mapping mode gracefully
    if (isMappingMode) {
      // Turn off all LEDs
      pixels->clear();
      pixels->show();
      stopMappingFlash();
      
      // Exit mapping mode
      isMappingMode = false;
      mappingCurrentIndex = -1;
      mappingTotalCount = 0;
      
      // Restore previous mode
      if (previousMode != MODE_OFF) {
        switchMode(previousMode);
      } else {
        currentMode = MODE_OFF;
        pixels->clear();
        pixels->show();
      }
      
      Serial.println("Mapping mode stopped via button press");
      return;  // Exit early, don't process normal mode cycling
    }
    
    // Cycle to next mode
    Mode nextMode;
    switch (currentMode) {
      case MODE_OFF:
        nextMode = MODE_COLOR_ORGAN;
        break;
      case MODE_COLOR_ORGAN:
        nextMode = MODE_CYCLER;
        break;
      case MODE_CYCLER:
        nextMode = MODE_PIXEL_CHASE;
        break;
      case MODE_PIXEL_CHASE:
        nextMode = MODE_SINGLE_COLOR;
        break;
      case MODE_SINGLE_COLOR:
        nextMode = MODE_RANDOM_COLOR_ORGAN;
        break;
      case MODE_RANDOM_COLOR_ORGAN:
        nextMode = MODE_OFF;  // Wrap around
        break;
      default:
        nextMode = MODE_OFF;  // Safety fallback
        break;
    }
    
    // Switch to next mode (will show red feedback)
    switchMode(nextMode);
    Serial.print("Button pressed: cycling to mode ");
    Serial.println(nextMode);
  }
  
  // If we're in mapping mode, run flashing pattern and skip other modes
  if (isMappingMode) {
    updateMappingFlash();
    delay(5);  // allow WiFi/OTA to run
    return;
  }
  
  // Check if mode switch red feedback period has elapsed
  // If a mode switch was requested, wait 1 second with red LEDs before activating
  checkModeSwitch();
  
  // If we're in mode switching state, show red LEDs and wait
  // Don't run any mode handlers until switch is complete
  if (modeSwitching) {
    // Keep showing red LEDs (already set in switchMode())
    // Just wait for the timer to complete
    delay(10);  // Small delay to prevent tight loop
    return;
  }
  
  // Run the appropriate mode handler based on current mode
  // Each mode has its own processing loop
  switch (currentMode) {
    case MODE_OFF:
      // Off mode: all LEDs off, minimal processing
      modeOff();
      delay(100);  // Small delay to prevent tight loop
      break;
      
    case MODE_COLOR_ORGAN:
      // Color organ mode: audio-reactive visualization
      // This runs the full audio processing pipeline
      modeColorOrgan();
      // Timing is automatic: i2s_read() in captureAudioFrame() blocks until
      // new audio data is available, so this runs at the audio sample rate
      // (~62 frames per second for 256 samples @ 16 kHz)
      break;
      
    case MODE_CYCLER:
      // Cycler mode: color chasing effect
      // This creates a smooth rainbow wave across the LEDs
      modeCycler();
      // Timing is controlled by delay() in modeCycler()
      break;
      
    case MODE_PIXEL_CHASE:
      // Pixel chase mode: cycles through LEDs one at a time
      modePixelChase();
      // Timing is controlled by delay() in modePixelChase()
      break;
      
    case MODE_SINGLE_COLOR:
      // Single color mode: solid color across all LEDs
      // LEDs are updated when color/brightness changes, so minimal processing needed
      // Just ensure LEDs stay updated (in case of any issues)
      modeSingleColor();
      delay(100);  // Small delay to prevent tight loop
      break;
      
    case MODE_RANDOM_COLOR_ORGAN:
      // Random color organ mode: audio-reactive visualization with random pixel distribution
      // Uses same audio processing as regular color organ, but maps to randomly assigned pixels
      modeRandomColorOrgan();
      // Timing is automatic: i2s_read() in captureAudioFrame() blocks until
      // new audio data is available, so this runs at the audio sample rate
      break;
      
    // Future modes can be added here:
    // case MODE_COLOR_WHEEL:
    //   modeColorWheel();
    //   break;
    // case MODE_PASTEL_RAINBOW:
    //   modePastelRainbow();
    //   break;
  }
}

