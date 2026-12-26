// LA32 TVF pitch-tracking check (2026-12-21): fixed cutoff byte, different pitches.
// The user reported the filter "feels fake: the cutoff depends on the pitch".
// Measured: harmonic ratios Hk/H1 and the fundamental amplitude are identical
// across pitches (125/250/500 Hz to 3 decimals at cutoff C0h) - the TVF is
// memoryless phase-domain waveshaping in the chip (computeVoiceSynth), so the
// waveform shape per period is pitch-invariant and the cutoff in Hz is
// strictly proportional to f0. Faithful hardware behaviour, not a platform bug.
// (At 1000 Hz / 32 samples per period, phase quantisation slightly perturbs
// the ratios.) Also note the fundamental level at cutoff 40h collapses to
// ~1/300 of the C0h level: the cutoff byte scales the amplitude too.
//
//   cd test/la32 && ./build_probe_tvfilter.sh && ./probe_tvfilter
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <vector>
#include <string.h>
#include "la32.h"
using namespace la32Lib;
static void writeWord(LA32& la32, unsigned file, unsigned slot, uint16_t word) {
  uint32_t offset = file * 0x40 + slot * 2;
  la32.write(offset, uint8_t(word & 0xff));
  la32.write(offset + 1, uint8_t(word >> 8));
}
static void setupGroups(LA32& la32) {
  for (unsigned group = 0; group < 4; group++) {
    writeWord(la32, 5, group * 8 + 0, 0x8000);
    writeWord(la32, 5, group * 8 + 1, 0x8000);
    writeWord(la32, 5, group * 8 + 2, 0xfffc);
    writeWord(la32, 5, group * 8 + 5, 0x4000);
    writeWord(la32, 5, group * 8 + 6, 0x4000);
    writeWord(la32, 5, group * 8 + 7, 0x7ffe);
  }
}
static double harmMag(const std::vector<int32_t>& x, double f0, int k) {
  double re = 0, im = 0, f = f0 * k;
  for (size_t i = 0; i < x.size(); i++) {
    double a = 2 * M_PI * f * i / 32000.0;
    re += x[i] * cos(a); im -= x[i] * sin(a);
  }
  return sqrt(re * re + im * im) * 2.0 / x.size();
}
int main() {
  const uint16_t pitches[4] = {0x8000, 0x9000, 0xA000, 0xB000};
  const double freqs[4] = {125.0, 250.0, 500.0, 1000.0};
  const uint8_t cutoffs[3] = {0x40, 0x80, 0xc0};
  for (int ci = 0; ci < 3; ci++) {
    printf("cutoff=%02Xh\n", cutoffs[ci]);
    printf("  pitch     H1amp   H3/H1   H5/H1   H7/H1   H9/H1\n");
    for (int pi = 0; pi < 4; pi++) {
      LA32 la32; setupGroups(la32);
      uint16_t r4 = uint16_t(7); // pan7, pair0, square
      writeWord(la32, 1, 0, uint16_t((cutoffs[ci] << 8) | 0));
      writeWord(la32, 4, 0, r4);
      writeWord(la32, 3, 0, 0xf000);
      writeWord(la32, 0, 0, 0x0000);          // ramp A 0 (no offset)
      writeWord(la32, 2, 0, uint16_t(0xd0 << 8 | 0x7f)); // ramp B fast to D0
      writeWord(la32, 3, 0, pitches[pi]);
      std::vector<int32_t> L;
      for (int i = 0; i < 2000; i++) la32.renderSample();
      for (int i = 0; i < 8192; i++) { auto o = la32.renderSample(); L.push_back(o[0]); }
      double h1 = harmMag(L, freqs[pi], 1);
      printf("  %6.0fHz %7.1f  %6.3f  %6.3f  %6.3f  %6.3f\n", freqs[pi], h1,
             harmMag(L, freqs[pi], 3) / h1, harmMag(L, freqs[pi], 5) / h1,
             harmMag(L, freqs[pi], 7) / h1, harmMag(L, freqs[pi], 9) / h1);
    }
  }
  // resonance check at fixed cutoff 0x80, res 16
  printf("cutoff=80h res=16\n  pitch     H1amp   H3/H1   H5/H1   H7/H1   H9/H1\n");
  for (int pi = 0; pi < 4; pi++) {
    LA32 la32; setupGroups(la32);
    writeWord(la32, 1, 0, uint16_t(0x80 << 8));
    writeWord(la32, 4, 0, uint16_t((16 << 8) | 7));
    writeWord(la32, 3, 0, 0xf000);
    writeWord(la32, 0, 0, 0x0000);
    writeWord(la32, 2, 0, uint16_t(0xd0 << 8 | 0x7f));
    writeWord(la32, 3, 0, pitches[pi]);
    std::vector<int32_t> L;
    for (int i = 0; i < 2000; i++) la32.renderSample();
    for (int i = 0; i < 8192; i++) { auto o = la32.renderSample(); L.push_back(o[0]); }
    double h1 = harmMag(L, freqs[pi], 1);
    printf("  %6.0fHz %7.1f  %6.3f  %6.3f  %6.3f  %6.3f\n", freqs[pi], h1,
           harmMag(L, freqs[pi], 3) / h1, harmMag(L, freqs[pi], 5) / h1,
           harmMag(L, freqs[pi], 7) / h1, harmMag(L, freqs[pi], 9) / h1);
  }
  return 0;
}
