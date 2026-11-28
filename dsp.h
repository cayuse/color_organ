// dsp.h - audio analysis for the color organ. Pure C++ / host-testable.
//
// Pipeline per 256-sample frame:
//   raw I2S words -> float -> DC block -> Hann window -> [FFT, done by caller]
//   -> triangular band energies -> per-band statistical auto-EQ (normal CDF)
//   -> max(surprise, sustain) -> attack/release (ms-based) -> global auto-gain -> 4 levels in 0..1
//
// Long-run rules applied here:
//   * No state can stay NaN/Inf: every stage that feeds back into itself is
//     checked and re-seeded, so one bad frame can never latch the display.
//   * Tables are computed once (the C3 has no FPU; every cosf() is software).
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

namespace dsp {

constexpr int   N_SAMPLES    = 256;      // must be a power of two
constexpr int   N_BINS       = N_SAMPLES / 2;
constexpr int   SAMPLE_RATE  = 16000;
constexpr int   NUM_BANDS    = 4;
constexpr int   HISTORY_LEN  = 128;      // slots of HIST_STEP_MS: a 2 s window at any frame rate
constexpr int   HIST_STEP_MS = 16;
constexpr int   MIN_HISTORY  = 16;
constexpr uint32_t DT_MAX_MS = 200;      // longest frame interval ever applied
constexpr float LOG_SCALE    = 5.0f;
constexpr float CDF_GAMMA    = 0.8f;
// "Sustained silence" gate. Without a noise floor (fixed bands): the band's mean
// log energy is under GATE_MARGIN and barely varies. With one (self-tuning
// bands): the band's mean energy is under GATE_RATIO x its noise floor - a ratio,
// because treble reaches the mic at a tiny fraction of the bass energy and an
// absolute threshold would mute it for good.
constexpr float GATE_MARGIN  = 0.01f;
constexpr float GATE_SIGMA   = 0.01f;
constexpr float GATE_RATIO   = 1.5f;
constexpr float GATE_ABS     = 1e-4f;    // and always when there is essentially nothing
// Envelope, in milliseconds (the caller passes the frame interval, so this is
// the same at 34 and at 62 frames/s). Attack is effectively instant; release
// is a musical decay rather than a flicker.
constexpr float ATTACK_MS    = 12.0f;
constexpr float RELEASE_MS   = 250.0f;
// Sustain: a held note keeps glowing at its level between the band's noise
// floor and a slow peak (which forgets in PEAK_TAU_MS), scaled so an attack
// (the CDF "surprise" term, up to 1.0) still pops above it.
constexpr float PEAK_TAU_MS  = 8000.0f;
constexpr float SUSTAIN_WEIGHT = 0.55f;
constexpr float TARGET_MEAN_LEVEL = 0.30f;
constexpr float EMA_TAU_MS   = 800.0f;    // auto-gain follows the mean level this fast
constexpr float EMA_INITIAL  = 0.05f;
// The auto-gain only ever boosts a sparse picture a little; it must never
// squash the levels, or an attack (target 1.0) above the sustain glow could
// not reach full brightness.
constexpr float GAIN_MIN     = 1.0f;
constexpr float GAIN_MAX     = 2.0f;
constexpr float GAIN_EPSILON = 1e-4f;
constexpr float DC_POLE      = 0.995f;

constexpr float BAND_CENTER[NUM_BANDS] = { 80.0f, 300.0f, 1000.0f, 3500.0f };
constexpr float BAND_WIDTH[NUM_BANDS]  = { 120.0f, 120.0f, 1500.0f, 2500.0f };

static inline bool finite_f(float x) { return __builtin_isfinite(x); }

static inline float clamp01(float x) {
  // Written so that NaN falls through to 0 (NaN fails every comparison).
  if (!(x > 0.0f)) return 0.0f;
  if (x > 1.0f) return 1.0f;
  return x;
}

static inline float bandWeight(int b, float freq) {
  float d = fabsf(freq - BAND_CENTER[b]);
  float w = BAND_WIDTH[b];
  return (d >= w) ? 0.0f : 1.0f - d / w;
}

static inline float normalCDF(float z) {
  return 0.5f * (1.0f + erff(z * 0.70710678f));
}

// ---------------------------------------------------------------- lookup tables
struct Tables {
  float hann[N_SAMPLES];
  float weight[NUM_BANDS][N_BINS];   // weight[b][0] (DC) is always 0
  float weightSum[NUM_BANDS];
};

static inline void initTables(Tables &t) {
  for (int i = 0; i < N_SAMPLES; ++i) {
    t.hann[i] = 0.5f * (1.0f - cosf(2.0f * 3.14159265358979f * (float)i / (float)(N_SAMPLES - 1)));
  }
  for (int b = 0; b < NUM_BANDS; ++b) {
    t.weightSum[b] = 0.0f;
    t.weight[b][0] = 0.0f;
    for (int k = 1; k < N_BINS; ++k) {
      float freq = (float)k * (float)SAMPLE_RATE / (float)N_SAMPLES;
      float w = bandWeight(b, freq);
      t.weight[b][k] = w;
      t.weightSum[b] += w;
    }
  }
}

// ---------------------------------------------------------------- DC blocker
struct DcBlocker {
  float prevX = 0.0f;
  float prevY = 0.0f;
  inline float step(float x) {
    float y = x - prevX + DC_POLE * prevY;
    if (!finite_f(y)) { y = 0.0f; x = 0.0f; }   // self-heal
    prevX = x;
    prevY = y;
    return y;
  }
  void reset() { prevX = 0.0f; prevY = 0.0f; }
};

// Convert raw 32-bit I2S words (24-bit sample left-justified) into a windowed
// frame ready for the FFT. Samples beyond samplesRead are treated as silence.
// T is the FFT's sample type (float in the firmware).
template <typename T>
static inline void prepareFrame(const int32_t *raw, int samplesRead, DcBlocker &dc,
                                const Tables &t, T *outReal, T *outImag) {
  if (samplesRead < 0) samplesRead = 0;
  if (samplesRead > N_SAMPLES) samplesRead = N_SAMPLES;
  for (int i = 0; i < N_SAMPLES; ++i) {
    float x = 0.0f;
    if (i < samplesRead) {
      // Arithmetic shift keeps the sign; /2^23 maps to roughly -1..+1.
      x = (float)(raw[i] >> 8) * (1.0f / 8388608.0f);
    }
    x = dc.step(x);
    outReal[i] = (T)(x * t.hann[i]);
    outImag[i] = (T)0;
  }
}

// Turn the FFT's complex output into magnitudes, in place in re[]. Only the
// bins the bands use (1..N_BINS-1) are computed, in single precision; the
// library's own complexToMagnitude() does all 256 bins with a double sqrt().
template <typename T>
static inline void magnitudes(T *re, const T *im) {
  re[0] = (T)0;
  for (int k = 1; k < N_BINS; ++k) {
    float a = (float)re[k], b = (float)im[k];
    re[k] = (T)sqrtf(a * a + b * b);
  }
}

// mag[] holds FFT magnitudes for bins 0..N_BINS-1.
template <typename T>
static inline void bandEnergies(const T *mag, const Tables &t, float energy[NUM_BANDS]) {
  for (int b = 0; b < NUM_BANDS; ++b) {
    float acc = 0.0f;
    const float *w = t.weight[b];
    for (int k = 1; k < N_BINS; ++k) {
      if (w[k] > 0.0f) acc += (float)mag[k] * w[k];
    }
    float e = (t.weightSum[b] > 0.0f) ? acc / t.weightSum[b] : 0.0f;
    energy[b] = (finite_f(e) && e > 0.0f) ? e : 0.0f;
  }
}

// ---------------------------------------------------------------- analyzer state
struct BandState {
  float    level[NUM_BANDS];
  float    history[NUM_BANDS][HISTORY_LEN];
  uint16_t histIndex[NUM_BANDS];
  uint16_t histCount[NUM_BANDS];
  float    levelMeanEMA;
  // Diagnostics only (reported by /status, never read by the analyser):
  float    lastVal[NUM_BANDS];   // log energy of the most recent frame
  float    lastOut[NUM_BANDS];   // what the renderer was given (after auto-gain)
  float    lastFloor[NUM_BANDS]; // log energy the gate compared the band's mean against
  float    peak[NUM_BANDS];      // slow peak of the log energy (sustain reference)
  uint32_t histAccMs;            // time not yet turned into history slots
  bool     gated[NUM_BANDS];     // the "sustained silence" rule zeroed this band

  void reset() {
    memset(history, 0, sizeof(history));
    for (int b = 0; b < NUM_BANDS; ++b) {
      level[b] = 0.0f;
      histIndex[b] = 0;
      histCount[b] = 0;
      lastVal[b] = 0.0f;
      lastOut[b] = 0.0f;
      lastFloor[b] = 0.0f;
      peak[b] = 0.0f;
      gated[b] = false;
    }
    histAccMs = 0;
    levelMeanEMA = EMA_INITIAL;
  }
};

// Mean and standard deviation of one band's history (the statistics the
// auto-EQ normalises against). sigma is never zero. b is range-checked.
static inline void bandStats(const BandState &s, int b, float &mean, float &sigma) {
  mean = 0.0f;
  sigma = 0.001f;
  if (b < 0 || b >= NUM_BANDS) return;
  int n = s.histCount[b];
  if (n < 1) return;
  if (n > HISTORY_LEN) n = HISTORY_LEN;
  float variance = 0.0f;
  for (int i = 0; i < n; ++i) mean += s.history[b][i];
  mean /= (float)n;
  for (int i = 0; i < n; ++i) {
    float d = s.history[b][i] - mean;
    variance += d * d;
  }
  variance /= (float)n;
  sigma = sqrtf(variance + 1e-6f);                  // >= 0.001, never zero
  if (!finite_f(mean)) mean = 0.0f;
  if (!finite_f(sigma) || sigma < 0.001f) sigma = 0.001f;
}

static inline uint32_t clampDt(uint32_t dtMs) {
  if (dtMs < 1) return 1;
  if (dtMs > DT_MAX_MS) return DT_MAX_MS;
  return dtMs;
}

// One-pole smoothing coefficient for a step of dt toward a time constant tau.
static inline float stepAlpha(float dtMs, float tauMs) {
  float a = dtMs / tauMs;
  if (!(a >= 0.0f)) return 0.0f;    // also NaN
  return (a > 1.0f) ? 1.0f : a;
}

// floorEnergy (optional) is each band's noise-floor energy in the same units as
// energy[]; the silence gate and the sustain term are then relative to it.
// dtMs is the time since the previous frame.
static inline void updateBandLevels(BandState &s, const float energy[NUM_BANDS],
                                    const float *floorEnergy = nullptr, uint32_t dtMs = 16) {
  dtMs = clampDt(dtMs);
  const float dt = (float)dtMs;
  // History is sampled on a fixed HIST_STEP_MS grid so it spans the same 2 s
  // whatever the frame rate: a slow frame writes the value into more slots.
  uint32_t acc = s.histAccMs + dtMs;
  if (acc > 4u * (uint32_t)HIST_STEP_MS * 64u) acc = (uint32_t)HIST_STEP_MS;   // self-heal
  int pushes = (int)(acc / (uint32_t)HIST_STEP_MS);
  if (pushes > 16) pushes = 16;
  s.histAccMs = acc - (uint32_t)pushes * (uint32_t)HIST_STEP_MS;
  const float aAttack = stepAlpha(dt, ATTACK_MS);
  const float aRelease = stepAlpha(dt, RELEASE_MS);
  const float aPeak = stepAlpha(dt, PEAK_TAU_MS);

  for (int b = 0; b < NUM_BANDS; ++b) {
    float val = log1pf(LOG_SCALE * energy[b]);
    if (!finite_f(val) || val < 0.0f) val = 0.0f;
    float floorVal = 0.0f;
    if (floorEnergy) {
      floorVal = log1pf(LOG_SCALE * GATE_RATIO * floorEnergy[b]);
      if (!finite_f(floorVal) || floorVal < 0.0f) floorVal = 0.0f;
    }
    s.lastFloor[b] = floorVal;

    for (int p = 0; p < pushes; ++p) {
      uint16_t idx = s.histIndex[b];
      if (idx >= HISTORY_LEN) idx = 0;             // defensive: never index out of range
      s.history[b][idx] = val;
      s.histIndex[b] = (uint16_t)((idx + 1) % HISTORY_LEN);
      if (s.histCount[b] < HISTORY_LEN) s.histCount[b]++;
    }

    const int n = s.histCount[b];
    float mean, sigma;
    bandStats(s, b, mean, sigma);

    // Slow peak: jumps up with the signal, forgets toward the floor.
    float pk = s.peak[b];
    if (!finite_f(pk) || pk < 0.0f) pk = val;      // self-heal
    pk += aPeak * (floorVal - pk);
    if (val > pk) pk = val;
    s.peak[b] = pk;

    float target;
    s.lastVal[b] = val;
    s.gated[b] = false;
    if (n < MIN_HISTORY) {
      target = clamp01(val * 2.0f);
    } else if (floorEnergy ? (mean < GATE_ABS || mean < floorVal)
                           : (sigma < GATE_SIGMA && mean < GATE_MARGIN)) {
      target = 0.0f;                                // sustained silence
      s.gated[b] = true;
    } else {
      float z = (val - mean) / sigma;
      float t = clamp01((normalCDF(z) - 0.5f) * 2.0f);
      float surprise = powf(t, CDF_GAMMA);
      float span = pk - floorVal;
      float sustain = (span > 1e-6f) ? clamp01((val - floorVal) / span) * SUSTAIN_WEIGHT : 0.0f;
      target = (surprise > sustain) ? surprise : sustain;
    }

    float cur = s.level[b];
    float alpha = (target > cur) ? aAttack : aRelease;
    cur = (1.0f - alpha) * cur + alpha * target;
    s.level[b] = clamp01(cur);                      // clamp01 also scrubs NaN
  }
}

static inline void applyAutoGain(BandState &s, float scaled[NUM_BANDS], uint32_t dtMs = 16) {
  float avg = 0.0f;
  for (int b = 0; b < NUM_BANDS; ++b) avg += s.level[b];
  avg /= (float)NUM_BANDS;

  const float a = stepAlpha((float)clampDt(dtMs), EMA_TAU_MS);
  float ema = (1.0f - a) * s.levelMeanEMA + a * avg;
  if (!finite_f(ema) || ema < 0.0f) ema = EMA_INITIAL;
  s.levelMeanEMA = ema;

  float gain = TARGET_MEAN_LEVEL / (ema + GAIN_EPSILON);
  if (!(gain >= GAIN_MIN)) gain = GAIN_MIN;         // also catches NaN
  if (gain > GAIN_MAX) gain = GAIN_MAX;

  for (int b = 0; b < NUM_BANDS; ++b) {
    scaled[b] = clamp01(s.level[b] * gain);
    s.lastOut[b] = scaled[b];
  }
}

}  // namespace dsp
