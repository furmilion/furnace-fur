/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2026 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

/* Roland XP PCM platform.
 *
 * The chip (gearmulator core in sound/xp/, GPL-3.0) is the 64-voice
 * XP wave engine of the SC-88/XV/JV-x080 family, clocked one frame
 * per output sample at 44100 Hz: engines render one sample per
 * renderSample() call, so the chip rate is 44100 Hz and one Furnace
 * channel is one XP voice. The interpolation ROM image is shared
 * with GP/LP (../gp/pcmInterpolation.h). The effects DSP runs the
 * naive interpreter (the JIT back ends are stubbed out in
 * sound/xp/xp_dsp_jit.h); audio leaves the chip on serial bus A.
 *
 * Samples are packed into a 128 MiB wave ROM. The default format is
 * the chip's LDPCM byte format (sign-magnitude exponent/mantissa,
 * the LP law scaled by 64 - see the LP platform for the measured
 * law and the greedy exact-predictor encoder, reused here):
 *   delta = sign * (shift ? (0x10 + mantissa) << (shift - 1) : mantissa)
 * Samples stored as FCE-DPCM (depth 17) instead use the chip's
 * native format: one signed mantissa byte per cell with
 * delta = mantissa << exponent, one exponent nibble per 16 cells
 * (see renderSamples for the ROM slot layout the core expects).
 * The chip accumulator is 18 bit and integrates deltas across the
 * loop wrap without ever resetting, so a loop is only seamless
 * when its deltas sum to exactly zero: wrap bytes appended after
 * the loop region walk the predictor back to the loop-entry value
 * (the LP anchor idea, made exact). The predictor itself is kept
 * inside +-2047 (the accumulator is pred << 6; past that the
 * 18-bit register sign-flips and the voice clicks at full scale).
 * One-shots end with loop == end after a decay tail that walks the
 * predictor to zero (the producer stalls on the last, zero-delta
 * cell); the wrapper also polls the fetch pointer and snaps the
 * amp to zero at the end, so no DC drone trails the sample.
 *
 * Pitch: the pitch register (18 bit) decodes to a phase increment:
 * cells per frame = increment / 65536, with the mantissa sweeping
 * 131072..262144 per octave band and the top nibble selecting the
 * octave shift. writePitch inverts that law from the note frequency
 * (the sample plays at its center rate at note 108, scaled by the
 * note frequency ratio - the same convention as the other sample
 * platforms). The sample map's freq column drives the sounding
 * pitch independently of the pattern note (sampleNoteDelta).
 *
 * Envelopes: one chip amp ramp per voice (destination + log ramp
 * registers). The instrument chain is sequenced by polling the amp
 * current once per rendered sample: a stage completes when the
 * current reaches its target (rate 0xff snaps on programming,
 * rate 0 holds). The rate byte maps onto the chip's (interval,
 * rate) fields by inverting its measured exponential time law.
 * The TVA gain smoothing (an eighth of the gap per frame) adds a
 * sub-millisecond softening on top, as on hardware.
 *
 * Volume: the level byte maps linearly onto the amp target
 * (combined amp = (amp >> 3) * (ampMod >> 4) >> 8 with a fixed
 * ampMod; full level = unity TVA gain). A volume change reprograms
 * the running stage at the fastest non-snap rate - the same
 * compromise as the LP/LA32 platforms.
 *
 * Note-off vs note release (same rule as GP/LA32/LP):
 *   OFF (plain key-off) - the voice is parked dead at once.
 *   === (note release)  - runs the instrument's release chain, then
 *                         parks the voice.
 * The DSP program is a two-word passthrough (ioCtrl=1 slots emit
 * mixer-bank words 0/1 on bus A); every voice sends A->0, B->1 at
 * unity level, so L/R are the plain voice sums. Channel mute gates
 * the voice's envelope target instead of the mix (the bus mix
 * cannot be unmixed).
 */

// this file skips the project PCH (see CMakeLists.txt), so headers
// the PCH normally provides have to be included explicitly, and
// before the engine headers that rely on them
#include <climits>
#include "xp.h"
#include "../xpdspasm.h"
#include "../engine.h"
#include "../../ta-log.h"
#include <string.h>
#include <math.h>

#define XP_RATE 44100
#define XP_CHANS 64
// Wave ROM: 128 MiB across 8 chip-selects of 16 MiB each - the
// chip's full address space (8 CS x 16 banks x 1 MiB, four times
// the SC-8850's 32 MiB board). One bank window is 1 MiB; a sample
// never crosses a bank boundary. Slices of the single pcmRom
// buffer are mapped per chip-select.
#define XP_ROM_SIZE 0x8000000
#define XP_BANK_SIZE 0x100000
#define XP_CS_SIZE 0x1000000
#define XP_CS_COUNT 8
// Every bank reserves its first 32 KiB for the delta-scalar
// (exponent) table - the GP bank layout: the FCE fetch reads the
// exponent nibble for the 16-cell block at B from byte (B>>5) of
// the same bank (high nibble when bit 4 of B is set), and sample
// streams of either format live at [XP_BANK_DATA_BASE, XP_BANK_SIZE).
#define XP_BANK_DATA_BASE 0x8000
#define XP_EXP_BASE 0x400
// zeroed region used as the shared silent sample (delta 0 bytes)
static const int XP_SILENT_POS = 0x200; // inside the reserved head of bank 0 (never written)
static const int XP_PACK_START = XP_BANK_DATA_BASE;

// the fully-open TVF-F coefficient (level 255): Chamberlin f ~0.85
// in Q19, stable with mild presence (measured in
// test/xp/probe_xp.cpp). tvfFForLevel maps level 255 here; the
// parked positions are the instrument's initial TVF levels
// (255 / 72 by default, those same values encoded).
#define XP_OPEN_TVF_COEF 446096
// fixed amp modulator for the product combine law; see ampForLevel
static const uint32_t XP_AMP_MOD = 0x1fff0;
// output staging: the 24-bit bus words are shifted down by this
// much (a full-scale predictor peaks at +-65504 core units on the
// bus; a +-28000 sine lands ~+-7000 after the render pipeline,
// LP-comparable; calibrated in test/xp/chkxp.py)
#define XP_OUT_SHIFT 2

// --- envelope rate byte -> chip (interval, rate) --------------------------
// The chip log ramp closes rate/8192 of the remaining distance per
// service; amp services happen every 2 frames (interval 0), every
// 16 (interval 1), 64 (2) or 256 (3). Time to 99% of the target is
// ~4.605*8192/rate services. Rate byte b targets
// T(b) = 44100 * 2^((32-b)/16) frames (b=0x20 -> ~1 s, like LP).
struct XPRateEntry {
  uint8_t interval;
  uint16_t rate;
};
static XPRateEntry xpRateTable[256];
static XPRateEntry xpRateTableAmpLin[256];
// the slow families (pitch, TVF-F, TVF-Q, amp-mod) are serviced on
// the slow counter: at interval 0 a service lands every 8 frames
// (one slot in eight), then every 64/256/1024 frames - four times
// the amp family's service periods, hence a second table with the
// same T99 law.
static XPRateEntry xpRateTableSlow[256];
static XPRateEntry xpRateTableSlowLin[256];
static bool xpRateTableInit = false;

// fill one rate table. servicesNumerator is the number of services
// a ramp needs to cross the full range at rate field r (times r):
// the log curve needs 4.605*8192/r services to reach 99% (the
// exponential law), the linear curve 8192/r to cover the distance
// at constant velocity (the captured step moves diff*r/8192 per
// service after its final halving) - so both tables hit the same
// nominal T99 per rate byte (full-range). The linear tables use a
// best-fit interval search: first-fit undershoots badly once the
// rate field floors at 1 (the linear numerator is ~4.6x smaller).
static void xpFillRateTable(XPRateEntry* table, const int* framesPerService, double servicesNumerator, bool bestFit) {
  for (int b = 0; b < 256; b++) {
    double tFrames = 44100.0 * pow(2.0, (32.0 - (double)b) / 16.0);
    if (tFrames < 120.0) tFrames = 120.0;
    if (tFrames > 44100.0 * 64.0) tFrames = 44100.0 * 64.0;
    int interval = 3;
    long rate12 = 1;
    if (bestFit) {
      double bestErr = 1e100;
      for (int iv = 0; iv < 4; iv++) {
        double services = tFrames / (double)framesPerService[iv];
        long r = lround(servicesNumerator / services);
        if (r < 1) r = 1;
        if (r > 4095) r = 4095;
        double achieved = servicesNumerator / (double)r * (double)framesPerService[iv];
        double err = fabs(achieved - tFrames);
        if (err < bestErr) {
          bestErr = err;
          interval = iv;
          rate12 = r;
        }
      }
    } else {
      for (int iv = 0; iv < 4; iv++) {
        double services = tFrames / (double)framesPerService[iv];
        long r = lround(servicesNumerator / services);
        if (r < 1) r = 1;
        interval = iv;
        rate12 = r;
        if (r <= 4095) break;
        rate12 = 4095;
      }
    }
    table[b].interval = (uint8_t)interval;
    table[b].rate = (uint16_t)rate12;
  }
}

static void xpInitRateTable() {
  if (xpRateTableInit) return;
  static const int ampFramesPerService[4] = {2, 16, 64, 256};
  static const int slowFramesPerService[4] = {8, 64, 256, 1024};
  xpFillRateTable(xpRateTable, ampFramesPerService, 4.605 * 8192.0, false);
  xpFillRateTable(xpRateTableAmpLin, ampFramesPerService, 8192.0, true);
  xpFillRateTable(xpRateTableSlow, slowFramesPerService, 4.605 * 8192.0, false);
  xpFillRateTable(xpRateTableSlowLin, slowFramesPerService, 8192.0, true);
  xpRateTableInit = true;
}

void DivPlatformXP::rateForByte(int byte, bool slow, bool linear, unsigned char& interval, unsigned short& rate) {
  if (byte < 0) byte = 0;
  if (byte > 255) byte = 255;
  xpInitRateTable();
  const XPRateEntry& e = slow ? (linear ? xpRateTableSlowLin[byte] : xpRateTableSlow[byte])
                              : (linear ? xpRateTableAmpLin[byte] : xpRateTable[byte]);
  interval = e.interval;
  rate = e.rate;
}

// ramp control-word curve bits (bits 14-15): 0 = exponential,
// 0x04000 = linear. The amp trunk (curve 2 on write) reads back as
// curve 3 (0x0c000) plus the entry-pending flag - armed below
// exactly like the core's host-write path.
static const uint32_t XP_CURVE_LINEAR = 0x04000;
static const uint32_t XP_CURVE_TRUNK = 0x0c000;

// --- chip statics ---------------------------------------------------------

// --- effects DSP program builder -------------------------------------------
// The DSP is a programmable microcoded processor: 288 PRAM slots (256
// run per frame), each a 28-bit word (ioCtrl | eram | store | memaddr |
// op) with a parallel 16-bit CRAM coefficient/immediate. We assemble
// small static programs (no branches) here and load them through the
// host registers, exactly like the firmware loads its effect programs.
// The mixer deposits the voice sends into the IRAM1/2 ping-pong cells;
// a program reads the processing bank (the previous frame's deposits)
// at memaddr 0x40+cell, computes, and writes its results back there
// for the ioCtrl emit slots. ERAM is a 64K-word delay memory addressed
// relative to eramPos, which steps back one word per frame while the
// program runs: reading at writeOffset+delay returns the value written
// `delay` frames ago.
static uint32_t xpDspWord(int io, int eram, int store, int memaddr, int op) {
  return ((uint32_t)io << 25) | ((uint32_t)(eram & 0x1ff) << 16) |
    ((uint32_t)(store & 3) << 14) | ((uint32_t)(memaddr & 0xff) << 6) | (uint32_t)(op & 0x3f);
}

// CRAM coefficient for a multiply fraction f in [0,1): a primary
// multiply computes sat29(input * sext14(cram) / 8192) (shift bits 0).
static uint16_t xpDspCoeff(double f) {
  long m = lround(f * 8192.0);
  if (m > 8191) m = 8191;
  if (m < 0) m = 0;
  return (uint16_t)m;
}

void DivPlatformXP::loadDspProgram() {
  uint32_t pram[288] = {};
  uint16_t cram[288] = {};
  if (dspType >= 2 && dspCustomOk && dspCustomSlot == dspType - 2) {
    // the assembled custom program (see reloadDSP): load it as-is;
    // the delay memory restarts silent, as with the generated ones
    for (int i = 0; i < 288; i++) {
      xp->hostWrite((uint16_t)(0x3400 + i * 4), (uint16_t)(dspCustomPram[i] >> 16));
      xp->hostWrite((uint16_t)(0x3400 + i * 4 + 2), (uint16_t)(dspCustomPram[i] & 0xffff));
      xp->hostWrite((uint16_t)(0x2c00 + i * 2), dspCustomCram[i]);
    }
    auto& eram = xp->dsp().eram();
    memset(eram.data(), 0, eram.size() * sizeof(uint32_t));
    return;
  }
  if (dspType == 1) {
    // stereo echo. per channel: read the delayed sample from ERAM,
    // write wet-input + feedback*delayed back into the ring, and form
    // dry + mix*delayed into the output cell; then emit cells 0,1.
    // (multiplies issued this slot land in the result latch next
    // slot; ERAM reads land two slots after the access word; slot
    // stores write the pre-slot accumulator - the sequence below
    // accounts for all three)
    int delay = 64 + dspTimeByte * 128; // frames, ~1.5 ms .. 741 ms
    double fb = (double)dspFeedbackByte / 255.0 * 0.98;
    double mix = (double)dspMixByte / 255.0;
    int slot = 0;
    for (int c = 0; c < 2; c++) {
      int wetCell = 2 + c, dryCell = c;
      int wOff = c * 32768;
      int rOff = wOff + delay;
      // arm the two-word ERAM read (eram bits 8:7 = 01, high offset)
      pram[slot] = xpDspWord(0, 0x80 | ((rOff >> 9) & 0x7f), 0, 0, 0); slot++;
      // access the read (low offset); latch the wet input
      pram[slot] = xpDspWord(0, rOff & 0x1ff, 1, 0x40 | wetCell, 0); slot++;
      // issue the feedback multiply on the ERAM read latch, hold acc
      pram[slot] = xpDspWord(0, 0, 0, 0, (3 << 4) | 1); cram[slot] = xpDspCoeff(fb); slot++;
      // acc = wet + feedback*delayed; issue the wet multiply; latch dry
      pram[slot] = xpDspWord(0, 0, 1, 0x40 | dryCell, (3 << 4) | 9); cram[slot] = xpDspCoeff(mix); slot++;
      // arm the ERAM write (bits 8:7 = 11: capture accumulator); acc = mix*delayed
      pram[slot] = xpDspWord(0, 0x180 | ((wOff >> 9) & 0x7f), 0, 0, 5); slot++;
      // access the write; acc = dry + mix*delayed
      pram[slot] = xpDspWord(0, wOff & 0x1ff, 0, 0, 2); slot++;
      // store the output into the processing-bank dry cell
      pram[slot] = xpDspWord(0, 0, 3, 0x40 | dryCell, 0); slot++;
    }
    pram[slot++] = xpDspWord(1, 0, 0, 0, 0); // emit cell 0 (L) on bus A
    pram[slot++] = xpDspWord(1, 0, 0, 0, 0); // emit cell 1 (R) on bus A
  } else {
    // bypass: emit the dry sums (cells 0,1) directly
    pram[0] = xpDspWord(1, 0, 0, 0, 0);
    pram[1] = xpDspWord(1, 0, 0, 0, 0);
  }
  for (int i = 0; i < 288; i++) {
    xp->hostWrite((uint16_t)(0x3400 + i * 4), (uint16_t)(pram[i] >> 16));
    xp->hostWrite((uint16_t)(0x3400 + i * 4 + 2), (uint16_t)(pram[i] & 0xffff));
    xp->hostWrite((uint16_t)(0x2c00 + i * 2), cram[i]);
  }
  // the delay memory restarts silent (no stale tails from a previous
  // program or parameter set)
  auto& eram = xp->dsp().eram();
  memset(eram.data(), 0, eram.size() * sizeof(uint32_t));
}

bool DivPlatformXP::reloadDSP(int slot) {
  if (slot < 0) slot = 0;
  if (slot > 253) slot = 253;
  dspLastErrors.clear();
  dspLastWarnings.clear();
  dspCustomOk = false;
  dspCustomSteps = 0;
  dspCustomSlot = slot;
  memset(dspCustomPram, 0, sizeof(dspCustomPram));
  memset(dspCustomCram, 0, sizeof(dspCustomCram));
  const String& source = parent->song.xpDspSources[slot];
  if (source.empty()) {
    if (dspType >= 2 && dspType - 2 == slot) loadDspProgram();
    return true;
  }
  XPDSPAssembly asmOut;
  bool ok = xpdspAssemble(source, asmOut);
  dspLastErrors = asmOut.errors;
  dspLastWarnings = asmOut.warnings;
  if (ok) {
    memcpy(dspCustomPram, asmOut.pram, sizeof(dspCustomPram));
    memcpy(dspCustomCram, asmOut.cram, sizeof(dspCustomCram));
    dspCustomSteps = asmOut.steps;
    dspCustomOk = true;
  }
  if (dspType >= 2 && dspType - 2 == slot) loadDspProgram();
  return ok;
}

void DivPlatformXP::applySends(int ch) {
  auto& v = xp->state().voices[ch];
  // mixer level field: (output * level) / 512, so a send byte maps
  // to field = byte*2 (255 = 510, just under unity)
  v.mixer_3a00[2] = (uint16_t)(((chan[ch].sendC & 255) << 7) | 2);
  v.mixer_3a00[3] = (uint16_t)(((chan[ch].sendD & 255) << 7) | 3);
}

void DivPlatformXP::initChipStatics() {
  memset(relMask, 0, sizeof(relMask));
  // the effects DSP program (bypass by default; pattern effects
  // 30xx-33xx select and parameterize it - see loadDspProgram)
  loadDspProgram();
  xp->hostWrite(0x3916, 7); // dspControl: program run + serial in/out
  // every voice: mixer sends A->0, B->1 at unity level (512 = 1.0
  // in the mixer product law), C->2, D->3 silent until key-on
  // applies the instrument/pattern send levels; ampMod held constant
  for (int i = 0; i < XP_CHANS; i++) {
    auto& v = xp->state().voices[i];
    v.mixer_3a00 = {(uint16_t)(512 << 6 | 0), (uint16_t)(512 << 6 | 1),
      (uint16_t)(0 << 6 | 2), (uint16_t)(0 << 6 | 3)};
    v.ampModCurrent_1d00 = XP_AMP_MOD;
    v.ampModDestination_1400 = XP_AMP_MOD;
    v.ampModRamp_1900 = 0x20000;
  }
}

void DivPlatformXP::releaseMaskWrite(int ch, bool launch) {
  int word = ch >> 4;
  if (launch) {
    relMask[word] |= (uint16_t)(1 << (ch & 15));
  } else {
    relMask[word] &= (uint16_t)~(1 << (ch & 15));
  }
  xp->hostWrite((uint16_t)(0x3900 + word * 2), relMask[word]);
  if (launch) {
    // the commit (shadow -> released + preload) happens on a read
    // of the reset register, like the firmware's poll
    xp->hostRead(0x3900);
  }
}

void DivPlatformXP::parkVoice(int ch) {
  releaseMaskWrite(ch, false);
}

// --- envelope -------------------------------------------------------------

int DivPlatformXP::ampForLevel(int level, int outVol) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  if (outVol < 0) outVol = 0;
  if (outVol > 255) outVol = 255;
  // combined amp = ((amp >> 3) * (XP_AMP_MOD >> 4)) >> 8; unity TVA
  // gain is combined == 0x80000. solve for amp and round to even
  // (the amp ramp services in quanta of 1, destination bit 0 is the
  // ramp acknowledge flag and must stay clear)
  double combined = 524288.0 * ((double)level / 255.0) * ((double)outVol / 255.0);
  long amp = lround(combined * 256.0 / (double)(XP_AMP_MOD >> 4));
  amp <<= 3;
  if (amp > 0x3fffe) amp = 0x3fffe;
  if (amp < 0) amp = 0;
  return (int)(amp & ~1L);
}

// program one amp ramp stage. does not touch stageActive (callers
// own it, LA32-style: a volume rescale must not resurrect a held
// stage into the sequencer)
void DivPlatformXP::programEnv(int ch, int rawLevel, int rate, int curve) {
  if (rawLevel < 0) rawLevel = 0;
  if (rawLevel > 255) rawLevel = 255;
  if (rate < 0) rate = 0;
  if (rate > 255) rate = 255;
  if (curve < 0) curve = 0;
  if (curve > 2) curve = 2;
  int level = chan[ch].gated ? 0 : rawLevel;
  int tgt = ampForLevel(level, chan[ch].outVol);
  auto& v = xp->state().voices[ch];
  int cur = (int)(v.ampCurrent_1e00 & ~1u);
  // the trunk curve decays to zero whatever the level byte says
  // (the hardware entry rewrites the destination to half the
  // current value); arrival is tested on (current >> 1) == 0 in
  // stepEnvelopes, so the stored target is zeroed with it
  bool trunk = (curve >= 2 && rate != 0 && rate != 255);
  chan[ch].curLevel = rawLevel;
  chan[ch].curRate = rate;
  chan[ch].curCurve = curve;
  chan[ch].curTargetAmp = trunk ? 0 : tgt;
  chan[ch].rampDir = tgt > cur ? 1 : (tgt < cur ? -1 : 0);
  chan[ch].lastOutVol = chan[ch].outVol;
  if (rate == 0) {
    // hold: destination is ignored while the ramp is held
    v.ampDestination_1500 = (uint32_t)tgt;
    v.ampRamp_1a00 = 0x20000;
    v.runtimeCache.ampCurve2EntryPending = false;
  } else if (rate == 255) {
    // snap
    v.ampCurrent_1e00 = (uint32_t)tgt;
    v.ampDestination_1500 = (uint32_t)tgt;
    v.ampRamp_1a00 = 0x20000;
    v.runtimeCache.ampCurve2EntryPending = false;
  } else if (trunk) {
    xpInitRateTable();
    v.ampDestination_1500 = (uint32_t)tgt;
    v.ampRamp_1a00 = (uint32_t)xpRateTable[rate].rate |
      ((uint32_t)xpRateTable[rate].interval << 12) | XP_CURVE_TRUNK;
    // arm the trunk entry exactly like the host-write path: the
    // next amp slot rewrites the destination to half the current
    // value (and zeroes the velocity accumulator on a service
    // slot), then the integrator decays to zero
    v.runtimeCache.ampCurve2EntryPending = true;
  } else if (curve == 1) {
    xpInitRateTable();
    v.ampDestination_1500 = (uint32_t)tgt;
    v.ampRamp_1a00 = (uint32_t)xpRateTableAmpLin[rate].rate |
      ((uint32_t)xpRateTableAmpLin[rate].interval << 12) | XP_CURVE_LINEAR;
    v.runtimeCache.ampCurve2EntryPending = false;
  } else {
    xpInitRateTable();
    v.ampDestination_1500 = (uint32_t)tgt;
    v.ampRamp_1a00 = (uint32_t)xpRateTable[rate].rate |
      ((uint32_t)xpRateTable[rate].interval << 12);
    v.runtimeCache.ampCurve2EntryPending = false;
  }
}

void DivPlatformXP::programStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = chan[ch].inRelease ? ins->xp.rel : ins->xp.vol;
  int& pos = chan[ch].inRelease ? chan[ch].relPos : chan[ch].volPos;
  if (env.point.empty()) {
    holdStage(ch);
    return;
  }
  if (pos < 0 || pos >= (int)env.point.size()) pos = (int)env.point.size() - 1;
  const DivInstrumentXPPoint& p = env.point[pos];
  programEnv(ch, p.level, p.rate, p.curve);
  chan[ch].stageActive = chan[ch].curRate != 0;
}

// chain finished outside release: freeze the amp where it is
// (held ramp; the destination is ignored while held)
void DivPlatformXP::holdStage(int ch) {
  chan[ch].stageActive = false;
  chan[ch].curRate = 0;
  auto& v = xp->state().voices[ch];
  v.ampDestination_1500 = (uint32_t)chan[ch].curTargetAmp;
  v.ampRamp_1a00 = 0x20000;
  v.runtimeCache.ampCurve2EntryPending = false;
}

void DivPlatformXP::advanceStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = chan[ch].inRelease ? ins->xp.rel : ins->xp.vol;
  int& pos = chan[ch].inRelease ? chan[ch].relPos : chan[ch].volPos;
  bool done = true;
  if (!env.point.empty()) {
    if (pos + 1 < (int)env.point.size()) {
      pos++;
      done = false;
    } else if (env.loopEnd != 255 && env.loopEnd < (int)env.point.size() &&
               env.loopStart <= env.loopEnd && env.loopStart < (int)env.point.size()) {
      pos = env.loopStart;
      done = false;
    }
  }
  if (done) {
    if (chan[ch].inRelease) {
      // release finished: park the voice
      chan[ch].inRelease = false;
      chan[ch].stageActive = false;
      chan[ch].curLevel = -1;
      chan[ch].curRate = -1;
      chan[ch].voiceOn = false;
      parkVoice(ch);
    } else {
      holdStage(ch);
    }
    return;
  }
  programStage(ch);
}

// per-sample envelope sequencer (runs right after each xp->step())
void DivPlatformXP::stepEnvelopes() {
  for (int i = 0; i < XP_CHANS; i++) {
    if (!chan[i].voiceOn) continue;
    chan[i].noteAge++;
    auto& v = xp->state().voices[i];
    // one-shot end: the fetch pointer has reached the stalled end
    // cell - snap the amp to zero so the voice settles silent
    // instead of droning on the repeated last cell. the age guard
    // keeps tiny samples from muting during their own preload.
    if (chan[i].oneShot && chan[i].noteAge > 4 &&
        (int)(v.sampleCurrent_0100 & 0xfffff) >= chan[i].endCell) {
      v.ampCurrent_1e00 = 0;
      v.ampDestination_1500 = 0;
      v.ampRamp_1a00 = 0x20000;
      chan[i].voiceOn = false;
      chan[i].stageActive = false;
      chan[i].curLevel = -1;
      chan[i].curRate = -1;
      chan[i].pitchActive = false;
      chan[i].curPitchLevel = -1;
      chan[i].curPitchRate = -1;
      chan[i].tvfFActive = false;
      chan[i].tvfQActive = false;
      chan[i].ampModActive = false;
      continue;
    }
    if (chan[i].stageActive) {
      bool arrived;
      if (chan[i].curCurve >= 2) {
        // trunk stage: complete when the half-value reaches zero -
        // the hardware's own terminal test for the trunk curve
        arrived = ((v.ampCurrent_1e00 >> 1) == 0);
      } else {
        int cur = (int)(v.ampCurrent_1e00 & ~1u);
        int tgt = chan[i].curTargetAmp;
        arrived = chan[i].rampDir > 0 ? (cur >= tgt) :
          (chan[i].rampDir < 0 ? (cur <= tgt) : (cur == tgt));
      }
      if (arrived) {
        advanceStage(i);
      }
    }
    if (chan[i].pitchActive) {
      int cur = (int)(v.pitchCurrent_1b00 & ~1u);
      int tgt = chan[i].curPitchTarget;
      bool arrived = chan[i].pitchDir > 0 ? (cur >= tgt) :
        (chan[i].pitchDir < 0 ? (cur <= tgt) : (cur == tgt));
      if (arrived) {
        advancePitchStage(i);
      }
    }
    if (chan[i].tvfFActive) {
      int cur = (int)(v.tvfFCurrent_1c00 & ~1u);
      int tgt = chan[i].curTvfFTarget;
      bool arrived = chan[i].tvfFDir > 0 ? (cur >= tgt) :
        (chan[i].tvfFDir < 0 ? (cur <= tgt) : (cur == tgt));
      if (arrived) {
        advanceTvfFStage(i);
      }
    }
    if (chan[i].tvfQActive) {
      // TVF-Q currents can sit 2 units off the (multiple-of-4)
      // target in the log ramp's quantum-4 correction; the
      // direction-crossing test handles that (equality would hang)
      int cur = (int)(v.tvfQCurrent_2100 & ~3u);
      int tgt = chan[i].curTvfQTarget;
      bool arrived = chan[i].tvfQDir > 0 ? (cur >= tgt) :
        (chan[i].tvfQDir < 0 ? (cur <= tgt) : (cur == tgt));
      if (arrived) {
        advanceTvfQStage(i);
      }
    }
    if (chan[i].ampModActive) {
      int cur = (int)(v.ampModCurrent_1d00 & ~1u);
      int tgt = chan[i].curAmpModTarget;
      bool arrived = chan[i].ampModDir > 0 ? (cur >= tgt) :
        (chan[i].ampModDir < 0 ? (cur <= tgt) : (cur == tgt));
      if (arrived) {
        advanceAmpModStage(i);
      }
    }
  }
}

// the channel volume moved: reprogram the running stage onto the
// rescaled target (fast rate 0x7f; a snap stage stays a snap). a
// rate-0 hold drifts to the new level without becoming sequenced
// (stageActive is left untouched, see programEnv).
void DivPlatformXP::rescaleStage(int ch) {
  if (chan[ch].curLevel < 0) return;
  int rate = chan[ch].curRate == 255 ? 255 : 0x7f;
  programEnv(ch, chan[ch].curLevel, rate, chan[ch].curCurve);
}

// --- pitch/TVF slow ramp chains -------------------------------------------
// Same stage-chain shape as the amp envelope, but on the slow ramp
// families (pitch, TVF-F, TVF-Q), driven from key-on only (no
// release variant). All ramp on the chip log curve through the slow
// rate table (the same T99 law as the amp chain). Arrival is polled
// on the ramp currents in stepEnvelopes(), like the amp chain.

// pitch chain target: the packed pitch field is linear in log2
// frequency (bits 14-17 = inverted octave shift, bits 0-13 = the
// in-octave log2 mantissa), so adding units adds log2 units:
// 256 units = 1/64 octave, level 128 = the note itself.
static int pitchTargetForLevel(int base, int level) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  int tgt = base + (level - 128) * 256;
  if (tgt < 0) tgt = 0;
  if (tgt > 0x3fffe) tgt = 0x3fffe;
  return tgt & ~1;
}

// TVF-F chain level -> encoded destination. The level is an
// exponential coefficient law (64 = deep closed .. the parked-open
// coefficient at 255); the encoding inverts the core's pitch-style
// coefficient decode (inverted octave shift / mantissa index /
// fraction), so the decoded coefficient lands within a few LSB of
// the law's value.
uint32_t DivPlatformXP::tvfFForLevel(int level) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  double coefD = 64.0 * pow((double)XP_OPEN_TVF_COEF / 64.0, (double)level / 255.0);
  long coef = lround(coefD);
  if (coef < 2) coef = 2;
  coef &= ~1L;
  // decoded = (((a+b) << 1) >> s) & ~1 with (a+b) in [262144, 524288):
  // pick the octave shift s so coef << s lands in [524288, 1048576)
  long shifted = coef;
  int s = 0;
  while (s < 15 && shifted < 524288) {
    shifted <<= 1;
    s++;
  }
  double sum = (double)shifted / 2.0; // the (a+b) interpolation target
  double x = log2(sum / 262144.0) * 256.0;
  if (x < 0.0) x = 0.0;
  if (x > 255.99) x = 255.99;
  int idx = (int)x;
  int frac = (int)lround((x - (double)idx) * 64.0);
  if (frac >= 64) { frac = 0; idx++; }
  if (idx > 255) { idx = 255; frac = 63; }
  uint32_t enc = ((uint32_t)(15 - s) << 14) | ((uint32_t)idx << 6) | (uint32_t)frac;
  return enc & ~1u;
}

void DivPlatformXP::programPitchEnv(int ch, int level, int rate, int curve) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  if (rate < 0) rate = 0;
  if (rate > 255) rate = 255;
  // only the linear curve is meaningful besides exponential here
  // (curve 2 on the pitch ramp steps logarithmically in hardware)
  int curveN = (curve == 1) ? 1 : 0;
  int tgt = pitchTargetForLevel(chan[ch].pitchBase, level);
  auto& v = xp->state().voices[ch];
  int cur = (int)(v.pitchCurrent_1b00 & ~1u);
  chan[ch].curPitchLevel = level;
  chan[ch].curPitchRate = rate;
  chan[ch].curPitchCurve = curveN;
  chan[ch].curPitchTarget = tgt;
  chan[ch].pitchDir = tgt > cur ? 1 : (tgt < cur ? -1 : 0);
  if (rate == 0) {
    v.pitchDestination_1200 = (uint32_t)tgt;
    v.pitchRamp_1700 = 0x20000;
  } else if (rate == 255) {
    v.pitchCurrent_1b00 = (uint32_t)tgt;
    v.pitchDestination_1200 = (uint32_t)tgt;
    v.pitchRamp_1700 = 0x20000;
  } else if (curveN == 1) {
    xpInitRateTable();
    v.pitchDestination_1200 = (uint32_t)tgt;
    v.pitchRamp_1700 = (uint32_t)xpRateTableSlowLin[rate].rate |
      ((uint32_t)xpRateTableSlowLin[rate].interval << 12) | XP_CURVE_LINEAR;
  } else {
    xpInitRateTable();
    v.pitchDestination_1200 = (uint32_t)tgt;
    v.pitchRamp_1700 = (uint32_t)xpRateTableSlow[rate].rate |
      ((uint32_t)xpRateTableSlow[rate].interval << 12);
  }
}

void DivPlatformXP::programPitchStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.pitch;
  if (env.point.empty()) {
    chan[ch].pitchActive = false;
    return;
  }
  if (chan[ch].pitchPos < 0 || chan[ch].pitchPos >= (int)env.point.size()) chan[ch].pitchPos = (int)env.point.size() - 1;
  const DivInstrumentXPPoint& p = env.point[chan[ch].pitchPos];
  programPitchEnv(ch, p.level, p.rate, p.curve);
  chan[ch].pitchActive = chan[ch].curPitchRate != 0;
}

void DivPlatformXP::advancePitchStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.pitch;
  int& pos = chan[ch].pitchPos;
  bool done = true;
  if (!env.point.empty()) {
    if (pos + 1 < (int)env.point.size()) {
      pos++;
      done = false;
    } else if (env.loopEnd != 255 && env.loopEnd < (int)env.point.size() &&
               env.loopStart <= env.loopEnd && env.loopStart < (int)env.point.size()) {
      pos = env.loopStart;
      done = false;
    }
  }
  if (done) {
    // chain finished: freeze the pitch where it is (held ramp)
    chan[ch].pitchActive = false;
    chan[ch].curPitchRate = 0;
    auto& v = xp->state().voices[ch];
    v.pitchDestination_1200 = (uint32_t)chan[ch].curPitchTarget;
    v.pitchRamp_1700 = 0x20000;
    return;
  }
  programPitchStage(ch);
}

// the filterConfig_2000 word for an instrument: the mode bits
// always; the paired-structure fields (pair role, booster,
// partner mode, structure) only when a structure is selected -
// single voice otherwise. structures 1..9 pair this (even)
// voice with the next one in the core (cascaded filters and the
// ring modulator variants between the two voices). the partner
// mode bits in the owner's word are filled from the PARTNER
// channel's own instrument (see partnerFilterMode): the partner
// drives its own filter.
uint32_t DivPlatformXP::filterConfigFor(const DivInstrumentXP& xpi, int partnerMode) {
  uint32_t cfg = (uint32_t)(xpi.filterMode & 3) << 10;
  if (xpi.filterStructure >= 1 && xpi.filterStructure <= 9) {
    cfg |= 0x10u; // pair role
    cfg |= (uint32_t)(xpi.filterBooster & 3) << 6;
    cfg |= (uint32_t)(partnerMode & 3) << 8;
    cfg |= (uint32_t)(xpi.filterStructure & 15) << 12;
  }
  return cfg;
}

int DivPlatformXP::partnerFilterMode(int ch) {
  if (ch < 0 || ch + 1 >= 64) return 0;
  DivInstrument* pins = parent->getIns(chan[ch+1].ins, DIV_INS_XP);
  return pins ? (pins->xp.filterMode & 3) : 0;
}

void DivPlatformXP::programTvfFEnv(int ch, int level, int rate, int curve) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  if (rate < 0) rate = 0;
  if (rate > 255) rate = 255;
  uint32_t tgt = tvfFForLevel(level);
  chan[ch].curTvfFLevel = level;
  auto& v = xp->state().voices[ch];
  int cur = (int)(v.tvfFCurrent_1c00 & ~1u);
  chan[ch].curTvfFTarget = (int)tgt;
  chan[ch].tvfFDir = (int)tgt > cur ? 1 : ((int)tgt < cur ? -1 : 0);
  if (rate == 0) {
    v.tvfFDestination_1300 = tgt;
    v.tvfFRamp_1800 = 0x20000;
  } else if (rate == 255) {
    v.tvfFCurrent_1c00 = tgt;
    v.tvfFDestination_1300 = tgt;
    v.tvfFRamp_1800 = 0x20000;
  } else if (curve == 1) {
    xpInitRateTable();
    v.tvfFDestination_1300 = tgt;
    v.tvfFRamp_1800 = (uint32_t)xpRateTableSlowLin[rate].rate |
      ((uint32_t)xpRateTableSlowLin[rate].interval << 12) | XP_CURVE_LINEAR;
  } else {
    xpInitRateTable();
    v.tvfFDestination_1300 = tgt;
    v.tvfFRamp_1800 = (uint32_t)xpRateTableSlow[rate].rate |
      ((uint32_t)xpRateTableSlow[rate].interval << 12);
  }
}

void DivPlatformXP::programTvfFStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.tvfF;
  if (env.point.empty()) {
    chan[ch].tvfFActive = false;
    return;
  }
  if (chan[ch].tvfFPos < 0 || chan[ch].tvfFPos >= (int)env.point.size()) chan[ch].tvfFPos = (int)env.point.size() - 1;
  const DivInstrumentXPPoint& p = env.point[chan[ch].tvfFPos];
  programTvfFEnv(ch, p.level, p.rate, p.curve);
  chan[ch].tvfFActive = p.rate != 0;
}

void DivPlatformXP::advanceTvfFStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.tvfF;
  int& pos = chan[ch].tvfFPos;
  bool done = true;
  if (!env.point.empty()) {
    if (pos + 1 < (int)env.point.size()) {
      pos++;
      done = false;
    } else if (env.loopEnd != 255 && env.loopEnd < (int)env.point.size() &&
               env.loopStart <= env.loopEnd && env.loopStart < (int)env.point.size()) {
      pos = env.loopStart;
      done = false;
    }
  }
  if (done) {
    chan[ch].tvfFActive = false;
    auto& v = xp->state().voices[ch];
    v.tvfFDestination_1300 = (uint32_t)chan[ch].curTvfFTarget;
    v.tvfFRamp_1800 = 0x20000;
    return;
  }
  programTvfFStage(ch);
}

void DivPlatformXP::programTvfQEnv(int ch, int level, int rate) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  if (rate < 0) rate = 0;
  if (rate > 255) rate = 255;
  // the TVF-Q ramp steps in quanta of 4: the destination holds the
  // internal value >> 2 (bit 0 is the ramp acknowledge flag)
  int tgt = level << 12;
  uint32_t dest = ((uint32_t)tgt >> 2) & ~1u;
  auto& v = xp->state().voices[ch];
  int cur = (int)(v.tvfQCurrent_2100 & ~3u);
  chan[ch].curTvfQTarget = tgt;
  chan[ch].tvfQDir = tgt > cur ? 1 : (tgt < cur ? -1 : 0);
  if (rate == 0) {
    v.tvfQDestination_1100 = dest;
    v.tvfQRamp_1600 = 0x20000;
  } else if (rate == 255) {
    v.tvfQCurrent_2100 = (uint32_t)tgt;
    v.tvfQDestination_1100 = dest;
    v.tvfQRamp_1600 = 0x20000;
  } else {
    xpInitRateTable();
    v.tvfQDestination_1100 = dest;
    v.tvfQRamp_1600 = (uint32_t)xpRateTableSlow[rate].rate |
      ((uint32_t)xpRateTableSlow[rate].interval << 12);
  }
}

void DivPlatformXP::programTvfQStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.tvfQ;
  if (env.point.empty()) {
    chan[ch].tvfQActive = false;
    return;
  }
  if (chan[ch].tvfQPos < 0 || chan[ch].tvfQPos >= (int)env.point.size()) chan[ch].tvfQPos = (int)env.point.size() - 1;
  const DivInstrumentXPPoint& p = env.point[chan[ch].tvfQPos];
  programTvfQEnv(ch, p.level, p.rate);
  chan[ch].tvfQActive = p.rate != 0;
}

void DivPlatformXP::advanceTvfQStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.tvfQ;
  int& pos = chan[ch].tvfQPos;
  bool done = true;
  if (!env.point.empty()) {
    if (pos + 1 < (int)env.point.size()) {
      pos++;
      done = false;
    } else if (env.loopEnd != 255 && env.loopEnd < (int)env.point.size() &&
               env.loopStart <= env.loopEnd && env.loopStart < (int)env.point.size()) {
      pos = env.loopStart;
      done = false;
    }
  }
  if (done) {
    chan[ch].tvfQActive = false;
    auto& v = xp->state().voices[ch];
    v.tvfQDestination_1100 = ((uint32_t)chan[ch].curTvfQTarget >> 2) & ~1u;
    v.tvfQRamp_1600 = 0x20000;
    return;
  }
  programTvfQStage(ch);
}

// --- amp modulator --------------------------------------------------------
// the second amplitude envelope: its own log ramp (slow counter,
// case 0 of the voice service), combined with the volume envelope
// in the core's combineAmp - as a product by default (level 255 =
// unity XP_AMP_MOD, the constant an empty chain is parked at), or
// as a sum when the stage's curve byte requests it (the hardware
// curve bit of the modulator ramp register, read per frame)

uint32_t DivPlatformXP::ampModForLevel(int level) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  // linear across the modulator range; rounded to even because
  // destination bit 0 is the ramp acknowledge flag
  uint32_t v = (uint32_t)lround((double)level / 255.0 * (double)XP_AMP_MOD);
  return v & ~1u;
}

void DivPlatformXP::programAmpModEnv(int ch, int level, int rate, int sumMode) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  if (rate < 0) rate = 0;
  if (rate > 255) rate = 255;
  uint32_t tgt = ampModForLevel(level);
  auto& v = xp->state().voices[ch];
  int cur = (int)(v.ampModCurrent_1d00 & ~1u);
  chan[ch].curAmpModTarget = (int)tgt;
  chan[ch].ampModDir = (int)tgt > cur ? 1 : ((int)tgt < cur ? -1 : 0);
  chan[ch].ampModSum = sumMode != 0;
  uint32_t base = sumMode ? 0x04000u : 0;
  if (rate == 0) {
    v.ampModDestination_1400 = tgt;
    v.ampModRamp_1900 = base | 0x20000;
  } else if (rate == 255) {
    v.ampModCurrent_1d00 = tgt;
    v.ampModDestination_1400 = tgt;
    v.ampModRamp_1900 = base | 0x20000;
  } else {
    xpInitRateTable();
    v.ampModDestination_1400 = tgt;
    v.ampModRamp_1900 = base | (uint32_t)xpRateTableSlow[rate].rate |
      ((uint32_t)xpRateTableSlow[rate].interval << 12);
  }
}

void DivPlatformXP::programAmpModStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.ampMod;
  if (env.point.empty()) {
    chan[ch].ampModActive = false;
    return;
  }
  if (chan[ch].ampModPos < 0 || chan[ch].ampModPos >= (int)env.point.size()) chan[ch].ampModPos = (int)env.point.size() - 1;
  const DivInstrumentXPPoint& p = env.point[chan[ch].ampModPos];
  // curve byte: 1 = Sum combine law, anything else = Product; the
  // ramp itself is exponential either way (no linear modulator)
  programAmpModEnv(ch, p.level, p.rate, p.curve == 1 ? 1 : 0);
  chan[ch].ampModActive = p.rate != 0;
}

void DivPlatformXP::advanceAmpModStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  DivInstrumentXPEnvelope& env = ins->xp.ampMod;
  int& pos = chan[ch].ampModPos;
  bool done = true;
  if (!env.point.empty()) {
    if (pos + 1 < (int)env.point.size()) {
      pos++;
      done = false;
    } else if (env.loopEnd != 255 && env.loopEnd < (int)env.point.size() &&
               env.loopStart <= env.loopEnd && env.loopStart < (int)env.point.size()) {
      pos = env.loopStart;
      done = false;
    }
  }
  if (done) {
    chan[ch].ampModActive = false;
    auto& v = xp->state().voices[ch];
    v.ampModDestination_1400 = (uint32_t)chan[ch].curAmpModTarget;
    // park holding the last stage's combine law
    v.ampModRamp_1900 = (chan[ch].ampModSum ? 0x04000u : 0) | 0x20000;
    return;
  }
  programAmpModStage(ch);
}

// --- pitch ----------------------------------------------------------------

void DivPlatformXP::writePitch(int ch) {
  double hz = chan[ch].freq / 1024.0;
  double center = (double)parent->getCenterRate();
  if (chan[ch].sample >= 0 && chan[ch].sample < parent->song.sampleLen) {
    DivSample* smp = parent->song.sample[chan[ch].sample];
    if (smp != NULL && smp->centerRate >= 1) center = (double)smp->centerRate;
  }
  // fixed A4=440 reference: hz already carries the song tuning
  // (pitchTable is built from it), so scaling baseHz by the tuning
  // as well would cancel it out and ignore the A-4 setting entirely
  double baseHz = 261.6255653;
  double cellsPerSec = (baseHz > 0.0 && hz > 0.0) ? center * hz / baseHz : 0.0;
  double cpf = cellsPerSec / (double)XP_RATE;
  // a looped sample's wrap-chain cells are fetched and played on
  // every iteration, so the sounding loop is longer than the
  // source loop region: scale the cell rate by played/source to
  // keep the pitch exact (one-shots and ping-pong loops have
  // ratio 1: their played period already matches the source)
  if (chan[ch].sample >= 0 && chan[ch].sample < (int)samplePitchRatio.size() &&
      chan[ch].sample < (int)sampleLooped.size() && sampleLooped[chan[ch].sample]) {
    cpf *= (double)samplePitchRatio[chan[ch].sample];
  }
  long inc = lround(cpf * 65536.0);
  if (inc < 1) inc = 1;
  if (inc > 262144) inc = 262144;
  // mantissa M in [131072, 262144]: M = inc << s, s = octave shift
  int s = 0;
  while (s < 15 && (inc << (s + 1)) <= 262144) s++;
  long M = inc << s;
  if (M < 131072) M = 131072;
  if (M > 262144) M = 262144;
  long kk = lround(16384.0 * (log((double)M / 131072.0) / log(2.0)));
  if (kk < 0) kk = 0;
  if (kk > 16383) kk = 16383;
  uint32_t P = ((uint32_t)(15 - s) << 14) | (uint32_t)kk;
  P &= ~1u; // destination bit 0 is the ramp acknowledge flag
  chan[ch].pitchBase = (int)P;
  auto& v = xp->state().voices[ch];
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  if (ins->xp.pitch.point.empty() || chan[ch].curPitchLevel < 0) {
    // no pitch chain (or key-on, before stage 0 programs): static
    // pitch, written straight into the current register
    v.pitchCurrent_1b00 = P;
    v.pitchDestination_1200 = P;
    v.pitchRamp_1700 = 0x20000; // hold
    return;
  }
  // pitch chain running: reprogram the running stage onto the new
  // base pitch (the envelope keeps running; a hold/snap stage snaps
  // so the note change is not lost). pitchActive is left untouched,
  // exactly like the amp chain's rescale.
  int rate = chan[ch].curPitchRate;
  if (rate == 0 || rate == 255) {
    int tgt = pitchTargetForLevel((int)P, chan[ch].curPitchLevel);
    v.pitchCurrent_1b00 = (uint32_t)tgt;
    v.pitchDestination_1200 = (uint32_t)tgt;
    v.pitchRamp_1700 = 0x20000;
    chan[ch].curPitchTarget = tgt;
    chan[ch].pitchDir = 0;
  } else {
    programPitchEnv(ch, chan[ch].curPitchLevel, rate, chan[ch].curPitchCurve);
  }
}

// --- sample registers / key-on ---------------------------------------------

bool DivPlatformXP::sampleUsable(int s) {
  return s >= 0 && s < (int)sampleLoaded.size() && sampleLoaded[s];
}

// Resolve the song sample for the channel (pattern note through the
// sample map). The XP is a pure sample player (like GP/LP): there
// is no synth fallback, so resolution is unconditional - the shared
// useSample flag is not consulted and the editor hides its checkbox.
// chan.note stays the pattern note; the freq column of the map row
// was already folded into baseFreq at note-on.
void DivPlatformXP::refreshSample(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  chan[ch].sample = -1;
  short s = ins->amiga.getSample(chan[ch].note);
  if (s >= 0) chan[ch].sample = s;
}

void DivPlatformXP::writeSampleRegs(int ch, bool keepVolume) {
  uint32_t start = XP_SILENT_POS, loop = XP_SILENT_POS, end = XP_SILENT_POS;
  uint32_t romBank = 0;
  if (sampleUsable(chan[ch].sample)) {
    start = (uint32_t)sampleStart[chan[ch].sample];
    loop = (uint32_t)sampleLoopCell[chan[ch].sample];
    end = (uint32_t)sampleEndCell[chan[ch].sample];
    // global 1 MiB bank -> waveControl fields (bits0-3 = bank within
    // the chip-select, bits4-6 = chip-select); the identity holds
    // because a chip-select slice is 16 banks (16 MiB)
    romBank = (uint32_t)sampleRomBank[chan[ch].sample] & 0x7f;
  }
  auto& v = xp->state().voices[ch];
  v.sampleCurrent_0100 = start;
  v.sampleLoop_0200 = loop;
  v.sampleEnd_0300 = end;
  // Launch format and loop traversal mode in the sample's
  // bank/chip-select; keep the live-marker and loop-stage bits of
  // a running voice across an instrument change. FCE-DPCM samples
  // launch with both format bits clear (the core latches at
  // preload: bit9 = LDPCM, else bit7 = FCE exp0, else native FCE
  // with exponents from the ROM table at block>>5). Backward and
  // ping-pong loops use the hardware reverse/alternate bits
  // (directionState always starts clear: fresh forward first leg).
  uint32_t keep = keepVolume ? (v.waveControl_0000 & 0x00020080u) : 0;
  bool fce = sampleUsable(chan[ch].sample) && sampleFormat[chan[ch].sample];
  uint32_t modeBits = 0;
  if (sampleUsable(chan[ch].sample)) {
    if (samplePlayMode[chan[ch].sample] == 1) {
      modeBits = xpLib::XP::WaveControl::reverse;
    } else if (samplePlayMode[chan[ch].sample] == 2) {
      modeBits = xpLib::XP::WaveControl::alternateLoop;
    }
  }
  if (fce) {
    v.waveControl_0000 = (keep & ~0x80u) | modeBits | romBank;
  } else {
    v.waveControl_0000 = keep | xpLib::XP::WaveControl::ldpcmFormat | modeBits | romBank;
  }
  chan[ch].oneShot = !(sampleUsable(chan[ch].sample) && sampleLooped[chan[ch].sample]);
  chan[ch].endCell = (int)end;
  if (!keepVolume) {
    v.addressFraction_0e00 = 0;
    v.dpcmAccumulator_0c00 = 0;
    v.waveFetchState_0400 = 0;
    v.playbackStateConfig_1000 = 0;
    v.filterBp_2800 = v.filterLp_2900 = v.filterOutput_2a00 = 0;
    v.ampCurrent_1e00 = 0;
    v.ampDestination_1500 = 0;
    v.ampRamp_1a00 = 0x20000;
    v.combinedAmp_2300 = 0;
    v.tvaGain_2700 = 0;
  }
}

void DivPlatformXP::keyOnChip(int ch) {
  chan[ch].volPos = 0;
  chan[ch].relPos = 0;
  chan[ch].inRelease = false;
  chan[ch].stageActive = false;
  chan[ch].curLevel = -1;
  chan[ch].curRate = -1;
  chan[ch].curCurve = 0;
  chan[ch].lastOutVol = -1;
  chan[ch].noteAge = 0;
  chan[ch].pitchPos = 0;
  chan[ch].curPitchLevel = -1;
  chan[ch].curPitchRate = -1;
  chan[ch].curPitchCurve = 0;
  chan[ch].pitchActive = false;
  chan[ch].pitchDir = 0;
  chan[ch].tvfFSlide = 0;
  chan[ch].tvfFPos = 0;
  chan[ch].tvfFActive = false;
  chan[ch].tvfFDir = 0;
  chan[ch].tvfQPos = 0;
  chan[ch].tvfQActive = false;
  chan[ch].tvfQDir = 0;
  chan[ch].ampModPos = 0;
  chan[ch].ampModActive = false;
  chan[ch].ampModDir = 0;
  chan[ch].curAmpModTarget = 0;
  chan[ch].ampModSum = false;
  // stop the voice first (parks it if launched), program every
  // register, then launch through the release mask
  parkVoice(ch);
  refreshSample(ch);
  writeSampleRegs(ch, false);
  writePitch(ch);
  auto& v = xp->state().voices[ch];
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  // TVF start position: the instrument's initial cutoff/damping
  // levels (held ramps) - the constant filter setting when the
  // chains are off, the sweep start when they are on
  uint32_t initF = tvfFForLevel(ins->xp.tvfFInit);
  v.tvfFCurrent_1c00 = initF;
  v.tvfFDestination_1300 = initF;
  v.tvfFRamp_1800 = 0x20000;
  chan[ch].curTvfFLevel = ins->xp.tvfFInit;
  uint32_t initQ = (uint32_t)ins->xp.tvfQInit << 12;
  v.tvfQCurrent_2100 = initQ;
  v.tvfQDestination_1100 = (initQ >> 2) & ~1u;
  v.tvfQRamp_1600 = 0x20000;
  // TVF filter mode/structure from the instrument (partner mode
  // from the partner channel's instrument)
  v.filterConfig_2000 = filterConfigFor(ins->xp, partnerFilterMode(ch));
  v.tvfFCoefficient_2200 = 0; // decoded by the initialize phase
  // amp modulator park: unity for the Product law, zero for Sum
  // (the first stage programs the combine bit; a rate-0 first
  // stage holds this park value). an empty chain stays at the
  // constant unity modulator.
  if (!ins->xp.ampMod.point.empty() && ins->xp.ampMod.point[0].curve == 1) {
    v.ampModCurrent_1d00 = 0;
    v.ampModDestination_1400 = 0;
    v.ampModRamp_1900 = 0x04000 | 0x20000;
    chan[ch].ampModSum = true;
  } else {
    v.ampModCurrent_1d00 = XP_AMP_MOD;
    v.ampModDestination_1400 = XP_AMP_MOD;
    v.ampModRamp_1900 = 0x20000;
  }
  // coarse wave gain step (playbackStateConfig bits 3-4)
  v.playbackStateConfig_1000 = (v.playbackStateConfig_1000 & ~0x18u) |
    ((uint32_t)(ins->xp.waveGain & 3) << 3);
  // DSP sends from the instrument - on the first note only: once
  // anything set them (instrument change in tick(), pattern
  // 11xx/12xx), note-on leaves them alone, so pattern sends
  // persist across notes (part-level controllers, like GP's)
  if (!chan[ch].sendsSet) {
    chan[ch].sendC = ins->xp.sendC;
    chan[ch].sendD = ins->xp.sendD;
    chan[ch].sendsSet = true;
    applySends(ch);
  }
  programStage(ch);
  if (!ins->xp.pitch.point.empty()) programPitchStage(ch);
  if (!ins->xp.tvfF.point.empty()) programTvfFStage(ch);
  if (!ins->xp.tvfQ.point.empty()) programTvfQStage(ch);
  if (!ins->xp.ampMod.point.empty()) programAmpModStage(ch);
  if (chan[ch].curRate == 255 && chan[ch].curLevel >= 0) {
    // snap attack: seed the TVA gain at the target so the attack
    // does not swell through the gain smoothing (firmware seeds
    // the gain the same way)
    uint32_t combined = (uint32_t)(((uint64_t)(v.ampCurrent_1e00 >> 3) *
      (XP_AMP_MOD >> 4)) >> 8);
    v.tvaGain_2700 = (uint16_t)(combined >> 4);
  }
  releaseMaskWrite(ch, true);
  chan[ch].voiceOn = true;
}

// OFF - plain key-off: park the voice dead, right now.
void DivPlatformXP::cutChip(int ch) {
  chan[ch].voiceOn = false;
  chan[ch].inRelease = false;
  chan[ch].stageActive = false;
  chan[ch].curLevel = -1;
  chan[ch].curRate = -1;
  chan[ch].pitchActive = false;
  chan[ch].curPitchLevel = -1;
  chan[ch].curPitchRate = -1;
  chan[ch].tvfFActive = false;
  chan[ch].tvfQActive = false;
  chan[ch].ampModActive = false;
  chan[ch].ampModPos = 0;
  // a trunk entry armed but never serviced must not leak into the
  // next note's first amp stage
  xp->state().voices[ch].runtimeCache.ampCurve2EntryPending = false;
  parkVoice(ch);
}

// === - note release: run the instrument's release chain. This is
// the ONLY thing that starts it.
void DivPlatformXP::releaseChip(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_XP);
  if (ins->xp.relEnable && !ins->xp.rel.point.empty() && chan[ch].voiceOn) {
    chan[ch].inRelease = true;
    chan[ch].relPos = 0;
    programStage(ch);
    return;
  }
  cutChip(ch);
}

// --- rendering --------------------------------------------------------------

void DivPlatformXP::acquire(short** buf, size_t len) {
  for (int i = 0; i < XP_CHANS; i++) {
    oscBuf[i]->begin(len);
  }

  for (size_t h = 0; h < len; h++) {
    xp->step();
    // envelope sequencer advances at chip rate
    stepEnvelopes();

    auto& dsp = xp->dsp();
    const auto& out = dsp.serialOutput(xpLib::Dsp::SerialBus::a);
    size_t outCount = dsp.serialOutputCount(xpLib::Dsp::SerialBus::a);
    int l = outCount > 0 ? (int)(out[0] >> XP_OUT_SHIFT) : 0;
    int r = outCount > 1 ? (int)(out[1] >> XP_OUT_SHIFT) : 0;
    CLAMP_VAR(l, -32768, 32767);
    CLAMP_VAR(r, -32768, 32767);
    buf[0][h] = (short)l;
    buf[1][h] = (short)r;

    for (int i = 0; i < XP_CHANS; i++) {
      int o = 0;
      if (!isMuted[i]) {
        uint32_t fo = xp->state().voices[i].filterOutput_2a00;
        o = (int)((int32_t)(fo << 8) >> 8) >> XP_OUT_SHIFT;
        CLAMP_VAR(o, -32768, 32767);
      }
      oscBuf[i]->putSample(h, o);
    }
  }

  for (int i = 0; i < XP_CHANS; i++) {
    oscBuf[i]->end(len);
  }
}

void DivPlatformXP::tick(bool sysTick) {
  for (int i = 0; i < XP_CHANS; i++) {
    chan[i].std.next();

    if (chan[i].std.vol.had) {
      // multiplicative macro: macroVolMul = full scale (matches the GUI range)
      int mul = chan[i].macroVolMul;
      if (mul < 1) mul = 1;
      int mv = chan[i].std.vol.val;
      if (mv > mul) mv = mul;
      if (mv < 0) mv = 0;
      chan[i].outVol = ((chan[i].vol & 0xff) * mv) / mul;
    }

    // envelope targets carry the volume (scaled at programming time),
    // so a volume change on a sounding voice re-programs the current
    // stage. (The first-note case needs no rescale: keyOnChip below
    // programs its first stage with the then-current outVol, after
    // the row's dispatch batch - including any pattern volume - has
    // already landed.)
    if (chan[i].voiceOn && chan[i].curLevel >= 0 && chan[i].outVol != chan[i].lastOutVol) {
      rescaleStage(i);
    }

    if (NEW_ARP_STRAT) {
      chan[i].handleArp();
    } else if (chan[i].std.arp.had && !chan[i].rawFreq) {
      if (!chan[i].inPorta) {
        chan[i].baseFreq = chan[i].calcBaseFreq(parent->calcArp(chan[i].note, chan[i].std.arp.val));
      }
      chan[i].freqChanged = true;
    }

    if (chan[i].std.pitch.had) {
      if (chan[i].std.pitch.mode) {
        chan[i].pitch2 += chan[i].std.pitch.val;
        CLAMP_VAR(chan[i].pitch2, -131071, 131071);
      } else {
        chan[i].pitch2 = chan[i].std.pitch.val;
      }
      chan[i].freqChanged = true;
    }
  }

  for (int i = 0; i < XP_CHANS; i++) {
    if (chan[i].freqChanged || chan[i].keyOn || chan[i].keyOff) {
      if (chan[i].keyOn) {
        chan[i].freq = chan[i].calcFreq();
        keyOnChip(i);
        chan[i].keyOn = false;
        chan[i].insChanged = false;
      } else if (chan[i].keyOff) {
        if (chan[i].relNote) {
          releaseChip(i);
        } else {
          cutChip(i);
        }
        chan[i].keyOff = false;
        chan[i].relNote = false;
      } else if (chan[i].freqChanged) {
        chan[i].freq = chan[i].calcFreq();
        if (chan[i].voiceOn) {
          writePitch(i);
        }
      }
      chan[i].freqChanged = false;
    }
    if (chan[i].insChanged) {
      // instrument change on a sounding voice: re-resolve the sample
      // and reprogram the sample registers + pitch (the envelope
      // keeps running; the new chains apply from the next note). the
      // filter mode/structure is a static routing selection and
      // applies at once.
      refreshSample(i);
      if (chan[i].voiceOn) {
        writeSampleRegs(i, true);
        writePitch(i);
        xp->state().voices[i].filterConfig_2000 =
          filterConfigFor(parent->getIns(chan[i].ins, DIV_INS_XP)->xp, partnerFilterMode(i));
        // the wave gain step follows the instrument at once
        auto& wv = xp->state().voices[i];
        wv.playbackStateConfig_1000 = (wv.playbackStateConfig_1000 & ~0x18u) |
          ((uint32_t)(parent->getIns(chan[i].ins, DIV_INS_XP)->xp.waveGain & 3) << 3);
        // and so do the DSP send levels
        chan[i].sendC = parent->getIns(chan[i].ins, DIV_INS_XP)->xp.sendC;
        chan[i].sendD = parent->getIns(chan[i].ins, DIV_INS_XP)->xp.sendD;
        chan[i].sendsSet = true;
        applySends(i);
      }
      // a partner-channel (odd) instrument change re-decides the
      // owner's partner-mode bits: the partner drives its own filter
      if ((i & 1) && i > 0) {
        DivInstrument* oins = parent->getIns(chan[i-1].ins, DIV_INS_XP);
        if (oins->xp.filterStructure >= 1 && oins->xp.filterStructure <= 9) {
          xp->state().voices[i-1].filterConfig_2000 =
            filterConfigFor(oins->xp, partnerFilterMode(i-1));
        }
      }
      chan[i].insChanged = false;
    }

    // phase reset macro: restart the sample from the top (and zero
    // the sub-cell fraction) without re-triggering the envelopes
    if (chan[i].std.phaseReset.had && chan[i].std.phaseReset.val==1 && chan[i].voiceOn) {
      chan[i].audPos=0;
      chan[i].setPos=true;
      xp->state().voices[i].addressFraction_0e00=0;
    }
    if (chan[i].setPos) {
      if (chan[i].voiceOn) {
        uint32_t start = sampleUsable(chan[i].sample) ? (uint32_t)sampleStart[chan[i].sample] : XP_SILENT_POS;
        int pos = (int)start + (int)chan[i].audPos;
        if (pos < (int)start) pos = (int)start;
        if (pos > chan[i].endCell) pos = chan[i].endCell;
        xp->state().voices[i].sampleCurrent_0100 = (uint32_t)pos;
      }
      chan[i].setPos=false;
    }

    // chip macros (ex slots): Ex1 = TVF cutoff, Ex2 = TVF damping,
    // Ex3 = wave gain, Ex4/Ex5 = DSP sends C/D. The TVF macros own
    // the filter only while the corresponding envelope chain is
    // empty (the GP cutEnvEnable rule); a running chain owns those
    // registers instead.
    {
      DivInstrument* ins = parent->getIns(chan[i].ins, DIV_INS_XP);
      if (ins != NULL) {
        if (chan[i].voiceOn && ins->xp.tvfF.point.empty() && chan[i].std.ex1.had) {
          int lv = chan[i].std.ex1.val;
          if (lv < 0) lv = 0;
          if (lv > 255) lv = 255;
          if (lv != chan[i].curTvfFLevel) programTvfFEnv(i, lv, 255, 0);
        }
        if (chan[i].voiceOn && ins->xp.tvfQ.point.empty() && chan[i].std.ex2.had) {
          int lv = chan[i].std.ex2.val;
          if (lv < 0) lv = 0;
          if (lv > 255) lv = 255;
          programTvfQEnv(i, lv, 255);
        }
        if (chan[i].std.ex3.had) {
          int g = chan[i].std.ex3.val;
          if (g < 0) g = 0;
          if (g > 3) g = 3;
          auto& wv = xp->state().voices[i];
          wv.playbackStateConfig_1000 = (wv.playbackStateConfig_1000 & ~0x18u) | ((uint32_t)g << 3);
        }
        if (chan[i].std.ex4.had) {
          chan[i].sendC = chan[i].std.ex4.val & 255;
          chan[i].sendsSet = true;
          applySends(i);
        }
        if (chan[i].std.ex5.had) {
          chan[i].sendD = chan[i].std.ex5.val & 255;
          chan[i].sendsSet = true;
          applySends(i);
        }
      }
    }

    // 1Bxx/1Cxx TVF cutoff slide: snap-steps of xx level units per
    // tick, like repeated programTvfFEnv calls. The first step that
    // actually moves stops the TVF-F chain for this note (keyOnChip
    // resets the slide). Runs after key-on and the chip macros, so
    // this tick's macro-written level is the base.
    if (sysTick && chan[i].tvfFSlide != 0 && chan[i].active) {
      int v = chan[i].curTvfFLevel + chan[i].tvfFSlide;
      if (v < 0) v = 0;
      if (v > 255) v = 255;
      if (v != chan[i].curTvfFLevel) {
        programTvfFEnv(i, v, 255, 0);
        chan[i].tvfFActive = false;
      }
    }
  }
}

int DivPlatformXP::dispatch(DivCommand c) {
  switch (c.cmd) {
    case DIV_CMD_NOTE_ON: {
      DivInstrument* ins = parent->getIns(chan[c.chan].ins, DIV_INS_XP);
      chan[c.chan].macroVolMul = 255;
      if (c.value2 > 0) {
        chan[c.chan].vol = c.value2;
      }
      if (c.value != DIV_NOTE_NULL) {
        chan[c.chan].note = c.value;
        // sample map: the row for the played note carries the note
        // the sample actually sounds at (its freq column),
        // independent of the pattern note. chan.note stays the
        // pattern note - refreshSample resolves the sample through
        // it - while pitch starts from the mapped note;
        // sampleNoteDelta carries the offset into legato/porta/arp,
        // which arrive in pattern-note space (same convention as
        // GP/LA32/LP). Unconditional: the XP always plays its sample
        // (no useSample gate, as on GP/LP).
        chan[c.chan].sampleNote = c.value;
        int mapped = ins->amiga.getFreq(c.value);
        chan[c.chan].sampleNoteDelta = mapped - c.value;
        chan[c.chan].baseFreq = chan[c.chan].calcBaseFreq(mapped);
        chan[c.chan].freqChanged = true;
      }
      chan[c.chan].active = true;
      chan[c.chan].keyOn = true;
      chan[c.chan].relNote = false;
      chan[c.chan].macroInit(ins);
      if (!chan[c.chan].std.vol.will) {
        chan[c.chan].outVol = chan[c.chan].vol;
      }
      break;
    }
    case DIV_CMD_NOTE_OFF:
      // OFF - plain key-off. Park the voice, NO release envelope.
      chan[c.chan].active = false;
      chan[c.chan].keyOff = true;
      chan[c.chan].relNote = false;
      chan[c.chan].macroInit(NULL);
      break;
    case DIV_CMD_NOTE_OFF_ENV:
      // === - note release. This, and only this, starts the release chain.
      chan[c.chan].keyOff = true;
      chan[c.chan].relNote = true;
      chan[c.chan].std.release();
      break;
    case DIV_CMD_ENV_RELEASE:
      // macro release: releases the tracker macros only, NOT the
      // release envelope (same rule as the === handling above)
      chan[c.chan].std.release();
      break;
    case DIV_CMD_VOLUME:
      if (chan[c.chan].vol != c.value) {
        chan[c.chan].vol = c.value;
        if (!chan[c.chan].std.vol.has) {
          chan[c.chan].outVol = c.value;
        }
      }
      break;
    case DIV_CMD_GET_VOLUME:
      return chan[c.chan].vol;
    case DIV_CMD_GET_VOLMAX:
      return 255;
    case DIV_CMD_INSTRUMENT:
      if (chan[c.chan].ins != c.value || c.value2 == 1) {
        chan[c.chan].insChanged = true;
        chan[c.chan].ins = c.value;
      }
      break;
    case DIV_CMD_PITCH:
      // pitch offset (E5xx fine pitch, vibrato): chan.pitch is in
      // 1/128 semitone in linear mode; tick() applies it via calcFreq()
      chan[c.chan].pitch = c.value;
      chan[c.chan].freqChanged = true;
      break;
    case DIV_CMD_NOTE_PORTA: {
      // pitch slides (01xy/02xy/E1xy/E2xy) and tone portamento
      // (03xy): step baseFreq toward the target by c.value per tick;
      // the engine stops when we return 2 (target reached). baseFreq
      // units are note<<7 in linear pitch mode (speed 255 ~= 2
      // semitones/tick).
      int destFreq = chan[c.chan].calcBaseFreq(c.value2 + chan[c.chan].sampleNoteDelta);
      bool return2 = false;
      if (destFreq > chan[c.chan].baseFreq) {
        chan[c.chan].baseFreq += c.value;
        if (chan[c.chan].baseFreq >= destFreq) {
          chan[c.chan].baseFreq = destFreq;
          return2 = true;
        }
      } else {
        chan[c.chan].baseFreq -= c.value;
        if (chan[c.chan].baseFreq <= destFreq) {
          chan[c.chan].baseFreq = destFreq;
          return2 = true;
        }
      }
      chan[c.chan].freqChanged = true;
      if (return2) {
        chan[c.chan].inPorta = false;
        return 2;
      }
      break;
    }
    case DIV_CMD_LEGATO: {
      // instant pitch change without retriggering (arpeggio 0xy,
      // legato notes, portamento arrival): envelope and sample
      // phase keep running, only the pitch register moves (applied
      // in tick())
      chan[c.chan].baseFreq = chan[c.chan].calcBaseFreq(c.value + chan[c.chan].sampleNoteDelta + ((HACKY_LEGATO_MESS) ? (chan[c.chan].std.arp.val - 12) : (0)));
      chan[c.chan].note = c.value;
      chan[c.chan].freqChanged = true;
      break;
    }
    case DIV_CMD_PRE_PORTA:
      // let the arp macro know a slide is starting/stopping (old arp
      // strategy only; with NEW_ARP_STRAT the engine drives arpeggio
      // via LEGATO and this is inert)
      if (chan[c.chan].active && c.value2) {
        if (parent->song.compatFlags.resetMacroOnPorta) chan[c.chan].macroInit(parent->getIns(chan[c.chan].ins, DIV_INS_XP));
      }
      if (!chan[c.chan].inPorta && c.value && !parent->song.compatFlags.brokenPortaArp && chan[c.chan].std.arp.will && !NEW_ARP_STRAT) {
        chan[c.chan].baseFreq = chan[c.chan].calcBaseFreq(chan[c.chan].note);
      }
      chan[c.chan].inPorta = c.value;
      break;
    case DIV_CMD_PANNING:
      // pan is not wired yet (voices send unity to L/R); accepted
      // and ignored
      break;
    case DIV_CMD_XP_SEND_C:
      chan[c.chan].sendC = c.value & 255;
      chan[c.chan].sendsSet = true;
      applySends(c.chan);
      break;
    case DIV_CMD_XP_SEND_D:
      chan[c.chan].sendD = c.value & 255;
      chan[c.chan].sendsSet = true;
      applySends(c.chan);
      break;
    case DIV_CMD_XP_DSP_TYPE:
      dspType = c.value & 255;
      if (dspType >= 2 && dspType - 2 != dspCustomSlot) {
        // first selection of this custom slot: assemble it now
        // (reloadDSP also loads it into the chip)
        reloadDSP(dspType - 2);
      } else {
        loadDspProgram();
      }
      break;
    case DIV_CMD_XP_DSP_TIME:
      dspTimeByte = c.value & 255;
      if (dspType == 1) loadDspProgram();
      break;
    case DIV_CMD_XP_DSP_FEEDBACK:
      dspFeedbackByte = c.value & 255;
      if (dspType == 1) loadDspProgram();
      break;
    case DIV_CMD_XP_DSP_MIX:
      dspMixByte = c.value & 255;
      if (dspType == 1) loadDspProgram();
      break;
    case DIV_CMD_SAMPLE_POS:
      chan[c.chan].audPos=c.value;
      chan[c.chan].setPos=true;
      break;
    case DIV_CMD_MACRO_OFF:
      chan[c.chan].std.mask(c.value,true);
      break;
    case DIV_CMD_MACRO_ON:
      chan[c.chan].std.mask(c.value,false);
      break;
    case DIV_CMD_MACRO_RESTART:
      chan[c.chan].std.restart(c.value);
      break;
    case DIV_CMD_XP_CUTOFF_SLIDE:
      // 1Bxx/1Cxx: TVF cutoff slide, xx level units per tick (value2 =
      // direction); xx=00 stops the slide. Applied in tick(); lasts
      // until the next note (keyOnChip resets).
      chan[c.chan].tvfFSlide=c.value*c.value2;
      break;
    default:
      break;
  }
  return 0;
}

void DivPlatformXP::muteChannel(int ch, bool mute) {
  // the bus mix cannot be unmixed, so gating drives the voice's
  // envelope target to zero (and back) through the rescale path;
  // the sequencer state is untouched, unmute restores the level
  isMuted[ch] = mute;
  chan[ch].gated = mute;
  if (chan[ch].voiceOn && chan[ch].curLevel >= 0) {
    rescaleStage(ch);
  }
}

void DivPlatformXP::forceIns() {
  for (int i = 0; i < XP_CHANS; i++) {
    chan[i].insChanged = true;
    chan[i].freqChanged = true;
  }
}

SharedChannel* DivPlatformXP::getChanState(int chan) {
  return &this->chan[chan];
}

DivMacroInt* DivPlatformXP::getChanMacroInt(int ch) {
  return &chan[ch].std;
}

unsigned short DivPlatformXP::getPan(int chan) {
  // unity to both sides for now: report center for the GUI pan display
  return (128 << 8) | 128;
}

DivDispatchOscBuffer* DivPlatformXP::getOscBuffer(int ch) {
  return oscBuf[ch];
}

float DivPlatformXP::getPostAmp() {
  return 1.0f;
}

int DivPlatformXP::getOutputCount() {
  return 2;
}

bool DivPlatformXP::hasSoftPan(int ch) {
  return false;
}

bool DivPlatformXP::keyOffAffectsArp(int ch) {
  return false;
}

bool DivPlatformXP::keyOffAffectsPorta(int ch) {
  return false;
}

bool DivPlatformXP::getLegacyAlwaysSetVolume() {
  return false;
}

unsigned int DivPlatformXP::getMaxFreq(int ch) {
  return 8000 * 1024;
}

int DivPlatformXP::getPortaFloor(int ch) {
  return -60;
}

void DivPlatformXP::notifyInsChange(int ins) {
  for (int i = 0; i < XP_CHANS; i++) {
    if (chan[i].ins == ins) {
      chan[i].insChanged = true;
    }
  }
}

void DivPlatformXP::notifyInsDeletion(void* ins) {
  for (int i = 0; i < XP_CHANS; i++) {
    chan[i].std.notifyInsDeletion((DivInstrument*)ins);
  }
}

void DivPlatformXP::notifyPitchTable(int sample) {
  // DivPitchTable::get returns freq * (divider/clock) * 32, so with
  // divider/clock = 32 calcFreq() is frequency * 1024 (fixed point Hz)
  pitchTable.init(parent->song.tuning, (double)XP_RATE, (double)(XP_RATE * 32),
                  0x7fffffff, false, parent->song.compatFlags.linearPitch);
  // sounding notes are NOT retuned here: freqChanged is left alone
  // so a tuning change applies from the next note-on (calcFreq at
  // key-on rebuilds from the new table), like the other platforms
}

void DivPlatformXP::regWrite(uint32_t addr, uint8_t val) {
  xp->hostWrite8((uint16_t)addr, val);
  if (addr < regPool.size()) regPool[addr] = val;
}

void DivPlatformXP::poke(unsigned int addr, unsigned short val) {
  // addr is a chip host word address
  xp->hostWrite((uint16_t)addr, val);
  if (addr * 2 + 1 < regPool.size()) {
    regPool[addr * 2] = (unsigned char)(val & 0xff);
    regPool[addr * 2 + 1] = (unsigned char)(val >> 8);
  }
}

unsigned char* DivPlatformXP::getRegisterPool() {
  return regPool.data();
}

int DivPlatformXP::getRegisterPoolSize() {
  return (int)regPool.size();
}

void DivPlatformXP::poke(std::vector<DivRegWrite>& wlist) {
  for (DivRegWrite& i : wlist) {
    poke(i.addr, i.val);
  }
}

const void* DivPlatformXP::getSampleMem(int index) {
  return index == 0 ? (const void*)pcmRom.data() : NULL;
}

size_t DivPlatformXP::getSampleMemCapacity(int index) {
  return index == 0 ? XP_ROM_SIZE : 0;
}

size_t DivPlatformXP::getSampleMemUsage(int index) {
  return index == 0 ? romUsed : 0;
}

bool DivPlatformXP::isSampleLoaded(int index, int sample) {
  if (index != 0) return false;
  return sampleUsable(sample);
}

const DivMemoryComposition* DivPlatformXP::getMemCompo(int index) {
  return index == 0 ? &memCompo : NULL;
}

// --- LDPCM encoder ----------------------------------------------------------
// greedy with exact predictor feedback, same law as the LP encoder
// (see platform/lp.cpp): for each target, emit the byte whose
// decoded delta lands closest. Two XP-specific constraints (the
// accumulator is an 18-bit register holding pred << 6):
// - pred is kept inside +-2047: one unit past that and the
//   accumulator sign-flips, turning peaks into full-scale clicks;
// - a loop's deltas must sum to exactly zero, or every repeat
//   shifts the waveform by the residue until it flips the same
//   way - handled by the wrap-byte chain in renderSamples.
static int xpDecDelta(int8_t b) {
  int sign = b < 0 ? -1 : 1;
  int v = b < 0 ? -b : b;
  int sh = v >> 4;
  v &= 15;
  return sign * (sh ? ((16 + v) << (sh - 1)) : v);
}

static int8_t xpEncDelta(int d) {
  int sign = d < 0 ? -1 : 1;
  int mag = d < 0 ? -d : d;
  int bestErr = 1 << 30;
  int bestByte = 0;
  for (int s = 0; s <= 8; s++) {
    int m;
    int cand;
    if (s == 0) {
      if (mag > 15) continue;
      m = mag;
      cand = mag;
    } else {
      int unit = 1 << (s - 1);
      m = (int)lround((double)mag / (double)unit) - 16;
      if (m < 0) m = 0;
      if (m > 15) m = 15;
      cand = (16 + m) << (s - 1);
    }
    int byteMag = (s << 4) | m;
    if (sign > 0 && byteMag > 127) continue;
    if (sign < 0 && byteMag > 128) continue;
    int err = cand > mag ? cand - mag : mag - cand;
    if (err < bestErr || (err == bestErr && byteMag < bestByte)) {
      bestErr = err;
      bestByte = byteMag;
    }
  }
  return (int8_t)(sign * bestByte);
}

struct XpEncoder {
  int pred;
  XpEncoder():
    pred(0) {}
  // byte landing pred closest to target (analytic candidate, rail
  // fallback to a constrained search); pred stays inside +-2047
  uint8_t emit(int target) {
    int8_t b = xpEncDelta(target - pred);
    int dec = xpDecDelta(b);
    if (pred + dec < -2047 || pred + dec > 2047) {
      b = (int8_t)bestInRange(target - pred);
      dec = xpDecDelta(b);
    }
    pred += dec;
    return (uint8_t)b;
  }
  // wrap-chain step: byte whose decoded delta is closest to
  // `delta`, pred kept in +-2047; pred advances by the delta used
  uint8_t emitDelta(int delta) {
    int8_t b = xpEncDelta(delta);
    int dec = xpDecDelta(b);
    if (pred + dec < -2047 || pred + dec > 2047) {
      b = (int8_t)bestInRange(delta);
      dec = xpDecDelta(b);
    }
    pred += dec;
    return (uint8_t)b;
  }
 private:
  int bestInRange(int delta) const {
    int best = 0, bestErr = 1 << 30;
    for (int b = -128; b <= 127; b++) {
      int dec = xpDecDelta((int8_t)b);
      int np = pred + dec;
      if (np > 2047 || np < -2047) continue;
      int err = dec > delta ? dec - delta : delta - dec;
      if (err < bestErr) {
        bestErr = err;
        best = b;
      }
    }
    return best;
  }
};

// Build the 128 MiB wave ROM from the song's samples (LDPCM-encoded
// as described in the file header; depth-17 FCE-DPCM samples are
// packed in the chip's native FCE layout instead - see below).
// Every bank reserves its first 32 KiB for the delta-scalar
// (exponent) table the FCE fetch reads at blockAddr>>5 - the GP
// bank layout; sample streams (either format) live after it,
// 16-byte aligned (the address->nibble map is injective only on
// a 16-byte grid). A sample that does not fit simply is not
// loaded (its voice then points at the silent zero region: no
// sound at all) and the packer logs it, GP-style.
//
// Loops use the chip's hardware traversal bits (reverse /
// alternate), like GP/LP: the core integrates the stored signed
// deltas in fetch order with no negation on reverse legs, so
// backward samples are stored mirrored (intro reversed, loop
// segment forward, wrap cells at the bottom) and ping-pong
// samples keep the forward layout with an exactly-zero loop
// delta sum. Forward loops use the anchor wrap-cell chain. In
// every mode the repeated cycle must sum to exactly zero or the
// free-running 18-bit accumulator drifts until it sign-flips.
void DivPlatformXP::renderSamples(int chipID) {
  if (parent == NULL) return;
  pcmRom.assign(XP_ROM_SIZE, 0);
  memCompo = DivMemoryComposition();
  memCompo.name = "Wave ROM";
  memCompo.capacity = XP_ROM_SIZE;
  int n = parent->song.sampleLen;
  sampleStart.assign(n, XP_SILENT_POS);
  sampleLoopCell.assign(n, XP_SILENT_POS);
  sampleEndCell.assign(n, XP_SILENT_POS);
  sampleRomBank.assign(n, 0);
  sampleLoaded.assign(n, 0);
  sampleLooped.assign(n, 0);
  sampleFormat.assign(n, 0);
  samplePlayMode.assign(n, 0);
  samplePitchRatio.assign(n, 1.0f);
  int cursor = XP_PACK_START;
  // Place the next stream: 16-aligned, past the exponent table,
  // hopping to the next bank when the remainder is too small.
  // Returns false when the ROM is full.
  auto placeStream = [&](unsigned int total) -> bool {
    cursor = (cursor + 15) & ~15;
    int bankBase = cursor & ~(XP_BANK_SIZE - 1);
    if (cursor < bankBase + XP_BANK_DATA_BASE) cursor = bankBase + XP_BANK_DATA_BASE;
    int remain = XP_BANK_SIZE - (cursor - bankBase);
    if ((int)total > remain) {
      cursor += remain;
      cursor = (cursor & ~(XP_BANK_SIZE - 1)) + XP_BANK_DATA_BASE;
    }
    return cursor + (int)total <= XP_ROM_SIZE;
  };
  for (int i = 0; i < n; i++) {
    DivSample* s = parent->song.sample[i];
    if (s == NULL) continue;
    if (!s->renderOn[0][chipID]) continue; // not rendered on this system
    unsigned int len = s->samples;
    const short* data16 = NULL;
    const signed char* data8 = NULL;
    if (len >= 1) {
      if (s->depth == DIV_SAMPLE_DEPTH_16BIT) {
        data16 = s->data16;
      } else if (s->depth == DIV_SAMPLE_DEPTH_8BIT) {
        data8 = s->data8;
      } else {
        s->render(1U << DIV_SAMPLE_DEPTH_16BIT);
        data16 = s->data16;
      }
    }
    if (len < 1 || (data16 == NULL && data8 == NULL)) {
      // empty sample: play the silent zero region
      sampleLoaded[i] = 1;
      continue;
    }
    const auto sampleVal = [data16, data8](unsigned int idx) -> int32_t {
      return data16 != NULL ? (int32_t)data16[idx] : ((int32_t)data8[idx] << 8);
    };
    const auto target12 = [&sampleVal](unsigned int idx) -> int {
      long v = lround((double)sampleVal(idx) / 16.0);
      if (v > 2047) v = 2047;
      if (v < -2047) v = -2047;
      return (int)v;
    };
    // loop region [loopStart, loopEnd): the chip wraps between the
    // loop cell and the end cell. anything past loopEnd is not
    // played, sample data after the region is dropped (Furnace loop
    // semantics).
    bool loop = s->loop && s->loopStart >= 0 && s->loopEnd > s->loopStart &&
                (unsigned int)s->loopEnd <= len;
    unsigned int ls = loop ? (unsigned int)s->loopStart : 0;
    unsigned int le = loop ? (unsigned int)s->loopEnd : len;
    unsigned int loopLen = le - ls;
    // hardware traversal mode: 0 = forward, 1 = reverse bit
    // (backward loop), 2 = alternate bit (ping-pong loop)
    int playMode = 0;
    if (loop) {
      if (s->loopMode == DIV_SAMPLE_LOOP_BACKWARD) playMode = 1;
      else if (s->loopMode == DIV_SAMPLE_LOOP_PINGPONG) playMode = 2;
    }
    // ---- native FCE-DPCM (depth 17) --------------------------------
    // One signed mantissa byte per cell (delta = mantissa <<
    // exponent), one exponent nibble per 16 cells at byte
    // (blockAddr>>5) of the bank table. Exponents are restricted
    // to 6..10 (steps of 64..1024 core units = 1..16 pred12
    // units), so every emitted delta stays on the pred12 grid
    // and the wrap/closing chains can land exactly. Encoding runs
    // in fetch order; addresses descend for backward loops.
    if (s->depth == DIV_SAMPLE_DEPTH_FCE_DPCM) {
      unsigned int fceTotal = !loop ? le + 80 : (playMode == 1 ? le + 48 : (playMode == 2 ? le : le + 56));
      if ((int)fceTotal > XP_BANK_SIZE - XP_BANK_DATA_BASE) {
        logW("XP: FCE sample %d (%u cells) does not fit in one wave ROM bank, packing as LDPCM!", i, fceTotal);
        // fall through to the LDPCM path below
      } else if (!placeStream(fceTotal)) {
        logW("XP: out of wave ROM for FCE sample %d, skipping!", i);
        continue;
      } else {
        int bankBase = cursor & ~(XP_BANK_SIZE - 1);
        int basePos = cursor - bankBase;
        unsigned int groups = (fceTotal + 15) >> 4;
        std::vector<int> gexp(groups, 6);
        std::vector<unsigned char> mant(fceTotal, 0);
        std::vector<int> tgt(le);
        for (unsigned int p = 0; p < le; p++) tgt[p] = target12(p);
        // fetch-order targets: backward loops fetch the intro in
        // source order, then the loop segment in reverse source order
        std::vector<int> fetchTgt;
        fetchTgt.reserve(le);
        if (playMode == 1) {
          for (unsigned int p = 0; p < ls; p++) fetchTgt.push_back(tgt[p]);
          for (int p = (int)le - 1; p >= (int)ls; p--) fetchTgt.push_back(tgt[p]);
        } else {
          for (unsigned int p = 0; p < le; p++) fetchTgt.push_back(tgt[p]);
        }
        auto fetchAddr = [&](unsigned int fi) -> int {
          return playMode == 1 ? basePos + (int)fceTotal - 1 - (int)fi : basePos + (int)fi;
        };
        // forward loops: zero-delta pads before the loop segment
        // align the loop end to a fresh exponent group, so the
        // wrap chain starts a new exponent-6 group without pads
        // inside the played loop (INT_MIN marks a pad cell)
        unsigned int pads = 0;
        std::vector<int> fetchTgt2 = fetchTgt;
        if (loop && playMode == 0) {
          pads = (16 - (le & 15)) & 15;
          if (pads) fetchTgt2.insert(fetchTgt2.begin() + ls, pads, INT_MIN);
        }
        unsigned int fetchLen = (unsigned int)fetchTgt2.size();
        // per-group exponents from ideal fetch deltas
        {
          std::vector<int> gmax(groups, 0);
          int prevTgt = 0;
          for (unsigned int fi = 0; fi < fetchLen; fi++) {
            if (fetchTgt2[fi] == INT_MIN) continue;
            int d = (fetchTgt2[fi] - prevTgt) << 6;
            prevTgt = fetchTgt2[fi];
            if (d < 0) d = -d;
            unsigned int g = ((unsigned int)(fetchAddr(fi) - basePos)) >> 4;
            if (d > gmax[g]) gmax[g] = d;
          }
          for (unsigned int g = 0; g < groups; g++) {
            int e = 6;
            while (e < 10 && gmax[g] > (127 << e)) e++;
            gexp[g] = e;
          }
          if (playMode == 2 && loop && loopLen > 1) {
            // the closing cell must land exactly: step 64 in its group
            gexp[((unsigned int)(fetchAddr(le - 1) - basePos)) >> 4] = 6;
          }
        }
        int predCore = 0; // accumulator in core units (pred12 << 6)
        int anchorCore = 0;
        unsigned int used = 0;
        for (unsigned int fi = 0; fi < fetchLen; fi++) {
          if (fetchTgt2[fi] == INT_MIN) {
            mant[fi] = 0; // alignment pad: zero delta at any exponent
            used = fi + 1;
            continue;
          }
          int addr = fetchAddr(fi);
          unsigned int g = ((unsigned int)(addr - basePos)) >> 4;
          int step = 1 << gexp[g];
          if (loop && fi == ls + pads) anchorCore = predCore;
          int goal = fetchTgt2[fi] << 6;
          if (playMode == 2 && loop) {
            if (loopLen == 1) {
              goal = anchorCore; // delta 0: stable park
            } else if (fi == ls) {
              goal = tgt[le - 1] << 6; // anchor cell carries the end value
            } else if (fi == le - 1) {
              goal = anchorCore; // closing cell: exact zero cycle sum
            }
          }
          int dCore = goal - predCore;
          int m = dCore >= 0 ? (dCore + (step >> 1)) / step : -(((-dCore) + (step >> 1)) / step);
          if (m > 127) m = 127;
          if (m < -127) m = -127;
          mant[fi] = (unsigned char)(m & 0xff);
          predCore += m * step;
          used = fi + 1;
          if (playMode == 2 && loop && loopLen > 1 && fi + 2 == le) {
            // penultimate cell: nudge its mantissa by the smallest
            // amount bringing the closing delta within +-127 steps
            // at exponent 6 (exactness - the LP drift lesson)
            int8_t m0 = (int8_t)mant[fi];
            bool done = false;
            for (int ad = 0; ad <= 127 && !done; ad++) {
              for (int sgn = -1; sgn <= 1 && !done; sgn += 2) {
                if (ad == 0 && sgn > 0) continue;
                int nm = m0 + sgn * ad;
                if (nm < -127 || nm > 127) continue;
                int pred2 = predCore + sgn * ad * step;
                int dClose = anchorCore - pred2;
                if (dClose <= (127 << 6) && dClose >= -(127 << 6)) {
                  mant[fi] = (unsigned char)(nm & 0xff);
                  predCore = pred2;
                  done = true;
                }
              }
            }
          }
        }
        if (loop && playMode == 0) {
          // exact wrap chain at exponent 6 back to the loop-entry
          // accumulator value, in the fresh group the pre-loop pads
          // aligned the loop end to (the pads sit in the intro,
          // played once, so only the chain extends the loop)
          int residual = (anchorCore - predCore) >> 6;
          do {
            int d = residual;
            if (d > 127) d = 127;
            if (d < -127) d = -127;
            mant[used++] = (unsigned char)(d & 0xff);
            predCore += d << 6;
            residual -= d;
          } while (residual != 0);
          sampleStart[i] = basePos;
          sampleLoopCell[i] = basePos + (int)ls + (int)pads;
          sampleEndCell[i] = basePos + (int)used - 1;
          samplePitchRatio[i] = (float)(used - ls - pads) / (float)loopLen;
        } else if (loop && playMode == 1) {
          // wrap fetches continue descending into the reserved
          // bottom groups (exponent 6 there by construction)
          int residual = (anchorCore - predCore) >> 6;
          while (used < fceTotal && residual != 0) {
            int d = residual;
            if (d > 127) d = 127;
            if (d < -127) d = -127;
            mant[used++] = (unsigned char)(d & 0xff);
            predCore += d << 6;
            residual -= d;
          }
          sampleStart[i] = basePos + (int)fceTotal - 1;
          sampleLoopCell[i] = basePos + 48 + (int)loopLen - 1;
          // the end register stops at the last wrap-chain cell:
          // the reserved filler cells below it never play
          sampleEndCell[i] = fetchAddr(used - 1);
          samplePitchRatio[i] = (float)(used - ls) / (float)loopLen;
        } else if (loop) { // ping-pong: no tail cells, the bounce closes the cycle
          sampleStart[i] = basePos;
          sampleLoopCell[i] = basePos + (int)ls;
          sampleEndCell[i] = basePos + (int)le - 1;
        } else {
          while (used & 15) used++;
          // decay tail at exponent 6: exponential walk to zero,
          // then the zero-delta stall cell it parks on
          unsigned int guard = 0;
          while (predCore != 0 && guard++ < 64) {
            int p12 = predCore >> 6;
            int d = -(p12 / 4);
            if (d == 0) d = (p12 > 0) ? -1 : 1;
            if (d > 127) d = 127;
            if (d < -127) d = -127;
            mant[used++] = (unsigned char)(d & 0xff);
            predCore += d << 6;
          }
          mant[used++] = 0;
          sampleStart[i] = basePos;
          sampleLoopCell[i] = basePos + (int)used - 1;
          sampleEndCell[i] = sampleLoopCell[i];
        }
        for (unsigned int fi = 0; fi < used; fi++) {
          int addr = fetchAddr(fi);
          pcmRom[(size_t)bankBase + addr] = mant[fi];
        }
        // exponent nibbles: block at bank-relative B reads byte
        // B>>5, high nibble when bit 4 of B is set (GP law)
        for (unsigned int g = 0; g < groups; g++) {
          int blk = basePos + (int)(g << 4);
          int slot = bankBase + (blk >> 5);
          if (blk & 0x10) {
            pcmRom[slot] = (unsigned char)((pcmRom[slot] & 0x0f) | ((gexp[g] & 15) << 4));
          } else {
            pcmRom[slot] = (unsigned char)((pcmRom[slot] & 0xf0) | (gexp[g] & 15));
          }
        }
        sampleRomBank[i] = bankBase >> 20;
        sampleFormat[i] = 1;
        samplePlayMode[i] = (char)playMode;
        sampleLooped[i] = loop ? 1 : 0;
        sampleLoaded[i] = 1;
        memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_SAMPLE, s->name, i,
                                                  (size_t)cursor, (size_t)cursor + fceTotal));
        cursor += (int)fceTotal;
        continue;
      }
    }
    // ---- LDPCM -------------------------------------------------------
    // loops reserve room for the anchor wrap bytes (a handful of
    // cells; see below), one-shots for the decay tail. Ping-pong
    // loops need no tail cells: the bounce itself closes the cycle.
    unsigned int total = playMode == 2 && loop ? le : (loop ? le + 12 : le + 4);
    if ((int)total > XP_BANK_SIZE - XP_BANK_DATA_BASE) {
      logW("XP: sample %d (%u cells) does not fit in one wave ROM bank, skipping!", i, total);
      continue;
    }
    if (!placeStream(total)) {
      logW("XP: out of wave ROM for sample %d, skipping!", i);
      continue;
    }
    int basePos = cursor & (XP_BANK_SIZE - 1); // bank-relative offset
    size_t out = (size_t)cursor;
    if (playMode == 1) {
      // backward loop, hardware reverse leg (fetch order = descending
      // addresses): storage is [wrap x12][loop segment forward
      // ls..le)[intro reversed ls-1..0]. The chip descends from the
      // top (source 0) through the intro in source order, then the
      // loop segment backwards, then the wrap cells at the bottom
      // walk the accumulator back to the anchor exactly.
      XpEncoder enc;
      size_t o = (size_t)cursor + total - 1;
      for (unsigned int p = 0; p < ls; p++) {
        pcmRom[o--] = enc.emit(target12(p));
      }
      int anchorPred = enc.pred;
      for (int p = (int)le - 1; p >= (int)ls; p--) {
        pcmRom[o--] = enc.emit(target12((unsigned int)p));
      }
      int residual = anchorPred - enc.pred;
      int chainLen = 0;
      for (int guard = 0; guard < 12 && residual != 0; guard++) {
        int before = enc.pred;
        pcmRom[o--] = enc.emitDelta(residual);
        chainLen++;
        residual -= enc.pred - before;
        if (enc.pred == before) break; // predictor at the rail: accept the residue
      }
      sampleStart[i] = basePos + (int)total - 1;
      sampleLoopCell[i] = basePos + 12 + (int)loopLen - 1;
      // the end register stops at the last wrap-chain cell: the
      // reserved filler cells below it never play
      sampleEndCell[i] = basePos + 12 - chainLen;
      samplePitchRatio[i] = (float)(loopLen + (unsigned int)chainLen) / (float)loopLen;
    } else if (playMode == 2) {
      // ping-pong loop, hardware alternate leg: forward layout, the
      // chip bounces between the loop cells (boundary cells fetch
      // twice per round trip), so the loop delta sum must be
      // exactly zero: the anchor cell targets the loop-end value,
      // the final loop cell targets the anchor predictor, and the
      // penultimate emitted value is nudged by the smallest amount
      // that makes both its delta and the closing delta exactly
      // representable (the LP exactness lesson - otherwise the
      // residue doubles every round trip until the rail flips).
      XpEncoder enc;
      for (unsigned int p = 0; p < ls; p++) {
        pcmRom[out++] = enc.emit(target12(p));
      }
      int anchorPred = enc.pred;
      if (loopLen == 1) {
        pcmRom[out++] = enc.emit(anchorPred); // delta 0: stable park
      } else {
        int predBeforePenult = 0;
        size_t outPenult = 0;
        for (unsigned int p = ls; p < le; p++) {
          if (p == le - 2) {
            predBeforePenult = enc.pred;
            outPenult = out;
          }
          if (p == le - 1) {
            int curPred = enc.pred;
            for (int ad = 0; ad <= 512; ad++) {
              bool found = false;
              for (int sgn = -1; sgn <= 1 && !found; sgn += 2) {
                if (ad == 0 && sgn > 0) continue;
                int cand = curPred + sgn * ad;
                if (cand < -2047 || cand > 2047) continue;
                int d1 = cand - predBeforePenult;
                int d2 = anchorPred - cand;
                if (xpDecDelta(xpEncDelta(d1)) == d1 && xpDecDelta(xpEncDelta(d2)) == d2) {
                  pcmRom[outPenult] = (uint8_t)xpEncDelta(d1);
                  enc.pred = cand;
                  found = true;
                }
              }
              if (found) break;
            }
            pcmRom[out++] = enc.emit(anchorPred);
          } else {
            int goal = (p == ls) ? target12(le - 1) : target12(p);
            pcmRom[out++] = enc.emit(goal);
          }
        }
      }
      sampleStart[i] = basePos;
      sampleLoopCell[i] = basePos + (int)ls;
      sampleEndCell[i] = basePos + (int)le - 1;
    } else {
      XpEncoder enc;
      int anchorPred = 0; // predictor value just before the loop cell
      for (unsigned int p = 0; p < le; p++) {
        if (p == ls) anchorPred = enc.pred;
        pcmRom[out++] = enc.emit(target12(p));
      }
      unsigned int written = le;
      if (loop) {
        // loop anchor: the accumulator integrates across the wrap
        // and never resets, so the loop deltas must sum to exactly
        // zero or every repeat shifts the waveform by the residue
        // (until the 18-bit register sign-flips: loud clicks).
        // wrap bytes after the loop region walk the predictor back
        // to its loop-entry value: a greedy closest-delta chain,
        // exact because the dense small ranges finish the residue
        // and each step at least halves it
        int residual = anchorPred - enc.pred;
        for (int guard = 0; residual != 0 && guard < 12; guard++) {
          int before = enc.pred;
          pcmRom[out++] = enc.emitDelta(residual);
          written++;
          residual -= enc.pred - before;
          if (enc.pred == before) break; // predictor at the rail: accept the residue
        }
        sampleEndCell[i] = basePos + (int)written - 1;
        sampleLoopCell[i] = basePos + (int)ls;
        samplePitchRatio[i] = (float)(written - ls) / (float)loopLen;
      } else {
        // decay tail: walk the predictor to zero (plain zero padding
        // would hold the last DC level); the end cell then stalls
        // on a zero-delta byte: silence
        pcmRom[out++] = enc.emit(enc.pred * 3 / 4);
        written++;
        pcmRom[out++] = enc.emit(enc.pred / 2);
        written++;
        pcmRom[out++] = enc.emit(0);
        written++;
        pcmRom[out++] = 0; // stall byte: delta exactly zero
        written++;
        sampleEndCell[i] = basePos + (int)written - 1;
        sampleLoopCell[i] = sampleEndCell[i];
      }
      sampleStart[i] = basePos;
    }
    sampleRomBank[i] = cursor >> 20;
    samplePlayMode[i] = (char)playMode;
    sampleLooped[i] = loop ? 1 : 0;
    sampleLoaded[i] = 1;
    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_SAMPLE, s->name, i,
                                              (size_t)cursor, (size_t)cursor + total));
    cursor += (int)total;
  }
  romUsed = (size_t)cursor;
  // the reserved delta-scalar table at the head of every bank
  for (int b = 0; b < XP_ROM_SIZE / XP_BANK_SIZE; b++) {
    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_RESERVED, "Delta scalars", -1,
                                              (size_t)b * XP_BANK_SIZE, (size_t)b * XP_BANK_SIZE + XP_BANK_DATA_BASE));
  }
  memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_RESERVED, "Silent region", -1,
                                            XP_SILENT_POS, XP_SILENT_POS + 256));
  memCompo.used = romUsed;
  memCompo.memory = pcmRom.data();
  // the core holds a raw pointer into pcmRom: re-map after a rebuild
  // and park every voice (their address registers are stale now)
  for (int cs = 0; cs < XP_CS_COUNT; cs++) {
    xp->mapWaveRom(cs, pcmRom.data() + (size_t)cs * XP_CS_SIZE, XP_CS_SIZE, xpLib::XP::PhysicalWaveRomWidth::bits8);
  }
  memset(relMask, 0, sizeof(relMask));
  for (int i = 0; i < XP_CHANS; i++) {
    xp->hostWrite((uint16_t)(0x3900 + (i >> 4) * 2), 0);
    chan[i].voiceOn = false;
  }
}

void DivPlatformXP::setFlags(const DivConfig& flags) {
  rate = XP_RATE;
}

int DivPlatformXP::init(DivEngine* p, int channels, int sugRate, const DivConfig& flags) {
  parent = p;
  dumpWrites = false;
  skipRegisterWrites = false;

  for (int i = 0; i < XP_CHANS; i++) {
    isMuted[i] = false;
    oscBuf[i] = new DivDispatchOscBuffer;
  }
  setFlags(flags);
  notifyPitchTable();
  reset();

  return XP_CHANS;
}

void DivPlatformXP::reset() {
  xp->reset();
  if (regPool.size() < 0x4000) regPool.assign(0x4000, 0);
  memset(regPool.data(), 0, regPool.size());
  // XP::reset wipes the whole state (including the DSP program):
  // reload the statics on the fresh chip. the DSP program state
  // returns to the bypass defaults (patterns re-select it).
  dspType = 0;
  dspTimeByte = 128;
  dspFeedbackByte = 128;
  dspMixByte = 160;
  initChipStatics();
  for (int i = 0; i < XP_CHANS; i++) {
    chan[i] = DivPlatformXP::Channel(parent->song.compatFlags.linearPitch);
    chan[i].pitchTable = &pitchTable;
    chan[i].std.setEngine(parent);
  }

  // assemble slot 0 (for the editor's diagnostics; the running
  // program stays bypass until 30xx selects a custom one - other
  // slots assemble on demand in tick())
  reloadDSP(0);
  forceIns();
}

void DivPlatformXP::onSongLoop() {
}

void DivPlatformXP::quit() {
  for (int i = 0; i < XP_CHANS; i++) {
    delete oscBuf[i];
  }
}

DivPlatformXP::DivPlatformXP():
  romUsed(0),
  dspType(0),
  dspCustomSlot(-1),
  dspTimeByte(128),
  dspFeedbackByte(128),
  dspMixByte(160) {
  memset(relMask, 0, sizeof(relMask));
  memset(isMuted, 0, sizeof(isMuted));
  memset(dspCustomPram, 0, sizeof(dspCustomPram));
  memset(dspCustomCram, 0, sizeof(dspCustomCram));
  dspCustomSteps = 0;
  dspCustomOk = false;
  pcmRom.assign(XP_ROM_SIZE, 0);
  xp = new xpLib::XP;
  for (int cs = 0; cs < XP_CS_COUNT; cs++) {
    xp->mapWaveRom(cs, pcmRom.data() + (size_t)cs * XP_CS_SIZE, XP_CS_SIZE, xpLib::XP::PhysicalWaveRomWidth::bits8);
  }
  initChipStatics();
  regPool.assign(0x4000, 0);
  memCompo.name = "Wave ROM";
  memCompo.capacity = XP_ROM_SIZE;
  memCompo.memory = pcmRom.data();
}

DivPlatformXP::~DivPlatformXP() {
  delete xp;
}
