// LA32 pan law, measured.
//
// r4[2:0] is the pan: addToBus() applies left gain (pan*73)>>2 of 128 and
// the complement on the right - a linear (constant-sum) law, except pan 7
// which mutes the right side entirely (left then gets 127/128, not 128).
// There is no exact centre: 3.5 would be centre, the chip offers 3 and 4.
//
//   1. sweep 0..7 on one square partial (flipped live between segments):
//      RMS gains vs the pan-0 right side (full-scale reference), constant
//      sum check, pan 7 right exactly 0, pan 0 left exactly 0.
//   2. live flip 7 -> 0 mid-note: the slot tap follows on the next frame.
//   3. pairs are independent: slot0 (pair 0, pan 0) + slot1 (pair 2, pan 7)
//      land on o[4] and o[2] only.
//
//   cd test/la32 && ./build_probe_la32.sh && ./probe_pan
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <vector>
#include <algorithm>
#include "la32.h"

using namespace la32Lib;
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
static void startSynthSlot(LA32& la32, unsigned slot, uint16_t pitch, uint16_t r4) {
  writeWord(la32, 1, slot, uint16_t(0xff << 8));
  writeWord(la32, 4, slot, r4);
  writeWord(la32, 3, slot, 0xf000);
  writeWord(la32, 0, slot, rampWord(0, false, 0));
  writeWord(la32, 2, slot, rampWord(0xd0, false, 0x7f));
  writeWord(la32, 3, slot, pitch);
}
static double rmsOf(const std::vector<int32_t>& x) {
  double s = 0; for (int32_t v : x) s += double(v) * v;
  return std::sqrt(s / x.size());
}
static int32_t maxAbs(const std::vector<int32_t>& x) {
  int32_t m = 0; for (int32_t v : x) m = std::max(m, std::abs(v));
  return m;
}
struct Stereo { std::vector<int32_t> L, R; };
static Stereo renderLR(LA32& la32, int n, int skip) {
  Stereo s;
  for (int i = 0; i < skip; i++) la32.renderSample();
  for (int i = 0; i < n; i++) { auto o = la32.renderSample(); s.L.push_back(o[0]); s.R.push_back(o[4]); }
  return s;
}

int main() {
  char buf[384];
  printf("1. pan sweep 0..7 (live flips, square 250 Hz slot0 pair0)\n");
  LA32 la32; setupGroups(la32); silenceAll(la32);
  startSynthSlot(la32, 0, 0x9000, 0); // pan 0
  const int gainTab[8] = {0, 18, 36, 54, 73, 91, 109, 127}; // (pan*73)>>2
  double refA = 0;
  bool sweepOk = true;
  for (int pan = 0; pan < 8; pan++) {
    if (pan > 0) writeWord(la32, 4, 0, uint16_t(pan));
    auto s = renderLR(la32, 8192, pan == 0 ? 2000 : 200);
    double rl = rmsOf(s.L), rr = rmsOf(s.R);
    if (pan == 0) refA = rr; // right at pan 0 = full value
    double expL = gainTab[pan] / 128.0;
    double expR = pan == 7 ? 0.0 : (128 - gainTab[pan]) / 128.0;
    bool ok = fabs(rl / refA - expL) < 0.02 && fabs(rr / refA - expR) < 0.02;
    if (pan == 7) ok = ok && maxAbs(s.R) == 0;
    if (pan == 0) ok = ok && maxAbs(s.L) == 0;
    sweepOk = sweepOk && ok;
    printf("   pan %d: rmsL %7.1f rmsR %7.1f  L=%.4f R=%.4f (expect %.4f/%.4f) sum=%.4f\n",
           pan, rl, rr, rl / refA, rr / refA, expL, expR, (rl + rr) / refA);
  }
  check("pan law (pan*73)>>2, constant sum, pan7 right muted", sweepOk, "");

  printf("2. live flip pan 7 -> 0 mid-note (slot tap)\n");
  // currently pan 7 after the sweep
  la32.renderSample();
  int32_t tapBefore = la32.slotOutputs()[0][0];
  writeWord(la32, 4, 0, 0);
  la32.renderSample();
  int32_t tapAfterL = la32.slotOutputs()[0][0];
  int32_t tapAfterR = la32.slotOutputs()[0][1];
  snprintf(buf, sizeof buf, "tapL before %d, after flip L=%d R=%d", tapBefore, tapAfterL, tapAfterR);
  check("pan applies on the very next slot computation", tapBefore != 0 && tapAfterL == 0 && tapAfterR != 0, buf);

  printf("3. output pairs independent (slot0 pair0 pan0, slot1 pair2 pan7)\n");
  LA32 c2; setupGroups(c2); silenceAll(c2);
  startSynthSlot(c2, 0, 0x9000, 0);                 // pair 0, pan 0 -> right only o[4]
  startSynthSlot(c2, 1, 0xA000, uint16_t((2 << 3) | 7)); // pair 2, pan 7 -> left only o[2]
  int32_t mx[8] = {0};
  for (int i = 0; i < 2000; i++) c2.renderSample();
  for (int i = 0; i < 8192; i++) {
    auto o = c2.renderSample();
    for (int k = 0; k < 8; k++) mx[k] = std::max(mx[k], std::abs(o[k]));
  }
  snprintf(buf, sizeof buf, "max o0..o7 = %d %d %d %d %d %d %d %d",
           mx[0], mx[1], mx[2], mx[3], mx[4], mx[5], mx[6], mx[7]);
  // pair0 left (o0) must be 0, pair0 right (o4) full; pair2 left (o2) full-ish, pair2 right (o6) 0 (pan7)
  check("pair0 pan0 -> o[4] only; pair2 pan7 -> o[2] only",
        mx[0] == 0 && mx[4] > 500 && mx[2] > 500 && mx[6] == 0 && mx[1] == 0 && mx[3] == 0 && mx[5] == 0 && mx[7] == 0, buf);

  printf("\n%s\n", fails ? "FAILURES PRESENT" : "ALL PASS");
  return fails ? 1 : 0;
}
