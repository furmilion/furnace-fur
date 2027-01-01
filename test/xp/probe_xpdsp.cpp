// Probe: the assembled custom echo (xpDspExampleEcho) renders the same
// signal as the built-in generated echo program. Standalone against the
// vendored core + assembler; build as e.g.
//   g++ -O2 -std=c++17 -I src/engine/platform/sound/xp \
//     test/xp/probe_xpdsp.cpp src/engine/xpdspasm.cpp \
//     src/engine/platform/sound/xp/xp_dsp.cpp \
//     src/engine/platform/sound/xp/xp_dsp_naive.cpp -o /tmp/probe_xpdsp

#include "../../src/engine/platform/sound/xp/xp_dsp.h"
#include "../../src/engine/xpdspasm.h"

#include <cmath>
#include <cstdio>
#include <cstring>

using namespace xpLib;

static uint32_t dspWord(int io, int eram, int store, int memaddr, int op) {
  return ((uint32_t)io << 25) | ((uint32_t)(eram & 0x1ff) << 16) |
    ((uint32_t)(store & 3) << 14) | ((uint32_t)(memaddr & 0xff) << 6) | (uint32_t)(op & 0x3f);
}

static uint16_t coeff(double f) {
  long m = std::lround(f * 8192.0);
  if (m > 8191) m = 8191;
  if (m < 0) m = 0;
  return (uint16_t)m;
}

// The built-in generated echo (wrapper loadDspProgram, dspType 1 with
// delay 4416 frames, feedback byte 128, mix byte 255), slot for slot.
static void builtInEcho(uint32_t* pram, uint16_t* cram) {
  memset(pram, 0, 288 * sizeof(uint32_t));
  memset(cram, 0, 288 * sizeof(uint16_t));
  int delay = 4410; // == ms100 in the example source
  double fb = 128.0 / 255.0 * 0.98;
  double mix = 255.0 / 255.0;
  int slot = 0;
  for (int c = 0; c < 2; c++) {
    int wetCell = 2 + c, dryCell = c;
    int wOff = c * 32768, rOff = wOff + delay;
    pram[slot] = dspWord(0, 0x80 | ((rOff >> 9) & 0x7f), 0, 0, 0); slot++;
    pram[slot] = dspWord(0, rOff & 0x1ff, 1, 0x40 | wetCell, 0); slot++;
    pram[slot] = dspWord(0, 0, 0, 0, (3 << 4) | 1); cram[slot] = coeff(fb); slot++;
    pram[slot] = dspWord(0, 0, 1, 0x40 | dryCell, (3 << 4) | 9); cram[slot] = coeff(mix); slot++;
    pram[slot] = dspWord(0, 0x180 | ((wOff >> 9) & 0x7f), 0, 0, 5); slot++;
    pram[slot] = dspWord(0, wOff & 0x1ff, 0, 0, 2); slot++;
    pram[slot] = dspWord(0, 0, 3, 0x40 | dryCell, 0); slot++;
  }
  pram[slot++] = dspWord(1, 0, 0, 0, 0);
  pram[slot++] = dspWord(1, 0, 0, 0, 0);
}

struct Out {
  double burst = 0, echo1 = 0, echo2 = 0, quiet = 0;
};

static Out run(const uint32_t* pram, const uint16_t* cram) {
  Dsp dsp;
  for (int i = 0; i < 288; i++) {
    dsp.writePram(i, pram[i]);
    dsp.writeCram(i, cram[i]);
  }
  auto& er = dsp.eram();
  for (auto& w : er) w = 0;

  DspMixerFrame mf{};
  mf[0][0] = DspMixerSend{0, (int64_t)(200 * 512)}; // dryL direct
  mf[0][2] = DspMixerSend{2, (int64_t)(200 * 512)}; // wetL: the echo input

  double sBurst = 0, sE1 = 0, sE2 = 0, sQ = 0;
  int nBurst = 0, nE1 = 0, nE2 = 0, nQ = 0;
  const int delay = 4410;
  for (int frame = 0; frame < 12000; frame++) {
    DspStepRequest req{};
    req.executeProgram = true;
    req.serialInputEnabled = true;
    req.serialAudio0Config = 0;
    req.serialAudio1Config = 0;
    req.serialOutputEnabled = true;
    req.executionSlots = 256;
    req.mixerFrame = &mf;
    dsp.beginMixerFrame();
    dsp.step(req); // per-cycle deposits (no hoist: an empty summary would eat them)
    const auto& out = dsp.serialOutput(Dsp::SerialBus::a);
    size_t cnt = dsp.serialOutputCount(Dsp::SerialBus::a);
    double acc = 0;
    for (size_t i = 0; i < cnt && i < out.size(); i++) acc += std::abs((double)out[i]);
    if (cnt) acc /= (double)cnt;
    if (frame < 50) { sBurst += acc; nBurst++; }
    else if (frame >= delay && frame < delay + 100) { sE1 += acc; nE1++; }
    else if (frame >= 2 * delay && frame < 2 * delay + 100) { sE2 += acc; nE2++; }
    else if (frame >= 11000) { sQ += acc; nQ++; }
    if (frame >= 10) { mf[0][0].contribution = 0; mf[0][2].contribution = 0; }
  }
  Out o;
  o.burst = nBurst ? sBurst / nBurst : 0;
  o.echo1 = nE1 ? sE1 / nE1 : 0;
  o.echo2 = nE2 ? sE2 / nE2 : 0;
  o.quiet = nQ ? sQ / nQ : 0;
  return o;
}

int main() {
  uint32_t bP[288]; uint16_t bC[288];
  builtInEcho(bP, bC);

  XPDSPAssembly a;
  if (!xpdspAssemble(xpDspExampleEcho, a)) {
    std::printf("FAIL example does not assemble\n");
    for (const std::string& e : a.errors) std::printf("  error: %s\n", e.c_str());
    return 1;
  }
  std::printf("example steps: %d (warnings: %zu)\n", a.steps, a.warnings.size());

  Out ob = run(bP, bC);
  Out oc = run(a.pram, a.cram);
  auto rel = [](double x, double y) {
    double d = std::abs(x - y);
    double m = std::max(std::abs(x), std::abs(y));
    return m < 1e-9 ? 0.0 : d / m;
  };
  std::printf("built-in : burst %.1f echo1 %.1f echo2 %.1f quiet %.1f\n", ob.burst, ob.echo1, ob.echo2, ob.quiet);
  std::printf("custom   : burst %.1f echo1 %.1f echo2 %.1f quiet %.1f\n", oc.burst, oc.echo1, oc.echo2, oc.quiet);
  bool ok = ob.echo1 > 100 && ob.echo2 > 20 &&
    rel(ob.echo1, oc.echo1) < 0.05 && rel(ob.echo2, oc.echo2) < 0.05 && oc.quiet < ob.echo2;
  std::printf("%s\n", ok ? "PASS" : "FAIL");
  return ok ? 0 : 1;
}
