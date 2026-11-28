// bandtune.h - self-tuning band edges for the color organ. Pure C++ / host-testable.
//
// Instead of four fixed frequency ranges, the four bands are the four quarters
// of the music's energy: a rolling (~30 s) average of the spectrum is kept, the
// microphone's noise floor is masked out, and the band edges are placed where
// the cumulative (frequency-tilted) energy crosses 2%, 25%, 50%, 75% and 98%.
// Whatever the music does, each band then gets about the same share of it,
// which is what keeps all four colours busy.
//
// Rules this file keeps:
//   * every edge stays inside [LOW_EDGE, HIGH_EDGE] in strict ascending order
//     with at least MIN_WIDTH bins between neighbours - whatever the input;
//     the bottom edge is pinned at LOW_EDGE (62.5 Hz);
//   * edges only move slowly (EDGE_TAU_MS) and only while there is signal, so
//     colours never visibly reshuffle mid-song and silence freezes them;
//   * all time constants are in milliseconds and the caller passes the frame
//     interval, so behaviour does not depend on the frame rate (34..62 fps
//     depending on pixel count); the interval is clamped to DT_MAX_MS so a
//     stall or a millis() wrap can never apply a huge step;
//   * no state can stay NaN/Inf: everything that feeds back is checked and
//     re-seeded; a corrupted state heals within a few frames;
//   * no heap, no stack arrays: the loop task has 8 KB; everything is in the
//     State (a global) or recomputed in a second pass.
//
// Noise floor: a running minimum of raw frames sits far below the average of
// random noise (the minimum of ~1000 Rayleigh samples is ~1/25 of the mean), so
// hiss would still look like signal. The minimum is therefore taken of a
// half-second smoothed spectrum, whose minimum stays close to the noise mean,
// and a bin only counts when its long-term average clears NOISE_FACTOR x floor.
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>
#include "dsp.h"

namespace bandtune {

constexpr int      N_EDGES          = dsp::NUM_BANDS + 1;
constexpr float    LOW_EDGE         = 1.0f;                 // bin 1 = 62.5 Hz; bin 0 (DC) is never used
constexpr float    HIGH_EDGE        = (float)dsp::N_BINS;   // 128 = 8 kHz (exclusive)
constexpr float    MIN_WIDTH        = 2.0f;                 // bins (125 Hz) - a band can never vanish
constexpr uint32_t DT_MAX_MS        = 200;                  // longest frame interval ever applied
constexpr float    SPEC_TAU_MS      = 30000.0f;             // rolling spectrum window
constexpr float    FAST_TAU_MS      = 500.0f;               // smoothing before the floor's minimum
constexpr float    FLOOR_DOUBLE_MS  = 300000.0f;            // noise floor creeps up: doubles in this time
                                                            // (slow: a steady loud passage must not become "noise"
                                                            // before the next quiet moment re-seeds the floor)
constexpr float    EDGE_TAU_MS      = 4000.0f;              // edges ease toward their target
constexpr uint32_t SOLVE_EVERY_MS   = 250;                  // between edge re-solves
constexpr uint32_t WARMUP_MS        = 5000;                 // signal time before the average is trusted
constexpr float    NOISE_FACTOR     = 2.0f;                 // a bin counts if its average > this x floor
constexpr float    SIGNAL_RATIO     = 2.0f;                 // frame counts as signal if its energy is
                                                            // this many times the noise floor's
constexpr float    TILT             = 0.5f;                 // energy is weighted by bin^TILT before
                                                            // the quantiles (music is bass-heavy)
// The bottom edge is pinned at LOW_EDGE: bass is the one thing an organ must
// never lose, and a quantile would climb above the kick when brass dominates.
// The four edges above it are placed at these shares of the (masked, tilted)
// energy above the bottom edge.
constexpr float    QUANTILE[N_EDGES] = { 0.0f, 0.25f, 0.50f, 0.75f, 0.98f };
// Where the edges start (and sit until the average is trusted): about
// 62 / 190 / 440 / 1200 / 4000 Hz, i.e. kick, bass+low vocals, vocals+snare, air.
constexpr float    DEFAULT_EDGE[N_EDGES] = { 1.0f, 3.0f, 7.0f, 19.0f, 64.0f };

static_assert(MIN_WIDTH * (float)dsp::NUM_BANDS < HIGH_EDGE - LOW_EDGE, "bands cannot fit");

struct State {
  float    spec[dsp::N_BINS];    // rolling average magnitude per bin
  float    fast[dsp::N_BINS];    // half-second average, feeds the floor
  float    floor[dsp::N_BINS];   // running minimum of fast[] (mic noise)
  float    tilt[dsp::N_BINS];    // bin^TILT, computed once
  float    edge[N_EDGES];        // current edges, in (fractional) bins
  uint32_t signalMs;             // ms of signal heard so far (saturates)
  uint32_t sinceSolveMs;
  bool     floorSeeded;

  void reset() {
    for (int k = 0; k < dsp::N_BINS; ++k) {
      spec[k] = 0.0f;
      fast[k] = 0.0f;
      floor[k] = 0.0f;
      tilt[k] = (k > 0) ? powf((float)k, TILT) : 0.0f;
    }
    for (int i = 0; i < N_EDGES; ++i) edge[i] = DEFAULT_EDGE[i];
    signalMs = 0;
    sinceSolveMs = 0;
    floorSeeded = false;
  }
};

// Force an edge set into its legal shape: finite, inside [LOW_EDGE, HIGH_EDGE],
// strictly ascending with at least MIN_WIDTH between neighbours. Any input.
static inline void enforceEdges(float e[N_EDGES]) {
  for (int i = 0; i < N_EDGES; ++i) {
    if (!dsp::finite_f(e[i])) e[i] = DEFAULT_EDGE[i];
  }
  if (e[0] < LOW_EDGE) e[0] = LOW_EDGE;
  for (int i = 1; i < N_EDGES; ++i) {
    if (e[i] < e[i - 1] + MIN_WIDTH) e[i] = e[i - 1] + MIN_WIDTH;
  }
  if (e[N_EDGES - 1] > HIGH_EDGE) e[N_EDGES - 1] = HIGH_EDGE;
  for (int i = N_EDGES - 2; i >= 0; --i) {
    if (e[i] > e[i + 1] - MIN_WIDTH) e[i] = e[i + 1] - MIN_WIDTH;
  }
  // The backward pass can only push e[0] below LOW_EDGE if the whole span is
  // too small, which the static_assert rules out; clamp anyway.
  if (e[0] < LOW_EDGE) e[0] = LOW_EDGE;
}

static inline bool edgesValid(const float e[N_EDGES]) {
  if (!dsp::finite_f(e[0]) || e[0] < LOW_EDGE) return false;
  for (int i = 1; i < N_EDGES; ++i) {
    if (!dsp::finite_f(e[i]) || e[i] < e[i - 1] + MIN_WIDTH) return false;
  }
  return e[N_EDGES - 1] <= HIGH_EDGE;
}

static inline float edgeHz(float edgeBins) {
  return edgeBins * (float)dsp::SAMPLE_RATE / (float)dsp::N_SAMPLES;
}

static inline float cleanMag(float v) { return (dsp::finite_f(v) && v > 0.0f) ? v : 0.0f; }

// Tilted energy of one bin above the (masked) noise floor: what the quantiles
// are taken over. Zero for bins that are only noise.
static inline float binEnergy(const State &s, int k) {
  float v = s.spec[k] - NOISE_FACTOR * s.floor[k];
  if (!dsp::finite_f(v) || v < 0.0f) v = 0.0f;
  return v * s.tilt[k];
}

// Compute target edges from the current average and floor. Returns false (and
// leaves `target` untouched) if there is no usable energy.
static inline bool solveTargets(const State &s, float target[N_EDGES]) {
  float total = 0.0f;
  for (int k = 1; k < dsp::N_BINS; ++k) total += binEnergy(s, k);
  if (!dsp::finite_f(total) || total <= 1e-12f) return false;

  float t[N_EDGES];
  float cum = 0.0f;
  int k = 1;
  float xk = binEnergy(s, k);
  t[0] = LOW_EDGE;
  for (int i = 1; i < N_EDGES; ++i) {
    const float want = QUANTILE[i] * total;
    // advance until the cumulative energy including bin k reaches `want`
    while (k < dsp::N_BINS && cum + xk < want) {
      cum += xk;
      ++k;
      if (k < dsp::N_BINS) xk = binEnergy(s, k);
    }
    if (k >= dsp::N_BINS) { t[i] = HIGH_EDGE; continue; }
    // bin k covers [k, k+1); interpolate where the crossing happens inside it
    float frac = (xk > 0.0f) ? (want - cum) / xk : 0.0f;
    if (!(frac >= 0.0f)) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    t[i] = (float)k + frac;
  }
  enforceEdges(t);
  for (int i = 0; i < N_EDGES; ++i) target[i] = t[i];
  return true;
}

// One frame. mag[] holds FFT magnitudes for bins 0..N_BINS-1 (bin 0 ignored);
// dtMs is the time since the previous frame. Returns true if the frame
// counted as signal.
template <typename T>
static inline bool update(State &s, const T *mag, uint32_t dtMs) {
  if (dtMs < 1) dtMs = 1;
  if (dtMs > DT_MAX_MS) dtMs = DT_MAX_MS;
  const float dt = (float)dtMs;
  const float aFast = dt / FAST_TAU_MS;                    // <= 0.4
  const float aSpec = dt / SPEC_TAU_MS;
  const float rise = 1.0f + dt * (0.69314718f / FLOOR_DOUBLE_MS);
  float sum = 0.0f, floorSum = 0.0f;

  if (!s.floorSeeded) {
    for (int k = 1; k < dsp::N_BINS; ++k) {
      const float m = cleanMag((float)mag[k]);
      s.fast[k] = m;
      s.floor[k] = m;
    }
    s.floorSeeded = true;
  }
  for (int k = 1; k < dsp::N_BINS; ++k) {
    const float m = cleanMag((float)mag[k]);
    float fa = s.fast[k] + aFast * (m - s.fast[k]);
    if (!dsp::finite_f(fa) || fa < 0.0f) fa = m;           // self-heal
    s.fast[k] = fa;
    // Noise floor: running minimum of the smoothed spectrum that creeps upward
    // so a quieter spell is re-learned.
    float f = s.floor[k] * rise;
    if (!dsp::finite_f(f) || f < 0.0f) f = fa;             // self-heal
    if (fa < f) f = fa;
    s.floor[k] = f;
    floorSum += f;
    sum += m;
  }

  const bool signal = sum > SIGNAL_RATIO * floorSum + 1e-6f;
  if (signal) {
    for (int k = 1; k < dsp::N_BINS; ++k) {
      const float m = cleanMag((float)mag[k]);
      float a = s.spec[k] + aSpec * (m - s.spec[k]);
      if (!dsp::finite_f(a) || a < 0.0f) a = m;            // self-heal
      s.spec[k] = a;
    }
    if (s.signalMs < 0xFFFFFFFFu - DT_MAX_MS) s.signalMs += dtMs;
  }

  // Edges: re-solved every SOLVE_EVERY_MS once the average is trusted, then eased in.
  if (!edgesValid(s.edge)) enforceEdges(s.edge);
  if (s.signalMs >= WARMUP_MS && signal) {
    s.sinceSolveMs += dtMs;
    if (s.sinceSolveMs >= SOLVE_EVERY_MS) {
      float aEdge = (float)s.sinceSolveMs / EDGE_TAU_MS;
      if (!(aEdge >= 0.0f)) aEdge = 0.0f;
      if (aEdge > 1.0f) aEdge = 1.0f;
      s.sinceSolveMs = 0;
      float target[N_EDGES];
      if (solveTargets(s, target)) {
        for (int i = 0; i < N_EDGES; ++i) s.edge[i] += aEdge * (target[i] - s.edge[i]);
        enforceEdges(s.edge);
      }
    }
  } else {
    s.sinceSolveMs = 0;
  }
  return signal;
}

// Band energies from the current edges: the mean magnitude over each band's
// bins, with bins the edges cut through counted fractionally. floorEnergy[]
// gets the same measure of the noise floor (for the silence gate).
template <typename T>
static inline void bandEnergies(const State &s, const T *mag,
                                float energy[dsp::NUM_BANDS], float floorEnergy[dsp::NUM_BANDS]) {
  float e[N_EDGES];
  for (int i = 0; i < N_EDGES; ++i) e[i] = s.edge[i];
  if (!edgesValid(e)) enforceEdges(e);
  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    const float lo = e[b], hi = e[b + 1];
    int kLo = (int)lo, kHi = (int)hi;        // lo >= 1, hi <= 128
    if (kLo < 1) kLo = 1;
    if (kHi > dsp::N_BINS - 1) kHi = dsp::N_BINS - 1;
    float acc = 0.0f, accFloor = 0.0f, wsum = 0.0f;
    for (int k = kLo; k <= kHi; ++k) {
      // overlap of bin k's span [k, k+1) with [lo, hi)
      float a = (float)k, bnd = (float)k + 1.0f;
      if (a < lo) a = lo;
      if (bnd > hi) bnd = hi;
      const float w = bnd - a;
      if (!(w > 0.0f)) continue;
      acc += cleanMag((float)mag[k]) * w;
      accFloor += cleanMag(s.floor[k]) * w;
      wsum += w;
    }
    float en = (wsum > 0.0f) ? acc / wsum : 0.0f;
    float fl = (wsum > 0.0f) ? accFloor / wsum : 0.0f;
    energy[b] = cleanMag(en);
    floorEnergy[b] = cleanMag(fl);
  }
}

}  // namespace bandtune
