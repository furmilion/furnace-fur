// LA32 PCM partials under the magnifier: the sample-advance pitch law, the
// window loop/mute points, the window-wrap seam click, wave-1 parking in
// two-wave (non-interpolated) mode, and PCM-vs-synth level staging.
// Platform-style configuration throughout: interpolate off, both waves on
// the same window, ramp A parked at 0, ramp B the amplitude envelope.
//
//   cd test/la32 && ./build_probe_la32.sh && ./probe_pcm
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <vector>
#include <algorithm>
#include "la32.h"

using namespace la32Lib;
static const double FS = 32000.0;
static int fails = 0;
static void check(const char* name, bool ok, const char* detail) {
  printf("  %s %s  %s\n", ok ? "PASS" : "FAIL", name, detail);
  if (!ok) fails++;
}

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
static void silenceAll(LA32& la32) {
  for (unsigned slot = 0; slot < 32; slot++) {
    writeWord(la32, 4, slot, uint16_t(3 << 3));
    writeWord(la32, 3, slot, 0xf000);
  }
}
static uint16_t rampWord(uint8_t target, bool down, uint8_t rate) {
  return uint16_t((target << 8) | (down ? 0x80 : 0) | (rate & 0x7f));
}
// encode int16 samples into the 14-bit log ROM format at byte base
static void putSamples(std::vector<uint8_t>& rom, size_t base, const std::vector<int32_t>& smp) {
  for (size_t i = 0; i < smp.size(); i++) {
    int32_t m = smp[i];
    uint16_t lg = 0;
    if (m != 0) {
      double v = 0x3fff + 1024.0 * log2(fabs(double(m)) / 32767.0);
      lg = uint16_t(std::max(0.0, std::min(16383.0, v + 0.5)));
    }
    rom[base + i * 2] = uint8_t((m < 0 ? 0x80 : 0) | ((lg >> 6) & 0x7f));
    rom[base + i * 2 + 1] = uint8_t(((lg >> 13) & 1) << 6 | (lg & 0x3f));
  }
}
static std::vector<int32_t> sineWave(int n, int cycles, int32_t amp) {
  std::vector<int32_t> v(n);
  for (int i = 0; i < n; i++) v[i] = int32_t(std::lround(amp * sin(2 * M_PI * cycles * i / double(n))));
  return v;
}
// platform pitch word for a sample advance of `adv` samples/frame
static uint16_t wordForAdvance(double adv) {
  double v = 4096.0 * log2(adv * 256.0 / 8.0);
  return uint16_t(std::max(0.0, std::min(61439.0, std::round(v))));
}
// platform-style PCM start on slot 0, pan 7 (pair 0 left = bus[0])
static void startPcm(LA32& la32, int page1, int page2, int winLog2, bool loop, uint16_t pitch) {
  writeWord(la32, 1, 0, uint16_t((page1 << 8) | page2));
  int nib = (loop ? 8 : 0) | winLog2;
  writeWord(la32, 4, 0, uint16_t((nib << 12) | (nib << 8) | 0x80 | 7));
  writeWord(la32, 0, 0, 0); // ramp A parked
  writeWord(la32, 2, 0, rampWord(0xff, false, 0x7f));
  writeWord(la32, 3, 0, 0xf000);
  la32.renderSample(); // inactive frame: phase + counters zeroed
  writeWord(la32, 3, 0, pitch);
}
static std::vector<int32_t> renderN(LA32& la32, int n, int skip = 0) {
  std::vector<int32_t> L;
  for (int i = 0; i < skip; i++) la32.renderSample();
  for (int i = 0; i < n; i++) L.push_back(la32.renderSample()[0]);
  return L;
}
static double measureFreq(const std::vector<int32_t>& x) {
  std::vector<double> tc;
  for (size_t i = 1; i < x.size(); i++) {
    if (x[i-1] < 0 && x[i] >= 0) {
      double frac = double(-x[i-1]) / double(x[i] - x[i-1]);
      tc.push_back(double(i-1) + frac);
    }
  }
  if (tc.size() < 3) return -1;
  return FS / ((tc.back() - tc.front()) / double(tc.size() - 1));
}
static double rmsOf(const std::vector<int32_t>& x) {
  double s = 0; for (int32_t v : x) s += double(v) * v;
  return std::sqrt(s / x.size());
}
static double meanOf(const std::vector<int32_t>& x) {
  double s = 0; for (int32_t v : x) s += double(v);
  return s / x.size();
}

int main() {
  char buf[256];
  std::vector<uint8_t> rom(1 << 20, 0);

  // ============ 1. advance law: frames/sample = exp2Fixed(word)/256 ============
  printf("1. PCM advance law (sine 32 cycles / 2048 samples, looped window 2048)\n");
  {
    std::vector<int32_t> sine = sineWave(2048, 32, 16000);
    putSamples(rom, 0, sine);
    const double advs[] = {0.25, 0.5, 22050.0/32000.0, 1.0, 44100.0/32000.0, 2.0, 3.7};
    for (double adv : advs) {
      LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
      setupGroups(la32); silenceAll(la32);
      startPcm(la32, 0, 0, 0, true, wordForAdvance(adv));
      auto x = renderN(la32, 32000, 1000);
      double expect = 32 * adv * FS / 2048.0;
      double f = measureFreq(x);
      snprintf(buf, sizeof buf, "adv %.5f word %04Xh: %.2f Hz (expect %.2f, err %.2f%%)",
               adv, wordForAdvance(adv), f, expect, 100.0 * (f - expect) / expect);
      check("advance law", fabs(f - expect) < 0.01 * expect && rmsOf(x) > 100, buf);
    }
  }

  // ============ 2. loop wrap points ============
  printf("2. loop wrap: sign pattern +12000 first half / -12000 second half\n");
  {
    // window 4096 (sizeLog2=1): flips at 2048 (content) and 4096 (wrap)
    std::vector<int32_t> c(4096);
    for (int i = 0; i < 4096; i++) c[i] = i < 2048 ? 12000 : -12000;
    putSamples(rom, 0, c);
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 0, 0, 1, true, wordForAdvance(1.0));
    auto x = renderN(la32, 9000, 300); // first frame ~index 0 of window (settle for ramp only)
    // find sign transitions of the settled part (skip ramp-up: value small early)
    std::vector<int> trans;
    for (size_t i = 300; i < x.size(); i++) {
      if ((x[i-1] > 0) != (x[i] > 0) && labs(x[i-1]) > 50 && labs(x[i]) > 50) trans.push_back(int(i));
    }
    snprintf(buf, sizeof buf, "transitions at %d %d %d %d (window-relative ~2048/4096 mod 4096)",
             trans.size() > 0 ? trans[0] : -1, trans.size() > 1 ? trans[1] : -1,
             trans.size() > 2 ? trans[2] : -1, trans.size() > 3 ? trans[3] : -1);
    bool ok = trans.size() >= 4;
    if (ok) {
      // transitions alternate content-flip (2048) and wrap (4096): spacing pattern 2048,2048,...
      for (size_t i = 1; i < trans.size(); i++) {
        int d = trans[i] - trans[i-1];
        if (d < 2044 || d > 2052) ok = false;
      }
    }
    check("window 4096 loop wraps every 4096 samples", ok, buf);
  }
  {
    // window 2048 (sizeLog2=0): content halves flip every 1024
    std::vector<int32_t> c(2048);
    for (int i = 0; i < 2048; i++) c[i] = i < 1024 ? 12000 : -12000;
    putSamples(rom, 0, c);
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 0, 0, 0, true, wordForAdvance(1.0));
    auto x = renderN(la32, 9000, 300);
    std::vector<int> trans;
    for (size_t i = 300; i < x.size(); i++) {
      if ((x[i-1] > 0) != (x[i] > 0) && labs(x[i-1]) > 50 && labs(x[i]) > 50) trans.push_back(int(i));
    }
    bool ok = trans.size() >= 6;
    if (ok) {
      for (size_t i = 1; i < trans.size(); i++) {
        int d = trans[i] - trans[i-1];
        if (d < 1020 || d > 1028) ok = false;
      }
    }
    snprintf(buf, sizeof buf, "%zu transitions, first %d", trans.size(), trans.empty() ? -1 : trans[0]);
    check("window 2048 loop wraps every 2048 samples", ok, buf);
  }

  // ============ 3. one-shot mute at the window end ============
  printf("3. one-shot: sounding exactly window-length frames, then muted\n");
  {
    std::vector<int32_t> c(2048, 12000);
    putSamples(rom, 0, c);
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 0, 0, 0, false, wordForAdvance(1.0));
    auto x = renderN(la32, 6000, 0);
    int lastLoud = -1; double plateau = 0;
    for (size_t i = 0; i < x.size(); i++) {
      if (labs(x[i]) > 200) lastLoud = int(i);
      if (i >= 1000 && i < 1500) plateau += fabs(double(x[i]));
    }
    plateau /= 500;
    snprintf(buf, sizeof buf, "last loud frame %d (expect ~2048), plateau %.0f, tail rms %.2f",
             lastLoud, plateau, rmsOf(std::vector<int32_t>(x.begin() + 3000, x.end())));
    check("one-shot 2048 window mutes at 2048", lastLoud >= 2044 && lastLoud <= 2052 && plateau > 100, buf);
  }
  {
    // window 4096, sounding content only in first 2048: zeros (encoded) until 4096
    std::vector<int32_t> c(4096, 0);
    for (int i = 0; i < 2048; i++) c[i] = 12000;
    putSamples(rom, 0, c);
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 0, 0, 1, false, wordForAdvance(1.0));
    auto x = renderN(la32, 6000, 0);
    double midRms = rmsOf(std::vector<int32_t>(x.begin() + 2500, x.begin() + 3500));
    int lastLoud = -1;
    for (size_t i = 0; i < x.size(); i++) if (labs(x[i]) > 200) lastLoud = int(i);
    snprintf(buf, sizeof buf, "mid-window (zeros) rms %.2f, last loud %d (expect ~2048 content end)",
             midRms, lastLoud);
    check("one-shot plays encoded zeros until window end", midRms < 5.0 && lastLoud >= 2044 && lastLoud <= 2052, buf);
  }

  // ============ 4. window-wrap seam click (tiled loop, segLen not dividing window) ============
  printf("4. seam click: 3000-sample sine loop tiled into a 4096 window\n");
  {
    std::vector<int32_t> seg = sineWave(3000, 50, 16000);
    std::vector<int32_t> c(4096);
    for (int i = 0; i < 4096; i++) c[i] = seg[i % 3000];
    putSamples(rom, 0, c);
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 0, 0, 1, true, wordForAdvance(1.0));
    auto x = renderN(la32, 4096 * 3, 1000);
    std::vector<int32_t> steps;
    int argmax = -1; int32_t maxStep = 0;
    for (size_t i = 1; i < x.size(); i++) {
      int32_t s = std::abs(x[i] - x[i-1]);
      steps.push_back(s);
      if (s > maxStep) { maxStep = s; argmax = int(i); }
    }
    std::vector<int32_t> sorted = steps;
    std::sort(sorted.begin(), sorted.end());
    int32_t p995 = sorted[size_t(0.995 * sorted.size())];
    int wrapPos = (argmax + 1000) % 4096; // x[0] is window position ~1000 (settle skip)
    snprintf(buf, sizeof buf, "max step %d at frame %d (window pos %d), p99.5 step %d, ratio %.1f",
             int(maxStep), argmax, wrapPos, int(p995),
             p995 ? double(maxStep) / p995 : 0);
    check("click concentrated at the window wrap (pos ~0)",
          (wrapPos <= 2 || wrapPos >= 4094) && maxStep > 3 * p995, buf);
  }

  // ============ 5. staging: PCM DC plateau vs synth square peak ============
  printf("5. level staging at ramp B = 255 (pad: PCM const +16384 vs square cutoff FF)\n");
  double pcmPlateau = 0, synthPeak = 0;
  {
    std::vector<int32_t> c(2048, 16384);
    putSamples(rom, 0, c);
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 0, 0, 0, true, wordForAdvance(1.0));
    auto x = renderN(la32, 4000, 1000);
    pcmPlateau = meanOf(x);
  }
  {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    writeWord(la32, 1, 0, uint16_t(0xff << 8)); // cutoff FF pw 00
    writeWord(la32, 4, 0, 7); // square, pan 7
    writeWord(la32, 0, 0, 0);
    writeWord(la32, 2, 0, rampWord(0xff, false, 0x7f));
    writeWord(la32, 3, 0, 0xf000);
    la32.renderSample();
    writeWord(la32, 3, 0, 0x9000);
    auto x = renderN(la32, 4000, 1000);
    for (int32_t v : x) synthPeak = std::max(synthPeak, fabs(double(v)));
  }
  {
    double ratio = synthPeak > 0 ? pcmPlateau / synthPeak : 0;
    snprintf(buf, sizeof buf, "PCM plateau %.0f, synth square peak %.0f, ratio %.4f (%.2f dB)",
             pcmPlateau, synthPeak, ratio, 20 * log10(ratio > 0 ? ratio : 1e-9));
    check("PCM staging near synth staging", ratio > 0.6 && ratio < 1.67, buf);
  }

  // ============ 6. wave-1 parking with different wave-1 content ============
  printf("6. two-wave non-interp: loud DC on wave 1, sine on wave 2, ramp A = 0\n");
  {
    std::vector<int32_t> sine = sineWave(2048, 32, 16000);
    std::vector<int32_t> dc(2048, 30000);
    putSamples(rom, 0, sine);
    putSamples(rom, 4096, dc); // page 1 at byte 4096
    LA32 la32; la32.setPcmRom(rom); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startPcm(la32, 1, 0, 0, true, wordForAdvance(1.0)); // page1=wave1(page1), page2=wave2(page0)
    auto x = renderN(la32, 16000, 1000);
    double mean = meanOf(x);
    double pk = 0; for (int32_t v : x) pk = std::max(pk, fabs(double(v)));
    double f = measureFreq(x);
    snprintf(buf, sizeof buf, "mean %.1f (peak %.0f), freq %.1f Hz (expect 500)", mean, pk, f);
    check("wave 1 inaudible with ramp A parked", fabs(mean) < 0.02 * pk && fabs(f - 500) < 5, buf);
  }

  printf(fails ? "\n%d FAILURES\n" : "\nALL PASS\n", fails);
  return fails ? 1 : 0;
}
