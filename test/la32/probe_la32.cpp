// LA32 (Roland MT-32 family partial synthesizer, Fujitsu MB87136A):
// measured behaviour of the gearmulator/Nuked-MT32 core ported into
// src/engine/platform/sound/la32/.
//
// Questions this probe answers before any Furnace platform code is written:
//   1. pitch word -> frequency: fit freq(pitchWord) at the chip's 32 kHz
//      frame rate, per octave and per fraction step (1/4096 octave units).
//   2. ramp timing: frames for ramp B to reach its target per rate byte,
//      and what level a held (rate 0) ramp keeps.
//   3. PCM ROM format: output amplitude per 14-bit log level (config bit
//      1C1h[6] set, the MT-32 format), both signs - the inverse of this is
//      the sample encoder a Furnace platform would need; plus what the
//      format bit clear does to a sample.
//   4. synth partial: sawtooth harmonic rolloff vs cutoff byte, square duty
//      vs pulse width byte.
//
//   cd test/la32 && ./build_probe_la32.sh && ./probe_la32
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <vector>
#include <algorithm>
#include "../../src/engine/platform/sound/la32/la32.h"

using namespace la32Lib;
static const double FS = 32000.0;

static void writeWord(LA32& la32, unsigned file, unsigned slot, uint16_t word) {
  uint32_t offset = file * 0x40 + slot * 2;
  la32.write(offset, uint8_t(word & 0xff));
  la32.write(offset + 1, uint8_t(word >> 8));
}

// neutral group modulation, D-550 style (la32_test.cpp setupRingTest): the
// chip smooths state towards target/2, so at equilibrium the state words are
// 4000h/4000h/7FFEh: PW and cutoff offset gains at offset-binary zero
// (modGain(4000h) = 2000h), amplitude at unity (modGain(7FFEh) = 3FFFh).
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

static void silenceAll(LA32& la32) {
  for (unsigned slot = 0; slot < 32; slot++) {
    writeWord(la32, 4, slot, uint16_t(3 << 3)); // pair 3? not used; pan 0
    writeWord(la32, 3, slot, 0xf000);           // octave F = inactive
  }
}

static uint16_t rampWord(uint8_t target, bool down, uint8_t rate) {
  return uint16_t((target << 8) | (down ? 0x80 : 0) | (rate & 0x7f));
}

// synth partial on slot 0, pair 0, pan 7 (hard left in this chip's pan law)
static void startSynth(LA32& la32, uint16_t pitch, bool saw, uint8_t cutoff,
                       uint8_t pw, uint8_t resonance, uint8_t resDecay,
                       uint16_t rampA, uint16_t rampB) {
  writeWord(la32, 1, 0, uint16_t((cutoff << 8) | pw));
  uint16_t r4 = uint16_t((resDecay << 13) | (resonance << 8) |
                         (saw ? 0x40 : 0) | (0 << 3) | 7);
  writeWord(la32, 4, 0, r4);
  writeWord(la32, 3, 0, 0xf000);
  writeWord(la32, 0, 0, rampA);
  writeWord(la32, 2, 0, rampB);
  writeWord(la32, 3, 0, pitch);
}

struct Rendered { std::vector<int32_t> L, R; };
static Rendered renderN(LA32& la32, int n, int skip) {
  Rendered r;
  for (int i = 0; i < skip; i++) la32.renderSample();
  for (int i = 0; i < n; i++) {
    auto o = la32.renderSample();
    r.L.push_back(o[0]); r.R.push_back(o[4]);
  }
  return r;
}

static double measureFreq(const std::vector<int32_t>& x) {
  // rising zero crossings with linear interpolation
  std::vector<double> tc;
  for (size_t i = 1; i < x.size(); i++) {
    if (x[i-1] < 0 && x[i] >= 0) {
      double frac = double(-x[i-1]) / double(x[i] - x[i-1]);
      tc.push_back(double(i-1) + frac);
    }
  }
  if (tc.size() < 3) return -1;
  double period = (tc.back() - tc.front()) / double(tc.size() - 1);
  return FS / period;
}

static double rmsOf(const std::vector<int32_t>& x) {
  double s = 0; for (int32_t v : x) s += double(v) * v;
  return std::sqrt(s / x.size());
}
static int32_t peakOf(const std::vector<int32_t>& x) {
  int32_t p = 0; for (int32_t v : x) p = std::max(p, std::abs(v)); return p;
}

// DFT magnitude of harmonic k of f0 over the buffer (rect window, exact cycles approx)
static double harmMag(const std::vector<int32_t>& x, double f0, int k) {
  double re = 0, im = 0, f = f0 * k;
  for (size_t i = 0; i < x.size(); i++) {
    double ph = 2 * M_PI * f * double(i) / FS;
    re += x[i] * cos(ph); im -= x[i] * sin(ph);
  }
  return 2.0 * sqrt(re*re + im*im) / x.size();
}

int main() {
  // ============ 1. pitch word -> frequency (square) ============
  printf("1. pitch word -> measured fundamental (square, cutoff FF, pw 80)\n");
  printf("   word      octave  fract   incr/frame   measured Hz\n");
  for (int oct = 0; oct <= 12; oct++) {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    uint16_t pitch = uint16_t(oct << 12);
    startSynth(la32, pitch, false, 0xff, 0x80, 0, 0,
               rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    auto r = renderN(la32, 32000, 200);
    double f = measureFreq(r.L);
    printf("   0x%04X   %5d   %5d   %12.1f\n", pitch, oct, 0, f);
  }
  printf("   fraction steps at octave 9:\n");
  for (int fr : {0x000, 0x100, 0x200, 0x400, 0x800, 0x83d /*~1 semitone*/, 0xfff}) {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    uint16_t pitch = uint16_t((9 << 12) | fr);
    startSynth(la32, pitch, false, 0xff, 0x80, 0, 0,
               rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    auto r = renderN(la32, 32000, 200);
    double f = measureFreq(r.L);
    printf("   0x%04X   %5d   %5d   %12.3f\n", pitch, 9, fr, f);
  }
  printf("   fit check: if freq = FS*incr/2^19 with incr = exp2Fixed(word):\n");
  printf("   octave 9 word 0x9000 -> incr = 4096*512>>9 = 4096 -> %.3f Hz expected\n", FS * 4096.0 / 524288.0);

  // ============ 2. ramp B timing ============
  printf("\n2. ramp B attack: target D0 from 0, frames until counter level reaches D0\n");
  printf("   rate    frames   (counter bits [25:18] read straight from the chip state)\n");
  for (int rate : {0x7f, 0x60, 0x40, 0x30, 0x20, 0x10, 0x08, 0x04, 0x01}) {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, false, 0xff, 0x80, 0, 0,
               rampWord(0, false, 0), rampWord(0xd0, false, uint8_t(rate)));
    int frames = -1;
    for (int i = 0; i < 200000; i++) {
      la32.renderSample();
      uint32_t lvl = (la32.voice(0).state.rampCounter[1] >> 18) & 0xff;
      if (lvl >= 0xd0) { frames = i + 1; break; }
    }
    printf("   0x%02X   %7d   (%.3f ms at 32 kHz)\n", rate, frames, frames > 0 ? frames / 32.0 : -1);
  }
  {
    // held ramp: rate 0 keeps level 0; then target via rate 0 after reaching?
    LA32 la32; setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, false, 0xff, 0x80, 0, 0,
               rampWord(0, false, 0), rampWord(0xd0, false, 0));
    for (int i = 0; i < 1000; i++) la32.renderSample();
    uint32_t lvl = (la32.voice(0).state.rampCounter[1] >> 12) & 0x3fff;
    printf("   rate 0 held from start: level after 1000 frames = %u (expect 0 -> silent)\n", lvl);
  }

  // ============ 3. PCM log format mapping ============
  printf("\n3. PCM format (1C1h bit6 set): settled output amplitude per log level\n");
  printf("   encode: first = sign<<7 | (log>>6)&7F, second = (log>>13&1)<<6 | log&3F\n");
  printf("   log      amp(+log)  amp(-log)   fit: log from amp = round(3FFFh + 1024*log2(amp/AMPmax))\n");
  int32_t ampMax = 0;
  {
    // first pass to find amp at log 0x3fff
    for (int lg : {0x3fff}) {
      std::vector<uint8_t> rom(1 << 20, 0x7f);
      // positive max log: first = 0x7f, second = 0x7f
      for (size_t i = 0; i < rom.size(); i += 2) { rom[i] = 0x7f; rom[i+1] = 0x7f; }
      LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
      setupGroups(la32); silenceAll(la32);
      writeWord(la32, 1, 0, 0x0000);
      writeWord(la32, 4, 0, 0xffc0 | 7);
      writeWord(la32, 3, 0, 0xf000);
      writeWord(la32, 2, 0, rampWord(0xd0, false, 0x7f));
      writeWord(la32, 0, 0, rampWord(0xd0, false, 0x7f));
      writeWord(la32, 3, 0, 0x2000);
      auto r = renderN(la32, 4000, 2000);
      ampMax = peakOf(r.L);
      printf("   0x3FFF   %7d   (reference AMPmax)\n", ampMax);
      (void)lg;
    }
  }
  for (int lg : {0x0000, 0x0200, 0x1000, 0x2000, 0x2800, 0x3000, 0x3800, 0x3c00, 0x3f00, 0x3fff}) {
    for (int sign = 0; sign < 2; sign++) {
      uint8_t first = uint8_t((sign ? 0x80 : 0) | ((lg >> 6) & 0x7f));
      uint8_t second = uint8_t(((lg >> 13) & 1) << 6 | (lg & 0x3f));
      std::vector<uint8_t> rom(1 << 20);
      for (size_t i = 0; i < rom.size(); i += 2) { rom[i] = first; rom[i+1] = second; }
      LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
      setupGroups(la32); silenceAll(la32);
      writeWord(la32, 1, 0, 0x0000);
      writeWord(la32, 4, 0, 0xffc0 | 7);
      writeWord(la32, 3, 0, 0xf000);
      writeWord(la32, 2, 0, rampWord(0xd0, false, 0x7f));
      writeWord(la32, 0, 0, rampWord(0xd0, false, 0x7f));
      writeWord(la32, 3, 0, 0x2000);
      auto r = renderN(la32, 4000, 2000);
      int32_t amp =0; int32_t mn=INT32_MAX, mx=INT32_MIN;
      for (int32_t v : r.L) { mn = std::min(mn, v); mx = std::max(mx, v); }
      amp = sign ? -mn : mx;
      double fit = (amp > 0 && ampMax > 0) ? 0x3fff + 1024.0 * log2(double(amp) / double(ampMax)) : 0;
      printf("   0x%04X  %7d     fit log = %8.1f\n", lg, amp, fit);
    }
  }
  {
    // format bit clear: any non-zero low 6 bits of first byte -> log 0x2000
    std::vector<uint8_t> rom(1 << 20);
    for (size_t i = 0; i < rom.size(); i += 2) { rom[i] = 0x01; rom[i+1] = 0x00; }
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x00);
    setupGroups(la32); silenceAll(la32);
    writeWord(la32, 1, 0, 0x0000);
    writeWord(la32, 4, 0, 0xffc0 | 7);
    writeWord(la32, 3, 0, 0xf000);
    writeWord(la32, 2, 0, rampWord(0xd0, false, 0x7f));
    writeWord(la32, 0, 0, rampWord(0xd0, false, 0x7f));
    writeWord(la32, 3, 0, 0x2000);
    auto r = renderN(la32, 4000, 2000);
    int32_t mx = INT32_MIN; for (int32_t v : r.L) mx = std::max(mx, v);
    printf("   format OFF, first=01: amp = %d (one collapsed level, log 2000h behaviour)\n", mx);
  }

  // ============ 4. synth filter + pulse width ============
  printf("\n4. sawtooth harmonics vs cutoff byte (pitch 0x9000, resonance 0)\n");
  printf("   cutoff   f0 Hz     H1      H2/H1   H4/H1   H8/H1    rms\n");
  for (int cut : {0x00, 0x40, 0x80, 0xc0, 0xff}) {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, true, uint8_t(cut), 0x80, 0, 0,
               rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    auto r = renderN(la32, 32000, 2000);
    double f0 = measureFreq(r.L);
    double h1 = harmMag(r.L, f0, 1), h2 = harmMag(r.L, f0, 2), h4 = harmMag(r.L, f0, 4), h8 = harmMag(r.L, f0, 8);
    printf("   0x%02X   %8.2f  %7.0f  %.4f  %.4f  %.4f  %8.1f\n", cut, f0, h1,
           h1 ? h2/h1 : 0, h1 ? h4/h1 : 0, h1 ? h8/h1 : 0, rmsOf(r.L));
  }
  printf("\n   resonance>0 at cutoff 0x80: H near cutoff region boost\n");
  for (int res : {0, 8, 16, 31}) {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, true, 0x80, 0x80, uint8_t(res), 0,
               rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    auto r = renderN(la32, 32000, 2000);
    double f0 = measureFreq(r.L);
    double h1 = harmMag(r.L, f0, 1), h4 = harmMag(r.L, f0, 4), h8 = harmMag(r.L, f0, 8), h16 = harmMag(r.L, f0, 16);
    printf("   res %2d: H1=%7.0f H4/H1=%.3f H8/H1=%.3f H16/H1=%.3f rms=%.1f peak=%d\n", res, h1,
           h1?h4/h1:0, h1?h8/h1:0, h1?h16/h1:0, rmsOf(r.L), peakOf(r.L));
  }
  printf("\n   square duty vs pulse width byte (fraction of samples > 0):\n");
  for (int pw : {0x00, 0x40, 0x80, 0xc0, 0xff}) {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, false, 0xff, uint8_t(pw), 0, 0,
               rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    auto r = renderN(la32, 32000, 2000);
    int hi = 0; for (int32_t v : r.L) if (v > 0) hi++;
    printf("   pw 0x%02X: duty=%.4f rms=%.1f peak=%d\n", pw, double(hi)/r.L.size(), rmsOf(r.L), peakOf(r.L));
  }
  return 0;
}
