// LA32 ring modulation, measured.
//
// How it works in the chip (ringOutput/mixWaves in la32.cpp): slots form
// adjacent pairs (2n, 2n+1). Every slot's raw sum is held as the next slot's
// modulator. A slot with the ring bit set on an odd position replaces its
// output with the product modulator x own sum (one 14x8 multiply, split
// over the carrier's high/low parts; ~= mod*sum/8192). A ring bit on an
// even slot only drops its dry output, so the pair plays the product alone.
// Interpolated PCM never enters ringOutput: as a carrier it passes dry
// (but its sample still becomes the next slot's modulator).
//
// Measured here (slotOutputs tap attributes each slot's bus contribution):
//   1. even ring on + odd ring on: even tap is exactly 0, odd tap equals
//      k * dry_even * dry_odd (fit over dry-only reference renders).
//   2. even ring off + odd ring on: even is heard dry (tap bit-identical to
//      dry render), odd tap identical to case 1 (product unchanged).
//   3. even ring on + odd ring off: even silent, odd dry (bit-identical).
//   4. PCM sine 250 Hz modulator (even, interp) x square 500 Hz carrier
//      (odd): spectrum is sidebands 500+-250 = 250/750 dominant, the
//      carrier's own 500 Hz suppressed.
//   5. square 250 Hz modulator x interpolated-PCM sine 750 Hz carrier: the
//      carrier passes dry (single peak, no sidebands) - interp PCM is
//      never ring modulated.
//
//   cd test/la32 && ./build_probe_la32.sh && ./probe_ring
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <vector>
#include <algorithm>
#include <utility>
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
  for (unsigned g = 0; g < 4; g++) {
    writeWord(la32, 5, g * 8 + 0, 0x8000);
    writeWord(la32, 5, g * 8 + 1, 0x8000);
    writeWord(la32, 5, g * 8 + 2, 0xfffc);
    writeWord(la32, 5, g * 8 + 5, 0x4000);
    writeWord(la32, 5, g * 8 + 6, 0x4000);
    writeWord(la32, 5, g * 8 + 7, 0x7ffe);
  }
}
static void silenceAll(LA32& la32) {
  for (unsigned s = 0; s < 32; s++) {
    writeWord(la32, 4, s, uint16_t(3 << 3));
    writeWord(la32, 3, s, 0xf000);
  }
}
static uint16_t rampWord(uint8_t t, bool d, uint8_t r) {
  return uint16_t((t << 8) | (d ? 0x80 : 0) | (r & 0x7f));
}
// synth slot: cutoff FF, pw 00, square, pair 0, pan 7, ramps -> D0 fast
static void startSynthSlot(LA32& la32, unsigned slot, uint16_t pitch, bool ring) {
  writeWord(la32, 1, slot, uint16_t(0xff << 8));
  writeWord(la32, 4, slot, uint16_t((ring ? 0x20 : 0) | 7));
  writeWord(la32, 3, slot, 0xf000);
  writeWord(la32, 0, slot, rampWord(0, false, 0));
  writeWord(la32, 2, slot, rampWord(0xd0, false, 0x7f));
  writeWord(la32, 3, slot, pitch);
}
// interpolated PCM slot: sine page 0, 2048 loop, ramps A/B -> D0 fast
static void startPcmSlot(LA32& la32, unsigned slot, uint16_t pitch, bool ring) {
  writeWord(la32, 1, slot, 0x0000);
  uint16_t r4 = uint16_t(0x80 | 0x40 | (8 << 12) | (8 << 8) | 7 | (ring ? 0x20 : 0));
  writeWord(la32, 4, slot, r4);
  writeWord(la32, 3, slot, 0xf000);
  writeWord(la32, 0, slot, rampWord(0xd0, false, 0x7f));
  writeWord(la32, 2, slot, rampWord(0xd0, false, 0x7f));
  writeWord(la32, 3, slot, pitch);
}
static std::vector<uint8_t> makeSineRom() {
  std::vector<uint8_t> rom(1 << 20, 0);
  for (int i = 0; i < 2048; i++) {
    double m = 0.5 * sin(2 * M_PI * i / 2048.0);
    uint16_t lg = 0;
    if (fabs(m) > 1e-9) {
      double v = 0x3fff + 1024.0 * log2(fabs(m));
      lg = uint16_t(std::max(0.0, std::min(16383.0, v)));
    }
    rom[i * 2] = uint8_t((m < 0 ? 0x80 : 0) | ((lg >> 6) & 0x7f));
    rom[i * 2 + 1] = uint8_t(((lg >> 13) & 1) << 6 | (lg & 0x3f));
  }
  return rom;
}
struct Rendered {
  std::vector<int32_t> masterL;
  std::vector<std::vector<int32_t>> tap; // per requested slot, left tap
};
static Rendered renderN(LA32& la32, int n, int skip, const std::vector<unsigned>& slots) {
  Rendered r;
  r.tap.resize(slots.size());
  for (int i = 0; i < skip; i++) la32.renderSample();
  for (int i = 0; i < n; i++) {
    auto o = la32.renderSample();
    r.masterL.push_back(o[0]); // pair 0 left (pan 7 slots go here)
    for (size_t s = 0; s < slots.size(); s++)
      r.tap[s].push_back(la32.slotOutputs()[slots[s]][0]);
  }
  return r;
}
static bool allZero(const std::vector<int32_t>& x) {
  for (int32_t v : x) if (v != 0) return false;
  return true;
}
static void fitProduct(const std::vector<int32_t>& dryA, const std::vector<int32_t>& dryB,
                       const std::vector<int32_t>& prod, double& k, double& relResid) {
  double sxy = 0, sxx = 0, syy = 0;
  size_t n = std::min({dryA.size(), dryB.size(), prod.size()});
  for (size_t i = 0; i < n; i++) {
    double x = double(dryA[i]) * double(dryB[i]);
    sxy += x * prod[i]; sxx += x * x; syy += double(prod[i]) * prod[i];
  }
  k = sxy / sxx;
  double res = 0;
  for (size_t i = 0; i < n; i++) {
    double e = prod[i] - k * double(dryA[i]) * double(dryB[i]);
    res += e * e;
  }
  relResid = sqrt(res / syy);
}
static double magAt(const std::vector<int32_t>& x, double f) {
  double re = 0, im = 0;
  for (size_t i = 0; i < x.size(); i++) {
    double a = 2 * M_PI * f * double(i) / FS;
    re += x[i] * cos(a); im -= x[i] * sin(a);
  }
  return 2.0 * sqrt(re * re + im * im) / x.size();
}
static std::vector<std::pair<double, double>> topPeaks(const std::vector<int32_t>& x, int keep) {
  std::vector<std::pair<double, double>> peaks;
  double prev2 = -1, prev1 = -1;
  // simple running local-max scan on a 2 Hz grid
  std::vector<double> mags;
  std::vector<double> freqs;
  for (double f = 20; f <= 4000; f += 2) { freqs.push_back(f); mags.push_back(magAt(x, f)); }
  for (size_t i = 1; i + 1 < mags.size(); i++) {
    if (mags[i] > mags[i-1] && mags[i] >= mags[i+1] && mags[i] > 20)
      peaks.push_back({mags[i], freqs[i]});
  }
  std::sort(peaks.rbegin(), peaks.rend());
  if ((int)peaks.size() > keep) peaks.resize(keep);
  return peaks;
}

int main() {
  char buf[384];
  const std::vector<unsigned> both = {0, 1};

  // dry references ------------------------------------------------------
  LA32 dryAChip; setupGroups(dryAChip); silenceAll(dryAChip);
  startSynthSlot(dryAChip, 0, 0x9000, false); // square 250
  auto dryA = renderN(dryAChip, 8192, 2000, {0});

  LA32 dryBChip; setupGroups(dryBChip); silenceAll(dryBChip);
  startSynthSlot(dryBChip, 1, 0xA000, false); // square 500
  auto dryB = renderN(dryBChip, 8192, 2000, {1});

  // 1. ring on / ring on -----------------------------------------------
  printf("1. square250 (slot0, ring) x square500 (slot1, ring)\n");
  LA32 c1; setupGroups(c1); silenceAll(c1);
  startSynthSlot(c1, 0, 0x9000, true);
  startSynthSlot(c1, 1, 0xA000, true);
  auto r1 = renderN(c1, 8192, 2000, both);
  double k = 0, resid = 0;
  fitProduct(dryA.tap[0], dryB.tap[0], r1.tap[1], k, resid);
  snprintf(buf, sizeof buf, "slot0 tap all zero: %d", allZero(r1.tap[0]) ? 1 : 0);
  check("even slot dry muted by its ring bit", allZero(r1.tap[0]), buf);
  snprintf(buf, sizeof buf, "odd tap = k*dry0*dry1, k=%.3e (~1/8128), rel. residual %.4f", k, resid);
  check("odd output is the product", resid < 0.02 && fabs(k - 1.0 / 8128) < 0.1 / 8128, buf);

  // 2. ring off / ring on ----------------------------------------------
  printf("2. slot0 ring OFF (heard dry) + slot1 ring ON\n");
  LA32 c2; setupGroups(c2); silenceAll(c2);
  startSynthSlot(c2, 0, 0x9000, false);
  startSynthSlot(c2, 1, 0xA000, true);
  auto r2 = renderN(c2, 8192, 2000, both);
  snprintf(buf, sizeof buf, "slot0 tap == dry render: %d, slot1 tap == case 1 product: %d",
           r2.tap[0] == dryA.tap[0], r2.tap[1] == r1.tap[1]);
  check("modulator dry passes; product unchanged", r2.tap[0] == dryA.tap[0] && r2.tap[1] == r1.tap[1], buf);

  // 3. ring on / ring off ----------------------------------------------
  printf("3. slot0 ring ON + slot1 ring OFF (carrier dry)\n");
  LA32 c3; setupGroups(c3); silenceAll(c3);
  startSynthSlot(c3, 0, 0x9000, true);
  startSynthSlot(c3, 1, 0xA000, false);
  auto r3 = renderN(c3, 8192, 2000, both);
  snprintf(buf, sizeof buf, "slot0 tap zero: %d, slot1 tap == dry render: %d",
           allZero(r3.tap[0]), r3.tap[1] == dryB.tap[0]);
  check("odd ring bit gates the product", allZero(r3.tap[0]) && r3.tap[1] == dryB.tap[0], buf);

  // 4. sine modulator x square carrier ---------------------------------
  printf("4. PCM sine 250 (slot0, ring) x square 500 (slot1, ring)\n");
  LA32 c4; c4.setPcmRom(makeSineRom()); c4.write(0x1c1, 0x40);
  setupGroups(c4); silenceAll(c4);
  startPcmSlot(c4, 0, 0x9000, true);
  startSynthSlot(c4, 1, 0xA000, true);
  auto r4 = renderN(c4, 16384, 2000, both);
  auto peaks = topPeaks(r4.masterL, 6);
  printf("   top peaks:");
  for (auto& p : peaks) printf(" %.0fHz=%.1f", p.second, p.first);
  printf("\n");
  double m250 = magAt(r4.masterL, 250), m750 = magAt(r4.masterL, 750);
  double m500 = magAt(r4.masterL, 500), m1000 = magAt(r4.masterL, 1000);
  snprintf(buf, sizeof buf, "slot0 tap zero: %d; |250|=%.1f |750|=%.1f |500|=%.1f |1000|=%.1f",
           allZero(r4.tap[0]), m250, m750, m500, m1000);
  check("sidebands 250/750 dominate, dry carrier 500 suppressed",
        allZero(r4.tap[0]) && m250 > 40 * m500 && m750 > 40 * m1000 && m250 > 20 && m750 > 20, buf);

  // 5. interpolated PCM carrier passes dry ------------------------------
  printf("5. square 250 (slot0, ring) x interp PCM sine 750 (slot1, ring)\n");
  double incr750 = 750.0 / FS * 2048 * 256;
  uint16_t word750 = uint16_t(4096.0 * log2(incr750 / 8.0) + 0.5);
  LA32 c5; c5.setPcmRom(makeSineRom()); c5.write(0x1c1, 0x40);
  setupGroups(c5); silenceAll(c5);
  startSynthSlot(c5, 0, 0x9000, true);
  startPcmSlot(c5, 1, word750, true);
  auto r5 = renderN(c5, 16384, 2000, both);
  // dry reference for the same PCM slot alone, ring off
  LA32 c5d; c5d.setPcmRom(makeSineRom()); c5d.write(0x1c1, 0x40);
  setupGroups(c5d); silenceAll(c5d);
  startPcmSlot(c5d, 1, word750, false);
  auto r5d = renderN(c5d, 16384, 2000, {1});
  double m750b = magAt(r5.masterL, 750), m500b = magAt(r5.masterL, 500), m1000b = magAt(r5.masterL, 1000);
  snprintf(buf, sizeof buf, "slot0 tap zero: %d; slot1 tap == dry PCM: %d; |750|=%.1f |500|=%.3f |1000|=%.3f",
           allZero(r5.tap[0]), r5.tap[1] == r5d.tap[0], m750b, m500b, m1000b);
  check("interp PCM carrier is NOT ring modulated (passes dry)",
        allZero(r5.tap[0]) && r5.tap[1] == r5d.tap[0] && m750b > 50 &&
        m500b < m750b / 100 && m1000b < m750b / 100, buf);

  printf("\n%s\n", fails ? "FAILURES PRESENT" : "ALL PASS");
  return fails ? 1 : 0;
}
