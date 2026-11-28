// host_sim.cpp - run the firmware's audio pipeline over a real recording.
//
// Reads 16-bit little-endian mono PCM at 16 kHz on stdin (ffmpeg -ac 1 -ar 16000
// -f s16le) and writes one CSV line per 256-sample frame: the band energies,
// the four levels the LEDs would get, the gate flags and the band edges - using
// exactly the headers the device runs (dsp.h, bandtune.h), so what you see here
// is what the strip would do with this signal at the microphone.
//
// Build:  g++ -std=c++17 -O2 -I. -isystem ~/Arduino/libraries/arduinoFFT/src
//             tools/host_sim.cpp ~/Arduino/libraries/arduinoFFT/src/arduinoFFT.cpp -o build/host_sim
// Usage:  build/host_sim [--fixed] [--gain g] < song16k.pcm > frames.csv
//   --fixed   use the original fixed bands instead of the self-tuning ones
//   --gain g  scale the samples (the mic's -26 dBFS sensitivity etc.)
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "config.h"
#include "dsp.h"
#include "bandtune.h"
#include "arduinoFFT.h"

int main(int argc, char **argv) {
  bool fixedBands = false;
  float gain = 1.0f;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "--fixed")) fixedBands = true;
    else if (!strcmp(argv[i], "--gain") && i + 1 < argc) gain = (float)atof(argv[++i]);
  }
  static float re[dsp::N_SAMPLES], im[dsp::N_SAMPLES];
  static int32_t raw[dsp::N_SAMPLES];
  static int16_t pcm[dsp::N_SAMPLES];
  ArduinoFFT<float> fft(re, im, dsp::N_SAMPLES, (float)dsp::SAMPLE_RATE);
  static dsp::Tables tables;
  dsp::DcBlocker dc;
  static dsp::BandState bands;
  static bandtune::State tune;
  dsp::initTables(tables);
  bands.reset();
  tune.reset();

  printf("frame,t_s,e0,e1,e2,e3,out0,out1,out2,out3,g0,g1,g2,g3,edge0,edge1,edge2,edge3,edge4,signal\n");
  long frame = 0;
  while (fread(pcm, sizeof(int16_t), dsp::N_SAMPLES, stdin) == (size_t)dsp::N_SAMPLES) {
    for (int i = 0; i < dsp::N_SAMPLES; ++i) {
      float v = (float)pcm[i] / 32768.0f * gain;
      if (v > 0.999f) v = 0.999f;
      if (v < -0.999f) v = -0.999f;
      int32_t s24 = (int32_t)(v * 8388607.0f);
      raw[i] = (int32_t)((uint32_t)s24 << 8);     // left-justified 24-bit, as the I2S mic delivers
    }
    dsp::prepareFrame(raw, dsp::N_SAMPLES, dc, tables, re, im);
    fft.compute(FFTDirection::Forward);
    dsp::magnitudes(re, im);
    float energy[dsp::NUM_BANDS], floorE[dsp::NUM_BANDS], out[dsp::NUM_BANDS];
    bool signal = false;
    if (fixedBands) {
      dsp::bandEnergies(re, tables, energy);
      dsp::updateBandLevels(bands, energy, nullptr, 16);
    } else {
      signal = bandtune::update(tune, re, 16);
      bandtune::bandEnergies(tune, re, energy, floorE);
      dsp::updateBandLevels(bands, energy, floorE, 16);
    }
    dsp::applyAutoGain(bands, out, 16);
    printf("%ld,%.3f,%.5g,%.5g,%.5g,%.5g,%.3f,%.3f,%.3f,%.3f,%d,%d,%d,%d,%.1f,%.1f,%.1f,%.1f,%.1f,%d\n",
           frame, (double)frame * dsp::N_SAMPLES / dsp::SAMPLE_RATE,
           energy[0], energy[1], energy[2], energy[3], out[0], out[1], out[2], out[3],
           bands.gated[0], bands.gated[1], bands.gated[2], bands.gated[3],
           bandtune::edgeHz(tune.edge[0]), bandtune::edgeHz(tune.edge[1]), bandtune::edgeHz(tune.edge[2]),
           bandtune::edgeHz(tune.edge[3]), bandtune::edgeHz(tune.edge[4]), signal ? 1 : 0);
    ++frame;
  }
  return 0;
}
