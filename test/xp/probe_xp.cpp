// Probe for the vendored gearmulator XP core (test phase "dough").
// Programs one voice by poking the public register state (the same
// storage the host window writes), launches it through the real
// release-mask path, loads a 2-slot DSP passthrough program
// (ioCtrl=1 emits processing-bank words 0,1 on bus A = L,R), and
// measures the resulting tone. LDPCM mode (waveControl bit 9):
// byte deltas expand like the LP law times 64.

#include "engine/platform/sound/xp/xp.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

static const int RATE = 44100;

// triangle ROM: +delta*N then -delta*N, predictor oscillates
static std::vector<uint8_t> makeTriangle(int half, uint8_t up, uint8_t down) {
  std::vector<uint8_t> rom(65536, 0);
  for (int i = 0; i < half; i++) rom[i] = up;
  for (int i = half; i < 2 * half; i++) rom[i] = down;
  return rom;
}

struct Result {
  int busWords = 0;
  double freq = 0;
  int peak = 0;
  bool ok = false;
};

// pitchReg: XP pitch current/destination value (18-bit)
// loopLen: number of cells in the sounding loop [0, loopLen)
static Result runCase(uint32_t pitchReg, int loopLen, int seconds) {
  Result res;
  auto rom = makeTriangle(loopLen / 2, 0x10, 0x90);
  xpLib::XP xp;
  xp.mapWaveRom(0, rom.data(), rom.size(), xpLib::XP::PhysicalWaveRomWidth::bits8);

  auto& v = xp.state().voices[0];
  v.sampleCurrent_0100 = 0;
  v.sampleLoop_0200 = 0;
  v.sampleEnd_0300 = (uint32_t)(loopLen - 1);
  v.addressFraction_0e00 = 0;
  v.dpcmAccumulator_0c00 = 0;
  v.waveControl_0000 = xpLib::XP::WaveControl::ldpcmFormat; // LDPCM, bank 0, CS 0
  v.pitchCurrent_1b00 = pitchReg;
  v.pitchDestination_1200 = pitchReg;
  v.pitchRamp_1700 = 0x20000; // hold
  v.tvfFCurrent_1c00 = 0x38000; // coefficient ~0.5 (f) - high but stable
  v.tvfFDestination_1300 = 0x38000;
  v.tvfFRamp_1800 = 0x20000;
  v.tvfQCurrent_2100 = 0x30000; // damping coefficient (Q19 direct)
  v.tvfQDestination_1100 = 0x30000;
  v.tvfQRamp_1600 = 0x20000;
  v.filterConfig_2000 = 0; // single voice, LP tap
  v.ampCurrent_1e00 = 0x20000;
  v.ampDestination_1500 = 0x20000;
  v.ampRamp_1a00 = 0x20000;
  v.ampModCurrent_1d00 = 0;
  v.ampModRamp_1900 = 0x4000 | 0x20000; // linear combine + hold
  v.tvaGain_2700 = 0x8000; // unity seed
  v.mixer_3a00 = {(uint16_t)(512 << 6 | 0), (uint16_t)(512 << 6 | 1), 0, 0};

  // DSP passthrough program: PRAM slots 0,1 = ioCtrl 1 (emit bus A).
  // host wide registers take the high half first (latch), then low.
  for (int slot = 0; slot < 2; slot++) {
    uint32_t word = (1u << 25);
    xp.hostWrite((uint16_t)(0x3400 + slot * 4), (uint16_t)(word >> 16));
    xp.hostWrite((uint16_t)(0x3400 + slot * 4 + 2), (uint16_t)(word & 0xffff));
  }
  xp.hostWrite(0x3916, 7); // dspControl: program run + serial in/out on

  // launch voice 0 through the release mask (word 0, bit 0);
  // the commit happens on a read of the reset register
  xp.hostWrite(0x3900, 1);
  xp.hostRead(0x3900);

  std::vector<int32_t> left, right;
  left.reserve(RATE * seconds);
  right.reserve(RATE * seconds);
  int wordsBad = 0;
  for (int i = 0; i < RATE * seconds; i++) {
    xp.step();
    auto& dsp = xp.dsp();
    size_t cnt = dsp.serialOutputCount(xpLib::Dsp::SerialBus::a);
    if (cnt != 2) wordsBad++;
    const auto& out = dsp.serialOutput(xpLib::Dsp::SerialBus::a);
    int32_t l = cnt > 0 ? out[0] : 0;
    int32_t r = cnt > 1 ? out[1] : 0;
    left.push_back(l);
    right.push_back(r);
    int a = l < 0 ? -l : l;
    if (a > res.peak) res.peak = a;
  }
  res.busWords = wordsBad == 0 ? 2 : -wordsBad;

  // zero-crossing frequency on the second half (settled)
  int crossings = 0;
  size_t begin = left.size() / 2;
  for (size_t i = begin + 1; i < left.size(); i++) {
    if ((left[i - 1] < 0 && left[i] >= 0) || (left[i - 1] > 0 && left[i] <= 0)) crossings++;
  }
  double secs = (double)(left.size() - begin) / RATE;
  res.freq = crossings / 2.0 / secs;
  res.ok = res.peak > 1000 && res.freq > 1.0;
  return res;
}

int main() {
  int fails = 0;
  auto check = [&](const char* name, bool cond, const char* info) {
    printf("%s %s %s\n", cond ? "PASS" : "FAIL", name, info);
    if (!cond) fails++;
  };

  // max pitch register ~4 cells/frame; loop 128 cells -> ~1378 Hz expected
  {
    auto r = runCase(0x3ffff, 128, 2);
    char buf[160];
    snprintf(buf, sizeof(buf), "busWords=%d peak=%d freq=%.1f (expect ~1378)", r.busWords, r.peak, r.freq);
    check("max pitch tone", r.ok && r.freq > 1200 && r.freq < 1600, buf);
  }
  // octave law: +0x4000 in the top nibble doubles the rate
  {
    auto lo = runCase(0x24000, 128, 2);
    auto hi = runCase(0x28000, 128, 2);
    char buf[200];
    snprintf(buf, sizeof(buf), "lo %.1f Hz hi %.1f Hz ratio %.3f", lo.freq, hi.freq,
             lo.freq > 0 ? hi.freq / lo.freq : 0.0);
    check("octave per +0x4000 top nibble",
          lo.ok && hi.ok && hi.freq > 1.85 * lo.freq && hi.freq < 2.15 * lo.freq, buf);
  }
  // slowest top nibble: still advances (tiny amplitude in 2 s)
  {
    auto r = runCase(0x00000, 128, 2);
    char buf[120];
    snprintf(buf, sizeof(buf), "peak=%d freq=%.2f", r.peak, r.freq);
    check("slowest pitch still moves", r.peak > 300, buf);
  }
  // pitch law table: measure cells/frame for a few registers (loop 128)
  {
    uint32_t regs[] = {0x00000, 0x04000, 0x08000, 0x0c000, 0x10000, 0x14000, 0x18000, 0x1c000, 0x20000, 0x24000, 0x28000, 0x2c000, 0x30000, 0x34000, 0x38000, 0x3c000, 0x3ffff};
    for (uint32_t p : regs) {
      auto r = runCase(p, 128, 1);
      printf("pitch %05x: freq %.1f peak %d cells/frame %.4f\n", p, r.freq, r.peak, r.freq * 128.0 / RATE);
    }
  }
  printf(fails ? "PROBE FAILURES: %d\n" : "PROBE OK\n", fails);
  return fails ? 1 : 0;
}
