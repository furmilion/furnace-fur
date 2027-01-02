// LA32: can a partial's type be changed on the fly?
// The chip decodes both views (synth/PCM) from the same registers every slot and
// picks by r4 bit 7; phase and ramp counters are shared state. Measured here:
//   1. square -> sawtooth mid-note by flipping r4 bit 6 only (freq jumps an
//      octave up - the known saw quirk - phase/ramp untouched), then with the
//      wrapper's -1 octave pitch compensation the fundamental is restored.
//   2. synth -> PCM mid-note (r4 bit 7 + r1 pages + window): the PCM wave
//      starts at the sample matching the current oscillator phase fraction
//      (phase>>,8 & 0x7ff), pitch word 9000h gives the same 250 Hz at a
//      2048-sample loop (16 samples/frame). Ramp semantics differ: synth
//      ramp A (cutoff offset, parked at 0) is PCM wave-1 gain, so a type
//      flip with A at 0 stays silent until A is raised - no retrigger.
//   3. PCM -> synth mid-note: sound resumes at once, ramp levels carry over
//      (now read with synth meanings).
//   4. one-shot PCM that ran out: pcmEnded stays latched across type flips
//      (synth sounds, flipping back to the same one-shot window stays
//      muted) until the partial is retriggered (pitch F), or the loop bit
//      is set (advanceWindow: the read resumes when firmware sets loop).
//
//   cd test/la32 && ./build_probe_la32.sh && ./probe_switch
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
// synth partial on slot 0 (pair 0, pan 7). rampA/rampB are packed ramp words.
static void startSynth(LA32& la32, uint16_t pitch, bool saw, uint16_t rampA, uint16_t rampB) {
  writeWord(la32, 1, 0, uint16_t(0xff << 8)); // cutoff FF, pw 00
  uint16_t r4 = uint16_t((saw ? 0x40 : 0) | 7);
  writeWord(la32, 4, 0, r4);
  writeWord(la32, 3, 0, 0xf000);
  writeWord(la32, 0, 0, rampA);
  writeWord(la32, 2, 0, rampB);
  writeWord(la32, 3, 0, pitch);
}
// PCM ROM page 0: one sine cycle in 2048 samples, 14-bit log format.
static std::vector<uint8_t> makeSineRom() {
  std::vector<uint8_t> rom(1 << 20, 0);
  for (int i = 0; i < 2048; i++) {
    double m = 0.5 * sin(2 * M_PI * i / 2048.0);
    uint16_t lg = 0;
    if (fabs(m) > 1e-9) {
      double v = 0x3fff + 1024.0 * log2(fabs(m));
      lg = uint16_t(std::max(0.0, std::min(16383.0, v)));
    }
    uint8_t first = uint8_t((m < 0 ? 0x80 : 0) | ((lg >> 6) & 0x7f));
    uint8_t second = uint8_t(((lg >> 13) & 1) << 6 | (lg & 0x3f));
    rom[i * 2] = first;
    rom[i * 2 + 1] = second;
  }
  return rom;
}
static uint16_t pcmR4(bool loop) {
  // isPcm | interpolate | wave1 window (loop<<3 | size0) | wave2 window | pan 7
  return uint16_t(0x80 | 0x40 | ((loop ? 8 : 0) << 12) | (8 << 8) | 7);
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
static uint32_t rampLevel(const LA32& la32, int which) {
  return (la32.voice(0).state.rampCounter[which] >> 18) & 0xff;
}
static double maxStep(const std::vector<int32_t>& x) {
  int32_t m = 0;
  for (size_t i = 1; i < x.size(); i++) m = std::max(m, std::abs(x[i] - x[i-1]));
  return double(m);
}

int main() {
  char buf[256];
  // ============ 1. square -> saw mid-note (r4 bit 6 only) ============
  printf("1. square -> sawtooth on the fly (pitch word 9000h = 250 Hz square)\n");
  {
    LA32 la32; setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, false, rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    auto a = renderN(la32, 8192, 2000);
    double fa = measureFreq(a);
    snprintf(buf, sizeof buf, "square before: %.1f Hz rms %.1f", fa, rmsOf(a));
    check("square 250 Hz", fabs(fa - 250) < 3, buf);
    // frame-exact phase/ramp continuity across the flip
    la32.renderSample();
    uint32_t phase0 = la32.voice(0).state.phase;
    uint32_t lvlB0 = rampLevel(la32, 1);
    writeWord(la32, 4, 0, uint16_t(0x40 | 7)); // saw bit only
    la32.renderSample();
    uint32_t phase1 = la32.voice(0).state.phase;
    uint32_t dPhase = (phase1 - phase0) & 0x3ffffff;
    snprintf(buf, sizeof buf, "phase delta across flip = %u (expect 4096), rampB level %u -> %u",
             dPhase, lvlB0, rampLevel(la32, 1));
    check("no retrigger: phase+ramps untouched", dPhase == 4096 && rampLevel(la32, 1) == lvlB0, buf);
    auto b = renderN(la32, 8192);
    double fb = measureFreq(b);
    snprintf(buf, sizeof buf, "saw same word: %.1f Hz rms %.1f (known octave-up quirk)", fb, rmsOf(b));
    check("saw same word rings ~500 Hz", fabs(fb - 500) < 6, buf);
    writeWord(la32, 3, 0, 0x8000); // wrapper compensation -1 octave
    auto c = renderN(la32, 8192);
    double fc = measureFreq(c);
    snprintf(buf, sizeof buf, "saw compensated 8000h: %.1f Hz rms %.1f", fc, rmsOf(c));
    check("compensated saw back at 250 Hz", fabs(fc - 250) < 3, buf);
  }

  // ============ 2a. synth -> PCM, ramp A pre-raised ============
  printf("2a. synth -> PCM on the fly (ramp A already at D0, pitch 9000h)\n");
  {
    LA32 la32; la32.setPcmRom(makeSineRom()); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, false, rampWord(0xd0, false, 0x7f), rampWord(0xd0, false, 0x7f));
    auto a = renderN(la32, 8192, 2000);
    snprintf(buf, sizeof buf, "square before: %.1f Hz rms %.1f", measureFreq(a), rmsOf(a));
    check("square 250 Hz", fabs(measureFreq(a) - 250) < 3, buf);
    // wait for a frame whose next PCM index sits on a clear sine region
    uint32_t phase0 = 0; int32_t firstPcm = 0; bool flipped = false;
    for (int tries = 0; tries < 100000 && !flipped; tries++) {
      la32.renderSample();
      uint32_t phNext = la32.voice(0).state.phase + 4096; // next slot0 visit
      uint32_t idx = (phNext >> 8) & 0x7ff;
      double s = sin(2 * M_PI * idx / 2048.0);
      if (s > 0.5) {
        phase0 = la32.voice(0).state.phase;
        writeWord(la32, 1, 0, 0x0000); // PCM pages 0/0
        writeWord(la32, 4, 0, pcmR4(true));
        la32.renderSample();
        firstPcm = la32.slotOutputs()[0][0] + la32.slotOutputs()[0][1];
        uint32_t idxReal = ((la32.voice(0).state.phase >> 8) & 0x7ff);
        snprintf(buf, sizeof buf,
                 "phase before flip %08Xh -> PCM idx %u (predicted %u), first PCM slot sum %d (sine sign +)",
                 phase0, idxReal, idx, firstPcm);
        check("PCM starts at phase-matching sample", idxReal == idx && firstPcm > 0, buf);
        flipped = true;
      }
    }
    check("found switch frame", flipped, "");
    auto b = renderN(la32, 8192);
    double fb = measureFreq(b);
    snprintf(buf, sizeof buf, "PCM sine: %.1f Hz rms %.1f maxstep %.1f (levels A/B %u/%u)",
             fb, rmsOf(b), maxStep(b), rampLevel(la32, 0), rampLevel(la32, 1));
    check("PCM loop 250 Hz, sounding", fabs(fb - 250) < 3 && rmsOf(b) > 100, buf);

    // ============ 3. PCM -> synth mid-note ============
    printf("3. PCM -> synth on the fly\n");
    uint32_t lvlA0 = rampLevel(la32, 0), lvlB0 = rampLevel(la32, 1);
    writeWord(la32, 1, 0, uint16_t(0xff << 8));
    writeWord(la32, 4, 0, uint16_t(7)); // synth square
    auto c = renderN(la32, 8192);
    double fc = measureFreq(c);
    snprintf(buf, sizeof buf, "square again: %.1f Hz rms %.1f (ramp levels %u/%u -> %u/%u)",
             fc, rmsOf(c), lvlA0, lvlB0, rampLevel(la32, 0), rampLevel(la32, 1));
    check("synth resumes 250 Hz", fabs(fc - 250) < 3 && rmsOf(c) > 100, buf);
  }

  // ============ 2b. synth -> PCM with ramp A parked at 0 ============
  printf("2b. type flip with synth-style ramps (A=0): PCM gain1 is ramp A\n");
  {
    LA32 la32; la32.setPcmRom(makeSineRom()); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    startSynth(la32, 0x9000, false, rampWord(0, false, 0), rampWord(0xd0, false, 0x7f));
    renderN(la32, 4096, 2000);
    writeWord(la32, 1, 0, 0x0000);
    writeWord(la32, 4, 0, pcmR4(true));
    // skip>0 flushes the chip's one-frame bus pipeline (the first frame returned
    // after a flip still holds the previous frame's summing)
    auto b = renderN(la32, 8192, 1000);
    snprintf(buf, sizeof buf, "PCM right after flip (A=0): rms %.1f freq %.1f", rmsOf(b), measureFreq(b));
    check("silent: ramp A is the PCM wave-1 gain", rmsOf(b) < 1.0, buf);
    writeWord(la32, 0, 0, rampWord(0xd0, false, 0x7f)); // raise A, no pitch-F retrigger
    auto c = renderN(la32, 8192, 2000);
    double fc = measureFreq(c);
    snprintf(buf, sizeof buf, "after raising A (no retrigger): %.1f Hz rms %.1f", fc, rmsOf(c));
    check("PCM sounds once A is raised", fabs(fc - 250) < 3 && rmsOf(c) > 100, buf);
  }

  // ============ 4. one-shot ended latch ============
  printf("4. one-shot PCM end latch across type flips\n");
  {
    LA32 la32; la32.setPcmRom(makeSineRom()); la32.write(0x1c1, 0x40);
    setupGroups(la32); silenceAll(la32);
    writeWord(la32, 1, 0, 0x0000);
    writeWord(la32, 4, 0, pcmR4(false)); // one-shot window
    writeWord(la32, 3, 0, 0xf000);
    writeWord(la32, 0, 0, rampWord(0xd0, false, 0x7f));
    writeWord(la32, 2, 0, rampWord(0xd0, false, 0x7f));
    writeWord(la32, 3, 0, 0x9000);
    auto a = renderN(la32, 2000, 500); // window ends ~128 frames after phase start
    bool ended = la32.voice(0).state.pcmEnded[0];
    snprintf(buf, sizeof buf, "after window: rms %.1f pcmEnded[0]=%d", rmsOf(a), ended ? 1 : 0);
    check("one-shot ended and muted", rmsOf(a) < 1.0 && ended, buf);
    // flip to synth: sounds again
    writeWord(la32, 1, 0, uint16_t(0xff << 8));
    writeWord(la32, 4, 0, uint16_t(7));
    auto b = renderN(la32, 4096);
    snprintf(buf, sizeof buf, "as synth square: %.1f Hz rms %.1f (pcmEnded still %d)",
             measureFreq(b), rmsOf(b), la32.voice(0).state.pcmEnded[0] ? 1 : 0);
    check("synth sounds after flip", fabs(measureFreq(b) - 250) < 3 && rmsOf(b) > 100, buf);
    // flip back to the same one-shot PCM: still muted
    writeWord(la32, 1, 0, 0x0000);
    writeWord(la32, 4, 0, pcmR4(false));
    auto c = renderN(la32, 4096, 1000);
    snprintf(buf, sizeof buf, "back to same one-shot PCM: rms %.1f pcmEnded[0]=%d",
             rmsOf(c), la32.voice(0).state.pcmEnded[0] ? 1 : 0);
    check("still muted: ended latch survives flips", rmsOf(c) < 1.0, buf);
    // set the loop bit: read resumes immediately (advanceWindow)
    writeWord(la32, 4, 0, pcmR4(true));
    auto d = renderN(la32, 4096, 1000);
    snprintf(buf, sizeof buf, "loop bit set: %.1f Hz rms %.1f", measureFreq(d), rmsOf(d));
    check("loop bit resumes the read", fabs(measureFreq(d) - 250) < 3 && rmsOf(d) > 100, buf);
    // retrigger path: pitch F clears ended+phase, pitch back plays from start
    writeWord(la32, 4, 0, pcmR4(false));
    writeWord(la32, 3, 0, 0xf000);
    renderN(la32, 100);
    writeWord(la32, 3, 0, 0x9000);
    auto e = renderN(la32, 120); // inside the window pass (ends at frame 128), attack done ~114
    snprintf(buf, sizeof buf, "after retrigger: rms %.1f pcmEnded[0]=%d",
             rmsOf(e), la32.voice(0).state.pcmEnded[0] ? 1 : 0);
    check("retrigger (pitch F) restarts the one-shot", rmsOf(e) > 50 && !la32.voice(0).state.pcmEnded[0], buf);
  }

  printf("\n%s\n", fails ? "FAILURES PRESENT" : "ALL PASS");
  return fails ? 1 : 0;
}
