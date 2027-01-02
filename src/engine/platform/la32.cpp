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
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* Roland LA32 (Fujitsu MB87136A) partial synthesizer platform.
 *
 * The chip (gearmulator/Nuked-MT32 core in sound/la32/, frozen) is 32
 * time-multiplexed partial slots; one frame of 32 slots is one output
 * sample, so the chip rate is 32000 Hz. Each Furnace channel here is one
 * partial slot. Synth partials (square/sawtooth) and PCM partials
 * (1 MiB wave ROM built from the song's samples, encoded in the chip's
 * 14-bit log format - encoder law measured in test/la32/probe_la32.cpp).
 * With "use sample" on the partial always plays the sample (a sample
 * that did not fit the ROM plays the reserved silent page - never a
 * synth fallback). Without it, the wave is square/sawtooth from the
 * instrument slider, or from the Type macro (Ex1) when present; the
 * synth type can switch live mid-note without retriggering (measured
 * in test/la32/probe_switch.cpp).
 *
 * Pitch: the pitch register is a straight log2 (fraction in 1/4096
 * octave). Measured: freq = 32000 * exp2Fixed(word) / 2^19 with
 * exp2Fixed(word) ~= 8 * 2^(word/4096), i.e. word =
 * round(4096 * log2(freq / 0.48828125)). The sawtooth partial rings an
 * octave above the square fundamental for the same word (measured), so
 * saw partials are programmed one octave lower.
 *
 * Envelopes: the chip's two ramps per partial are driven by stage chains
 * (DivInstrumentLA32). Ramp A offsets the synth cutoff, ramp B is the
 * amplitude. Stage completion is polled from the ramp counters once per
 * rendered frame; on completion the next stage (or the loop region) is
 * programmed, and a finished chain is held with rate 0.
 *
 * Key-on retrigger: the host cannot write the ramp counters or the phase,
 * but the chip zeroes both while the partial is inactive (octave F, with
 * the ramp-B preset at 0 as the MT-32 family leaves it). keyOnChip
 * therefore deactivates the partial for exactly one rendered frame, and
 * stepEnvelopes() then programs pitch and the first stages - the same
 * retrigger the MT-32 firmware gets from its note-off/note-on writes.
 *
 * Note-off vs note release (same rule as the GP platform):
 *   OFF (plain key-off) - hard cut: pitch octave F, dead at once.
 *   === (note release)  - runs the instrument's release chain on ramp B
 *                         (if enabled), then deactivates the partial.
 *
 * Volume: the chip has no second volume stage (the group modulation
 * amplitude word is shared by 8 partials), so ramp B target levels are
 * scaled by the channel volume when a stage is programmed.
 */

#include "la32.h"
#include "../engine.h"
#include "../../ta-log.h"
#include <string.h>
#include <math.h>

// reserved last page of the 1 MiB wave ROM: empty and not-loaded
// samples read it, so they stay silent instead of aliasing a window
static const int LA32_SILENT_PAGE = 255;

// wavetable pages are reserved from the silent page downward, one
// 2048-sample page per channel (channel 0 -> page 254, ..., channel 31
// -> page 223; 128 KiB total). samples pack into pages below this base.
static const int LA32_WAVE_PAGE_BASE = 223;
static int la32WavePage(int ch) {
  return 254 - (ch & 31);
}

#define LA32_RATE 32000
#define LA32_CHANS 32

// register files (word-granular bus, see la32Lib::LA32::write)
#define LA32_R0_RAMP_A 0
#define LA32_R1_SYNTH 1
#define LA32_R2_RAMP_B 2
#define LA32_R3_PITCH 3
#define LA32_R4_CTRL 4
#define LA32_R5_MOD 5

void DivPlatformLA32::regWrite(uint32_t addr, uint8_t val) {
  la32.write(addr, val);
  if (addr < 0x200) regPool[addr] = val;
}

void DivPlatformLA32::writeWord(int ch, int file, unsigned short word) {
  uint32_t offset = (file * 0x40) + (ch & 31) * 2;
  regWrite(offset, (uint8_t)(word & 0xff));
  regWrite(offset + 1, (uint8_t)(word >> 8));
}

int DivPlatformLA32::rampLevel(int ch, int which) {
  return (int)((la32.voice(ch).state.rampCounter[which] >> 18) & 0xff);
}

void DivPlatformLA32::programRamp(int ch, int which, int level, int rate) {
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  // the Ex8 macro overrides the ramp A (filter) rate of every stage
  if (which == 0 && chan[ch].effRampARate >= 0) rate = chan[ch].effRampARate;
  // the Ex9 macro overrides the ramp B (amplitude) rate of every stage
  if (which == 1 && chan[ch].effRampBRate >= 0) rate = chan[ch].effRampBRate;
  int rawLevel = level;
  if (which == 1) {
    // the ramp level is a 14-bit LOG level (level << 6, the same law as
    // the PCM samples: amplitude doubles every 1024 tv units = every
    // 16 level units - measured in test/la32/probe_la32.cpp), so the
    // tracker volume is baked in as a level offset, not a multiplier:
    // halving the volume lowers the target by 16 levels. Level 0 is
    // ~96 dB down, inaudible, which covers volume 0.
    int ov = chan[ch].outVol;
    if (ov < 0) ov = 0;
    if (ov > 255) ov = 255;
    if (ov < 255) {
      if (ov == 0) {
        level = 0;
      } else {
        level += (int)lround(16.0 * (log((double)ov / 255.0) / log(2.0)));
        if (level < 0) level = 0;
        if (level > 255) level = 255;
      }
    }
  }
  int cur = rampLevel(ch, which);
  bool down = level < cur;
  writeWord(ch, which ? LA32_R2_RAMP_B : LA32_R0_RAMP_A,
            (unsigned short)((level << 8) | (down ? 0x80 : 0) | (rate & 0x7f)));
  int& tgt = which ? chan[ch].rampBTarget : chan[ch].rampATarget;
  int& dir = which ? chan[ch].rampBDir : chan[ch].rampADir;
  bool& zero = which ? chan[ch].rampBZero : chan[ch].rampAZero;
  if (which == 1) {
    chan[ch].rampBStageLevel = rawLevel;
    chan[ch].rampBStageRate = rate & 0x7f;
    chan[ch].rampBProgrammed = true;
    chan[ch].lastOutVol = chan[ch].outVol;
  }
  if ((rate & 0x7f) != 0) {
    tgt = level;
    dir = down ? -1 : 1;
    zero = false;
  } else {
    // rate 0 freezes the chip counter: the stage can only "complete" if
    // the counter already sits at the target - advance it next frame
    tgt = -1;
    zero = true;
  }
}

void DivPlatformLA32::programStage(int ch, int which) {
  // ramp A is not chain-driven while a PCM partial uses it as the parked
  // wave-1 gain (parked at 0) or while the Ex5 macro owns its level
  if (which == 0 && (chan[ch].type == 2 || chan[ch].type == 3 || chan[ch].rampAByMacro)) return;
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LA32);
  DivInstrumentLA32Envelope& env = which == 0 ? ins->la32.rampA
    : (chan[ch].inRelease ? ins->la32.rel : ins->la32.rampB);
  unsigned char& pos = which == 0 ? chan[ch].rampAPos
    : (chan[ch].inRelease ? chan[ch].relPos : chan[ch].rampBPos);
  if (env.point.empty()) {
    holdRamp(ch, which);
    return;
  }
  const DivInstrumentLA32Point& p = env.point[pos];
  int rate = p.rate;
  // a 22xx/24xx rate captured for this note overrides every chain stage
  // after the first (the attack stage keeps the instrument rate); the
  // Ex8/Ex9 macro overrides still win inside programRamp
  if (chan[ch].rampFirstDone[which] && chan[ch].fxRampRateNote[which] >= 0) {
    rate = chan[ch].fxRampRateNote[which];
  }
  programRamp(ch, which, p.level, rate);
  chan[ch].rampFirstDone[which] = true;
}

// hold the ramp where it is: rate 0 freezes the counter (and the chip
// stops presenting the reached-target event)
void DivPlatformLA32::holdRamp(int ch, int which) {
  int& tgt = which ? chan[ch].rampBTarget : chan[ch].rampATarget;
  int level = tgt >= 0 ? tgt : rampLevel(ch, which);
  writeWord(ch, which ? LA32_R2_RAMP_B : LA32_R0_RAMP_A,
            (unsigned short)(level << 8));
  tgt = -1;
}

void DivPlatformLA32::advanceChain(int ch, int which) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LA32);
  DivInstrumentLA32Envelope& env = which == 0 ? ins->la32.rampA
    : (chan[ch].inRelease ? ins->la32.rel : ins->la32.rampB);
  unsigned char& pos = which == 0 ? chan[ch].rampAPos
    : (chan[ch].inRelease ? chan[ch].relPos : chan[ch].rampBPos);
  if (env.point.empty()) {
    holdRamp(ch, which);
    return;
  }
  if (pos + 1 < (int)env.point.size()) {
    pos++;
  } else if (env.loopEnd != 255 && env.loopEnd < (int)env.point.size() &&
             env.loopStart <= env.loopEnd && env.loopStart < (int)env.point.size()) {
    pos = env.loopStart;
  } else {
    if (which == 1 && chan[ch].inRelease) {
      // release finished: deactivate the partial
      chan[ch].inRelease = false;
      chan[ch].rampBTarget = -1;
      chan[ch].activePitch = false;
      writeWord(ch, LA32_R3_PITCH, 0xf000);
    } else {
      holdRamp(ch, which);
    }
    return;
  }
  programStage(ch, which);
}

// a ramp stage finished: a manual (23xx/25xx effect) ramp just holds
// its level - the envelope chain resumes on the next note - while a
// chain ramp advances to its next stage
void DivPlatformLA32::completeRamp(int ch, int which) {
  if (chan[ch].manualRamp[which]) {
    chan[ch].manualRamp[which] = false;
    holdRamp(ch, which);
    return;
  }
  advanceChain(ch, which);
}

// per-frame envelope sequencer: the ramps step once per chip frame (per
// slot), so stage completion is detected here, not at tick rate
void DivPlatformLA32::stepEnvelopes() {
  for (int i = 0; i < LA32_CHANS; i++) {
    if (chan[i].pendingPitch) {
      // one inactive frame has passed (counters and phase zeroed by the
      // chip): now activate with the real pitch and the first stages
      chan[i].pendingPitch = false;
      writePitch(i);
      chan[i].activePitch = !isMuted[i];
      if (chan[i].activePitch) {
        if (chan[i].type == 2 || chan[i].type == 3) {
          // PCM/wavetable: park ramp A (the wave-1 gain stays at 0; the
          // sample is played through wave 2 with the ramp B envelope)
          writeWord(i, LA32_R0_RAMP_A, 0);
          chan[i].rampATarget = -1;
        } else if (chan[i].rampAByMacro) {
          writeRampAMacro(i);
        } else {
          programStage(i, 0);
        }
        programStage(i, 1);
      }
    }
    if (!chan[i].activePitch) continue;
    // ramp A is parked (PCM/wavetable) or macro-owned: no chain advance
    if (chan[i].type == 2 || chan[i].type == 3 || chan[i].rampAByMacro) {
      chan[i].rampAZero = false;
    } else
    // a rate-0 stage never moves the chip counter, so it completes at
    // once (once per frame - a rate-0 loop region must not spin here)
    if (chan[i].rampAZero) {
      chan[i].rampAZero = false;
      completeRamp(i, 0);
    }
    if (chan[i].rampBZero) {
      chan[i].rampBZero = false;
      completeRamp(i, 1);
    }
    for (int which = 0; which < 2; which++) {
      int tgt = which ? chan[i].rampBTarget : chan[i].rampATarget;
      if (tgt < 0) continue;
      int dir = which ? chan[i].rampBDir : chan[i].rampADir;
      int lvl = rampLevel(i, which);
      if ((dir < 0 && lvl <= tgt) || (dir > 0 && lvl >= tgt)) {
        completeRamp(i, which);
      }
    }
  }
}

void DivPlatformLA32::writePitch(int ch) {
  double hz = chan[ch].freq / 1024.0;
  if ((chan[ch].type == 2 && chan[ch].sample >= 0 && chan[ch].sample < parent->song.sampleLen) || chan[ch].type == 3) {
    // PCM: the pitch word sets the sample advance per frame
    // (exp2Fixed(word)/256 samples). The sample plays at its center rate
    // at note 108 (C-4, 261.63 Hz at A440 tuning), scaled by the note
    // frequency ratio - the same convention as the sample pitch tables.
    // Wavetables (type 3) are stretched over the whole 2048-sample
    // reserved page, so one page is one cycle: the advance is simply
    // freq * 2048 samples per second.
    double adv;
    if (chan[ch].type == 3) {
      adv = hz * 2048.0 / (double)LA32_RATE;
    } else {
      DivSample* smp = parent->song.sample[chan[ch].sample];
      double rate = smp->centerRate >= 1 ? (double)smp->centerRate : parent->getCenterRate();
      // fixed A4=440 reference: hz already carries the song tuning
      // (pitchTable is built from it), so scaling baseHz by the tuning
      // as well would cancel it out and ignore the A-4 setting entirely
      double baseHz = 261.6255653;
      adv = rate * (hz / baseHz) / (double)LA32_RATE;
    }
    double incr = adv * 256.0;
    int word = 0;
    if (incr > 0.0) {
      double v = 4096.0 * (log(incr / 8.0) / log(2.0));
      if (v < 0) v = 0;
      if (v > 0xefff) v = 0xefff;
      word = (int)(v + 0.5);
    }
    chan[ch].regPitch = (unsigned short)word;
    writeWord(ch, LA32_R3_PITCH, isMuted[ch] ? 0xf000 : (unsigned short)word);
    return;
  }
  int word = 0;
  if (hz > 0.0) {
    double v = 4096.0 * (log(hz / 0.48828125) / log(2.0));
    if (v < 0) v = 0;
    if (v > 0xefff) v = 0xefff;
    word = (int)(v + 0.5);
  }
  if (chan[ch].type == 1) {
    // the sawtooth partial rings an octave above the square fundamental
    // for the same pitch word (measured in test/la32/probe_la32.cpp)
    word -= 0x1000;
    if (word < 0) word = 0;
  }
  chan[ch].regPitch = (unsigned short)word;
  writeWord(ch, LA32_R3_PITCH, isMuted[ch] ? 0xf000 : (unsigned short)word);
}

int DivPlatformLA32::chipPanFromPanLR(int panL, int panR) {
  int sum = panL + panR;
  int pan = 3;
  if (sum > 0) pan = (panL * 7 + sum / 2) / sum;
  if (pan < 0) pan = 0;
  if (pan > 7) pan = 7;
  return pan;
}

void DivPlatformLA32::writePan(int ch) {
  chan[ch].regR4 = (chan[ch].regR4 & ~7) | (unsigned short)(chan[ch].chipPan & 7);
  writeWord(ch, LA32_R4_CTRL, chan[ch].regR4);
}

bool DivPlatformLA32::sampleUsable(int s) {
  return s >= 0 && s < (int)sampleLoaded.size() && sampleLoaded[s];
}

// Resolve the effective partial state (type, sample, synth parameters)
// from the instrument and the current macro values. Called at key-on
// (after the tick's macro advance, so first macro values are in) and on
// instrument change. Macro assignment: Ex1 type (0 square, 1 sawtooth -
// only consulted WITHOUT "use sample"), Ex2 cutoff, Ex3 resonance,
// Ex4 resonance decay, Ex5 ramp A level, Ex6 pulse width, Ex7 ring,
// Ex8 ramp A rate, Ex9 ramp B rate, PanL slot = single 8-level pan macro.
void DivPlatformLA32::refreshInsParams(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LA32);
  chan[ch].sample = -1;
  if (ins->amiga.useSample) {
    short s = ins->amiga.getSample(chan[ch].note);
    if (s >= 0) chan[ch].sample = s;
  }
  int t;
  if (chan[ch].fxType >= 0) {
    // 20xx mode effect wins over the instrument wave / type setup
    // (useSample, useWavetable and the Type macro alike); sample
    // mode is not reachable through 20xx (fxType is never 2)
    t = chan[ch].fxType == 3 ? 3 : (chan[ch].fxType & 1);
  } else if (ins->la32.useWavetable) {
    // wavetable stretched over the channel's reserved ROM page,
    // played as a looped PCM partial (see writeWavePage)
    t = 3;
  } else if (ins->amiga.useSample) {
    // always PCM: when the sample is not loaded the partial reads the
    // reserved silent page (see writePartialRegs) - no synth fallback
    t = 2;
  } else {
    t = ins->la32.wave == 1 ? 1 : 0;
    if (ins->std.ex1Macro.len > 0) {
      int v = chan[ch].std.ex1.val;
      if (v < 0) v = 0;
      if (v > 1) v = 1;
      t = v;
    }
  }
  chan[ch].type = t;
  if (t == 3) {
    chan[ch].ws.init(ins,256,255,chan[ch].insChanged);
    if (ins->std.waveMacro.len > 0) chan[ch].wave = chan[ch].std.wave.val;
    if (chan[ch].wave < 0) chan[ch].wave = 0;
    chan[ch].ws.changeWave1(chan[ch].wave);
    chan[ch].wavePageDirty = true;
  }
  chan[ch].effRampARate = ins->std.ex8Macro.len > 0 ? (chan[ch].std.ex8.val & 127) : -1;
  chan[ch].effRampBRate = ins->std.ex9Macro.len > 0 ? (chan[ch].std.ex9.val & 127) : -1;
  chan[ch].effCutoff = ins->std.ex2Macro.len > 0 ? (chan[ch].std.ex2.val & 255) : ins->la32.cutoff;
  chan[ch].effResonance = ins->std.ex3Macro.len > 0 ? (chan[ch].std.ex3.val & 31) : ins->la32.resonance;
  chan[ch].effResDecay = ins->std.ex4Macro.len > 0 ? (chan[ch].std.ex4.val & 7) : ins->la32.resonanceDecay;
  chan[ch].effPulseWidth = ins->std.ex6Macro.len > 0 ? (chan[ch].std.ex6.val & 255) : ins->la32.pulseWidth;
  chan[ch].effRing = ins->std.ex7Macro.len > 0 ? (chan[ch].std.ex7.val > 0) : ins->la32.ring;
  chan[ch].effOutputPair = ins->la32.outputPair & 3;
  // pattern-effect overrides (21xx/26xx/27xx/28xx/29xx) win over the
  // instrument + macro resolution above
  if (chan[ch].fxPulseWidth >= 0) chan[ch].effPulseWidth = chan[ch].fxPulseWidth;
  if (chan[ch].fxCutoff >= 0) chan[ch].effCutoff = chan[ch].fxCutoff;
  if (chan[ch].fxResonance >= 0) chan[ch].effResonance = chan[ch].fxResonance;
  if (chan[ch].fxResDecay >= 0) chan[ch].effResDecay = chan[ch].fxResDecay;
  if (chan[ch].fxOutputPair >= 0) chan[ch].effOutputPair = chan[ch].fxOutputPair;
  if (chan[ch].fxRing >= 0) chan[ch].effRing = chan[ch].fxRing != 0;
  chan[ch].rampAByMacro = ins->std.ex5Macro.len > 0;
  if (ins->std.panLMacro.len > 0) {
    int p = chan[ch].std.panL.val;
    if (p < 0) p = 0;
    if (p > 7) p = 7;
    chan[ch].chipPan = p;
  }
}

void DivPlatformLA32::writeRampAMacro(int ch) {
  int lvl = chan[ch].std.ex5.val & 255;
  int cur = rampLevel(ch, 0);
  int rate = chan[ch].effRampARate >= 0 ? chan[ch].effRampARate : 0x7f;
  writeWord(ch, LA32_R0_RAMP_A,
            (unsigned short)((lvl << 8) | (lvl < cur ? 0x80 : 0) | (rate & 0x7f)));
  chan[ch].rampATarget = -1;
  chan[ch].rampAZero = false;
}

void DivPlatformLA32::writePartialRegs(int ch) {
  unsigned short pair = (unsigned short)((chan[ch].effOutputPair & 3) << 3);
  if (chan[ch].type == 2 || chan[ch].type == 3) {
    // PCM partial: both waves read the sample's window; wave 1's gain
    // (ramp A) is parked at 0 by the sequencer, so the sample plays
    // through wave 2 with the ramp B amplitude envelope (non-interpolated
    // PCM also ring-modulates correctly, unlike interpolated PCM).
    // a sample that is not loaded (did not fit the ROM, not rendered,
    // or no sample selected) reads the reserved silent page instead:
    // silence, never a synth fallback. wavetable partials (type 3) read
    // the channel's reserved page with a one-page loop window.
    bool loaded;
    int page;
    int nib;
    if (chan[ch].type == 3) {
      loaded = true;
      page = la32WavePage(ch);
      nib = 8; // loop on, one-page window
    } else {
      loaded = sampleUsable(chan[ch].sample);
      page = loaded ? samplePage[chan[ch].sample] : LA32_SILENT_PAGE;
      nib = loaded ? ((sampleLoop[chan[ch].sample] ? 8 : 0) |
                      (sampleWindowLog2[chan[ch].sample] & 7)) : 0;
    }
    writeWord(ch, LA32_R1_SYNTH, (unsigned short)((page << 8) | page));
    unsigned short r4 = (unsigned short)((nib << 12) | (nib << 8) | 0x80 |
                                         (chan[ch].effRing ? 0x20 : 0) | pair);
    chan[ch].regR4 = r4;
    writeWord(ch, LA32_R4_CTRL, r4);
  } else {
    writeWord(ch, LA32_R1_SYNTH,
              (unsigned short)(((unsigned short)chan[ch].effCutoff << 8) | chan[ch].effPulseWidth));
    unsigned short r4 = (unsigned short)((chan[ch].effResDecay << 13) |
                                         (chan[ch].effResonance << 8) |
                                         (chan[ch].type == 1 ? 0x40 : 0) |
                                         (chan[ch].effRing ? 0x20 : 0) | pair);
    chan[ch].regR4 = r4;
    writeWord(ch, LA32_R4_CTRL, r4);
  }
  writePan(ch);
}

// live type switch (Type macro): no retrigger - phase and ramp counters
// keep running (measured in test/la32/probe_switch.cpp); only the ramp
// A role changes, so park it for PCM / resume its chain for synth.
void DivPlatformLA32::applyTypeSwitch(int ch) {
  if (chan[ch].type == 2 || chan[ch].type == 3) {
    writeWord(ch, LA32_R0_RAMP_A, 0);
    chan[ch].rampATarget = -1;
    chan[ch].rampAZero = false;
  } else if (chan[ch].rampAByMacro) {
    writeRampAMacro(ch);
  } else {
    programStage(ch, 0);
  }
  writePartialRegs(ch);
  writePitch(ch);
}

void DivPlatformLA32::keyOnChip(int ch) {
  chan[ch].rampAPos = 0;
  chan[ch].rampBPos = 0;
  chan[ch].relPos = 0;
  chan[ch].rampATarget = -1;
  chan[ch].rampBTarget = -1;
  chan[ch].rampAZero = false;
  chan[ch].rampBZero = false;
  chan[ch].manualRamp[0] = false;
  chan[ch].manualRamp[1] = false;
  for (int w = 0; w < 2; w++) {
    // playback dispatches pattern effects before the note-on, so a
    // 22xx/24xx on this very row is already stored here: capture its
    // rate for this note's stages after the first. a rate set during
    // a previous note (pending long cleared) does not carry over - the
    // new note plays at the instrument stage rates again.
    if (!chan[ch].fxRampRatePending[w]) {
      chan[ch].fxRampRateNote[w] = -1;
    }
    chan[ch].fxRampRatePending[w] = false;
    chan[ch].fxRampRate[w] = -1;
    chan[ch].rampFirstDone[w] = false;
  }
  chan[ch].rampBProgrammed = false;
  chan[ch].rampBStageRate = -1;
  chan[ch].inRelease = false;
  chan[ch].relNote = false;
  chan[ch].activePitch = false;
  // hold the partial inactive for one frame: the chip zeroes the ramp
  // counters and the phase then (see header comment), and stepEnvelopes
  // programs pitch + first stages on the following frame
  chan[ch].pendingPitch = true;
  writeWord(ch, LA32_R3_PITCH, 0xf000);
  refreshInsParams(ch);
  writePartialRegs(ch);
}

// OFF - plain key-off: cut the channel dead, right now.
void DivPlatformLA32::cutChip(int ch) {
  chan[ch].pendingPitch = false;
  chan[ch].activePitch = false;
  chan[ch].inRelease = false;
  chan[ch].rampATarget = -1;
  chan[ch].rampBTarget = -1;
  chan[ch].rampAZero = false;
  chan[ch].rampBZero = false;
  chan[ch].manualRamp[0] = false;
  chan[ch].manualRamp[1] = false;
  chan[ch].fxRampRate[0] = chan[ch].fxRampRate[1] = -1;
  chan[ch].fxRampRateNote[0] = chan[ch].fxRampRateNote[1] = -1;
  chan[ch].fxRampRatePending[0] = chan[ch].fxRampRatePending[1] = false;
  chan[ch].rampFirstDone[0] = chan[ch].rampFirstDone[1] = false;
  chan[ch].wavePageDirty = false;
  writeWord(ch, LA32_R3_PITCH, 0xf000);
}

// === - note release: run the instrument's release chain on ramp B. This
// is the ONLY thing that starts it.
void DivPlatformLA32::releaseChip(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LA32);
  if (ins->la32.relEnable && !ins->la32.rel.point.empty() && chan[ch].activePitch) {
    chan[ch].inRelease = true;
    chan[ch].relPos = 0;
    // freeze ramp A at its current target level
    int aTgt = chan[ch].rampATarget >= 0 ? chan[ch].rampATarget : rampLevel(ch, 0);
    writeWord(ch, LA32_R0_RAMP_A, (unsigned short)(aTgt << 8));
    chan[ch].rampATarget = -1;
    chan[ch].manualRamp[0] = false;
    chan[ch].manualRamp[1] = false;
    // the release chain plays at the instrument's release rates
    chan[ch].fxRampRateNote[1] = -1;
    programStage(ch, 1);
    return;
  }
  cutChip(ch);
}

void DivPlatformLA32::acquire(short** buf, size_t len) {
  for (int i = 0; i < LA32_CHANS; i++) {
    oscBuf[i]->begin(len);
  }

  for (size_t h = 0; h < len; h++) {
    la32Lib::LA32::Outputs o = la32.renderSample();
    // multi-stage envelope sequencer advances at chip rate
    stepEnvelopes();

    // the chip's four stereo pairs are eight real outputs (pair p ->
    // channels 2p/2p+1; o[0..3] are the pair lefts, o[4..7] the rights);
    // the patchbay routes them to master channels, where they can be
    // summed back to stereo or kept apart on a multichannel master
    // one partial at full ramp peaks around 8k in chip units (measured in
    // test/la32/probe_la32.cpp); x2 puts a single voice near full scale
    for (int p = 0; p < 4; p++) {
      int l = o[p] << 1;
      int r = o[4 + p] << 1;
      CLAMP_VAR(l, -32768, 32767);
      CLAMP_VAR(r, -32768, 32767);
      buf[p * 2][h] = l;
      buf[p * 2 + 1][h] = r;
    }

    // oscilloscope: per-partial bus contributions from the chip tap
    // (muted partials write pitch F, so their contribution is 0 already;
    // the isMuted check is kept for belt and braces)
    const auto& taps = la32.slotOutputs();
    for (int i = 0; i < LA32_CHANS; i++) {
      if (isMuted[i]) {
        oscBuf[i]->putSample(h, 0);
      } else {
        int mono = (taps[i][0] + taps[i][1]) >> 1;
        mono <<= 1; // same gain staging as the mix above
        CLAMP_VAR(mono, -32768, 32767);
        oscBuf[i]->putSample(h, mono);
      }
    }
  }

  for (int i = 0; i < LA32_CHANS; i++) {
    oscBuf[i]->end(len);
  }
}

void DivPlatformLA32::tick(bool sysTick) {
  for (int i = 0; i < LA32_CHANS; i++) {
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

    // ramp B targets carry the volume (scaled at programming time), so a
    // volume change on a sounding partial re-programs the current stage.
    // This also covers the first note: playback sends the pattern volume
    // after NOTE_ON, when the channel volume may still read 0.
    if (chan[i].activePitch && chan[i].rampBProgrammed && !chan[i].manualRamp[1] && chan[i].outVol != chan[i].lastOutVol) {
      // volume rescales move promptly (0x7f), NOT at the stage rate:
      // the stage rate governs stage-to-stage envelope moves, but using
      // it here low-passes fast volume macros away - a looping
      // [255,0] volume macro against a slow stage never arrives (the
      // counter just averages the toggling targets). Ex9 still
      // overrides the rate inside programRamp when present.
      programRamp(i, 1, chan[i].rampBStageLevel, 0x7f);
    }

    if (NEW_ARP_STRAT) {
      chan[i].handleArp();
    } else if (chan[i].std.arp.had && !chan[i].rawFreq) {
      if (!chan[i].inPorta) {
        chan[i].baseFreq = chan[i].calcBaseFreq(parent->calcArp(chan[i].note, chan[i].std.arp.val));
      }
      chan[i].freqChanged = true;
    }

    // wavetable frame selection (wave macro) and wave synth advance:
    // a changed output marks the reserved page for rewrite below. no
    // retrigger - the PCM phase keeps running over the new frame.
    if (chan[i].std.wave.had && chan[i].type == 3) {
      if (chan[i].wave != chan[i].std.wave.val || chan[i].ws.activeChanged()) {
        chan[i].wave = chan[i].std.wave.val;
        chan[i].ws.changeWave1(chan[i].wave);
        chan[i].wavePageDirty = true;
      }
    }
    if (chan[i].type == 3 && chan[i].activePitch && chan[i].ws.tick()) {
      chan[i].wavePageDirty = true;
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

    // single pan macro (PanL slot, 8 levels) -> chip pan position.
    // (The per-ear pan macros are intentionally not used on this platform;
    // pan effects / DIV_CMD_PANNING still map onto the same 8 positions.)
    if (chan[i].std.panL.had) {
      int p = chan[i].std.panL.val;
      if (p < 0) p = 0;
      if (p > 7) p = 7;
      chan[i].chipPan = p;
      if (chan[i].activePitch && !chan[i].pendingPitch) writePan(i);
    }

    // partial macros: Ex1 type (live synth switch), Ex2 cutoff, Ex3
    // resonance, Ex4 resonance decay, Ex5 ramp A level, Ex6 pulse width,
    // Ex7 ring, Ex8 ramp A rate, Ex9 ramp B rate.
    // Values are stored into the effective state as they arrive; register
    // writes happen on sounding partials (key-on resolves everything via
    // refreshInsParams).
    {
      DivInstrument* ins = parent->getIns(chan[i].ins, DIV_INS_LA32);
      bool live = chan[i].activePitch && !chan[i].pendingPitch;
      if (!ins->amiga.useSample && !ins->la32.useWavetable && chan[i].std.ex1.had) {
        int nt = chan[i].std.ex1.val;
        if (nt < 0) nt = 0;
        if (nt > 1) nt = 1;
        if (nt != chan[i].type) {
          chan[i].type = nt;
          if (live) applyTypeSwitch(i);
        }
      }
      if (chan[i].std.ex8.had) {
        chan[i].effRampARate = chan[i].std.ex8.val & 127;
        if (live && chan[i].type != 2 && chan[i].type != 3 && !chan[i].manualRamp[0]) {
          if (chan[i].rampAByMacro) {
            writeRampAMacro(i);
          } else {
            programStage(i, 0);
          }
        }
      }
      if (chan[i].std.ex9.had) {
        chan[i].effRampBRate = chan[i].std.ex9.val & 127;
        if (live && !chan[i].manualRamp[1]) programStage(i, 1);
      }
      bool synthDirty = false;
      if (chan[i].std.ex2.had) { chan[i].effCutoff = chan[i].std.ex2.val & 255; synthDirty = true; }
      if (chan[i].std.ex3.had) { chan[i].effResonance = chan[i].std.ex3.val & 31; synthDirty = true; }
      if (chan[i].std.ex4.had) { chan[i].effResDecay = chan[i].std.ex4.val & 7; synthDirty = true; }
      if (chan[i].std.ex6.had) { chan[i].effPulseWidth = chan[i].std.ex6.val & 255; synthDirty = true; }
      if (chan[i].std.ex7.had) { chan[i].effRing = chan[i].std.ex7.val > 0; synthDirty = true; }
      if (synthDirty && live) writePartialRegs(i);
      if (chan[i].std.ex5.had) {
        chan[i].rampAByMacro = true;
        if (live && chan[i].type != 2 && chan[i].type != 3) writeRampAMacro(i);
      }
    }

    // 2Axx/2Bxx pulse width slide and 2Cxx/2Dxx cutoff slide (C64-style):
    // move the effective value by the signed per-tick amount, clamp to
    // 0..255 and store into the fx override so the slid value is what
    // 21xx/26xx state and the next key-on see. stops at xx=00.
    if (sysTick) {
      bool liveNow = chan[i].activePitch && !chan[i].pendingPitch;
      if (chan[i].fxPwSlide != 0) {
        int v = chan[i].effPulseWidth + chan[i].fxPwSlide;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        chan[i].fxPulseWidth = v;
        chan[i].effPulseWidth = v;
        if (liveNow) writePartialRegs(i);
      }
      if (chan[i].fxCutoffSlide != 0) {
        int v = chan[i].effCutoff + chan[i].fxCutoffSlide;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        chan[i].fxCutoff = v;
        chan[i].effCutoff = v;
        if (liveNow) writePartialRegs(i);
      }
    }
  }

  for (int i = 0; i < LA32_CHANS; i++) {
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
        if (chan[i].activePitch && !chan[i].pendingPitch) {
          writePitch(i);
        }
      }
      chan[i].freqChanged = false;
    }
    if (chan[i].insChanged) {
      // instrument change on a sounding partial: re-resolve type/sample/
      // parameters from the new instrument and reprogram registers+pitch
      // (envelopes keep running; the new chains apply from the next note)
      refreshInsParams(i);
      if (chan[i].activePitch && !chan[i].pendingPitch) {
        applyTypeSwitch(i);
      }
      chan[i].insChanged = false;
    }
  }
  // wavetable pages whose synth output changed this tick
  for (int i = 0; i < LA32_CHANS; i++) {
    if (chan[i].type == 3 && chan[i].wavePageDirty) {
      writeWavePage(i);
      chan[i].wavePageDirty = false;
    }
  }
  // a 22xx/24xx not consumed by a key-on this tick was aimed at the
  // still-running note (its rate already applies there via
  // fxRampRateNote); it must not be captured by a later note
  for (int i = 0; i < LA32_CHANS; i++) {
    chan[i].fxRampRatePending[0] = false;
    chan[i].fxRampRatePending[1] = false;
  }
}

int DivPlatformLA32::dispatch(DivCommand c) {
  switch (c.cmd) {
    case DIV_CMD_NOTE_ON: {
      DivInstrument* ins = parent->getIns(chan[c.chan].ins, DIV_INS_LA32);
      chan[c.chan].macroVolMul = 255;
      chan[c.chan].macroPanMul = 255;
      if (c.value2 > 0) {
        chan[c.chan].vol = c.value2;
      }
      if (c.value != DIV_NOTE_NULL) {
        chan[c.chan].note = c.value;
        if (ins->amiga.useSample && !ins->la32.useWavetable) {
          // sample map: the row for the played note carries the note the
          // sample actually sounds at (its freq column), independent of
          // the pattern note. chan.note stays the pattern note -
          // refreshInsParams resolves the sample through it - while
          // pitch starts from the mapped note; sampleNoteDelta carries
          // the offset into legato/porta/arp, which arrive in
          // pattern-note space (same convention as PCE/Amiga).
          chan[c.chan].sampleNote = c.value;
          int mapped = ins->amiga.getFreq(c.value);
          chan[c.chan].sampleNoteDelta = mapped - c.value;
          chan[c.chan].baseFreq = chan[c.chan].calcBaseFreq(mapped);
        } else {
          chan[c.chan].sampleNote = DIV_NOTE_NULL;
          chan[c.chan].sampleNoteDelta = 0;
          chan[c.chan].baseFreq = chan[c.chan].calcBaseFreq(c.value);
        }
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
      // OFF - plain key-off. Hard cut, NO release envelope.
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
      // macro release: releases the tracker macros only, NOT the release
      // envelope (same rule as the === handling above)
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
        // pattern-effect overrides (20xx-29xx and the slides) belong
        // to the old instrument's era: drop them so the new
        // instrument's parameters and macros resolve cleanly in the
        // tick (effects must not settle across an instrument
        // change). later effects on this row re-arm as needed.
        chan[c.chan].fxType = -1;
        chan[c.chan].fxPulseWidth = -1;
        chan[c.chan].fxCutoff = -1;
        chan[c.chan].fxResonance = -1;
        chan[c.chan].fxResDecay = -1;
        chan[c.chan].fxOutputPair = -1;
        chan[c.chan].fxRing = -1;
        chan[c.chan].fxPwSlide = 0;
        chan[c.chan].fxCutoffSlide = 0;
      }
      break;
    case DIV_CMD_PITCH:
      // pitch offset (E5xx fine pitch, vibrato): chan.pitch is in 1/128
      // semitone in linear mode; tick() applies it via calcFreq()
      chan[c.chan].pitch=c.value;
      chan[c.chan].freqChanged=true;
      break;
    case DIV_CMD_NOTE_PORTA: {
      // pitch slides (01xy/02xy/E1xy/E2xy) and tone portamento (03xy):
      // step baseFreq toward the target by c.value per tick; the engine
      // stops when we return 2 (target reached). baseFreq units are
      // note<<7 in linear pitch mode (speed 255 ~= 2 semitones/tick).
      int destFreq=chan[c.chan].calcBaseFreq(c.value2+chan[c.chan].sampleNoteDelta);
      bool return2=false;
      if (destFreq>chan[c.chan].baseFreq) {
        chan[c.chan].baseFreq+=c.value;
        if (chan[c.chan].baseFreq>=destFreq) {
          chan[c.chan].baseFreq=destFreq;
          return2=true;
        }
      } else {
        chan[c.chan].baseFreq-=c.value;
        if (chan[c.chan].baseFreq<=destFreq) {
          chan[c.chan].baseFreq=destFreq;
          return2=true;
        }
      }
      chan[c.chan].freqChanged=true;
      if (return2) {
        chan[c.chan].inPorta=false;
        return 2;
      }
      break;
    }
    case DIV_CMD_LEGATO: {
      // instant pitch change without retriggering (arpeggio 0xy, legato
      // notes, portamento arrival): envelopes and phase keep running,
      // only the pitch register moves (applied in tick())
      chan[c.chan].baseFreq=chan[c.chan].calcBaseFreq(c.value+chan[c.chan].sampleNoteDelta+((HACKY_LEGATO_MESS)?(chan[c.chan].std.arp.val-12):(0)));
      chan[c.chan].note=c.value;
      chan[c.chan].freqChanged=true;
      break;
    }
    case DIV_CMD_PRE_PORTA:
      // let the arp macro know a slide is starting/stopping (old arp
      // strategy only; with NEW_ARP_STRAT the engine drives arpeggio
      // via LEGATO and this is inert)
      if (chan[c.chan].active && c.value2) {
        if (parent->song.compatFlags.resetMacroOnPorta) chan[c.chan].macroInit(parent->getIns(chan[c.chan].ins,DIV_INS_LA32));
      }
      if (!chan[c.chan].inPorta && c.value && !parent->song.compatFlags.brokenPortaArp && chan[c.chan].std.arp.will && !NEW_ARP_STRAT) {
        chan[c.chan].baseFreq=chan[c.chan].calcBaseFreq(chan[c.chan].note);
      }
      chan[c.chan].inPorta=c.value;
      break;
    case DIV_CMD_WAVE:
      // wavetable selection (engine wave macro path); the page itself
      // is rewritten in tick() once the synth output settles
      chan[c.chan].wave = c.value;
      if (chan[c.chan].type == 3) {
        chan[c.chan].ws.changeWave1(c.value);
        chan[c.chan].wavePageDirty = true;
      }
      break;
    case DIV_CMD_LA32_MODE: {
      // 20xx: partial mode (0 square, 1 sawtooth, 3 wavetable) -
      // wins over the instrument setup and is stored for the next
      // key-on too, like the other 2xxx overrides. value 2 (sample)
      // is cut off: 20xx never switches a channel into sample mode.
      int nt = c.value & 3;
      if (nt == 2) return 1;
      chan[c.chan].fxType = nt;
      if (nt != chan[c.chan].type) {
        if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) {
          // full re-resolve first (the wavetable mode needs its
          // wave synth state initialized), then switch the registers
          refreshInsParams(c.chan);
          applyTypeSwitch(c.chan);
        } else {
          chan[c.chan].type = nt;
        }
      }
      return 1;
    }
    case DIV_CMD_LA32_PULSE_WIDTH:
      // 21xx: pulse width, live (stored for the next key-on too)
      chan[c.chan].fxPulseWidth = c.value & 255;
      chan[c.chan].effPulseWidth = c.value & 255;
      if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) writePartialRegs(c.chan);
      return 1;
    case DIV_CMD_LA32_CUTOFF:
      // 26xx: cutoff, live
      chan[c.chan].fxCutoff = c.value & 255;
      chan[c.chan].effCutoff = c.value & 255;
      if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) writePartialRegs(c.chan);
      return 1;
    case DIV_CMD_LA32_RESONANCE:
      // 27xx: bits 0-4 resonance, bits 5-7 resonance decay, live
      chan[c.chan].fxResonance = c.value & 31;
      chan[c.chan].fxResDecay = (c.value >> 5) & 7;
      chan[c.chan].effResonance = chan[c.chan].fxResonance;
      chan[c.chan].effResDecay = chan[c.chan].fxResDecay;
      if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) writePartialRegs(c.chan);
      return 1;
    case DIV_CMD_LA32_OUTPUT_PAIR:
      // 28xx: output pair, live
      chan[c.chan].fxOutputPair = c.value & 3;
      chan[c.chan].effOutputPair = c.value & 3;
      if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) writePartialRegs(c.chan);
      return 1;
    case DIV_CMD_LA32_RING:
      // 29xx: ring modulation, live
      chan[c.chan].fxRing = c.value ? 1 : 0;
      chan[c.chan].effRing = c.value != 0;
      if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) writePartialRegs(c.chan);
      return 1;
    case DIV_CMD_LA32_PW_SLIDE:
      // 2Axx/2Bxx: pulse width slide, xx units per tick (value2 = direction);
      // 2A00/2B00 stops the slide. applied in tick()
      chan[c.chan].fxPwSlide = c.value * c.value2;
      return 1;
    case DIV_CMD_LA32_CUTOFF_SLIDE:
      // 2Cxx/2Dxx: filter cutoff slide, xx units per tick (value2 =
      // direction); 2C00/2D00 stops the slide. applied in tick()
      chan[c.chan].fxCutoffSlide = c.value * c.value2;
      return 1;
    case DIV_CMD_LA32_RAMP_B_RATE:
    case DIV_CMD_LA32_RAMP_A_RATE: {
      // 22xx/24xx: the rate (bits 0-6) always takes effect - it is
      // armed for the next 23xx/25xx and, while a ramp target is
      // active, the running ramp is reprogrammed at the new rate at
      // once (target and direction unchanged). the direction bit
      // (bit 7) writes the target byte itself: up (0) aims the ramp
      // at 255, down (1) at 0, so it crawls to that extreme from
      // anywhere. that only happens while no ramp target is active
      // (idle or just reached); with a target active the bit is
      // ignored.
      int which = c.cmd == DIV_CMD_LA32_RAMP_A_RATE ? 0 : 1;
      int tgt = which ? chan[c.chan].rampBTarget : chan[c.chan].rampATarget;
      chan[c.chan].fxRampRate[which] = c.value & 127;
      // the rate also becomes this note's chain-stage override (stages
      // after the first; see programStage). pending marks it as set in
      // the current row batch so a same-row note-on captures it in
      // keyOnChip instead of resetting to the instrument rates.
      chan[c.chan].fxRampRateNote[which] = c.value & 127;
      chan[c.chan].fxRampRatePending[which] = true;
      bool live = chan[c.chan].activePitch && !chan[c.chan].pendingPitch &&
                  !(which == 0 && (chan[c.chan].type == 2 || chan[c.chan].type == 3 || chan[c.chan].rampAByMacro));
      if (tgt < 0) {
        if (live) {
          chan[c.chan].manualRamp[which] = true;
          programRamp(c.chan, which, (c.value >> 7) & 1 ? 0 : 255, c.value & 127);
        }
      } else if (live) {
        int lvl = which ? chan[c.chan].rampBStageLevel : tgt;
        programRamp(c.chan, which, lvl, c.value & 127);
      }
      return 1;
    }
    case DIV_CMD_LA32_RAMP_B_TARGET:
    case DIV_CMD_LA32_RAMP_A_TARGET: {
      // 23xx/25xx: manual ramp target at the armed rate (or the current
      // stage rate). completion holds the level; the envelope chain
      // resumes on the next note. ramp A targets are ignored on PCM
      // partials (ramp A is parked there) and while the Ex5 macro owns
      // the ramp A level.
      int which = c.cmd == DIV_CMD_LA32_RAMP_A_TARGET ? 0 : 1;
      if (chan[c.chan].activePitch && !chan[c.chan].pendingPitch) {
        if (which == 0 && (chan[c.chan].type == 2 || chan[c.chan].type == 3 || chan[c.chan].rampAByMacro)) return 1;
        int rate = chan[c.chan].fxRampRate[which];
        if (rate < 0) rate = chan[c.chan].fxRampRateNote[which];
        if (rate < 0) {
          rate = (which == 1 && chan[c.chan].rampBStageRate >= 0) ? chan[c.chan].rampBStageRate : 0x40;
        }
        chan[c.chan].manualRamp[which] = true;
        programRamp(c.chan, which, c.value & 255, rate);
      }
      return 1;
    }
    case DIV_CMD_PANNING:
      chan[c.chan].panL = c.value;
      chan[c.chan].panR = c.value2;
      chan[c.chan].chipPan = chipPanFromPanLR(c.value, c.value2);
      writePan(c.chan);
      break;
    default:
      break;
  }
  return 0;
}

void DivPlatformLA32::muteChannel(int ch, bool mute) {
  isMuted[ch] = mute;
  if (mute) {
    writeWord(ch, LA32_R3_PITCH, 0xf000);
  } else if (chan[ch].activePitch) {
    writeWord(ch, LA32_R3_PITCH, chan[ch].regPitch);
  }
}

void DivPlatformLA32::forceIns() {
  for (int i = 0; i < LA32_CHANS; i++) {
    chan[i].insChanged = true;
    chan[i].freqChanged = true;
  }
}

SharedChannel* DivPlatformLA32::getChanState(int chan) {
  return &this->chan[chan];
}

DivMacroInt* DivPlatformLA32::getChanMacroInt(int ch) {
  return &chan[ch].std;
}

unsigned short DivPlatformLA32::getPan(int chan) {
  // report the chip pan position as ear gains (GUI pan display)
  int g = (this->chan[chan].chipPan * 73) >> 2;
  int l = (g * 255) / 128;
  int r = this->chan[chan].chipPan == 7 ? 0 : (((128 - g) * 255) / 128);
  return (l << 8) | r;
}

void DivPlatformLA32::getPaired(int ch, std::vector<DivChannelPair>& ret) {
  if (chan[ch].effRing) {
    if (ch%2) {
      ret.push_back(DivChannelPair(_("ring"),ch-1));
	}
  }
}

DivDispatchOscBuffer* DivPlatformLA32::getOscBuffer(int ch) {
  return oscBuf[ch];
}

float DivPlatformLA32::getPostAmp() {
  return 1.0f;
}

int DivPlatformLA32::getOutputCount() {
  // four stereo pairs on eight real outputs (patchbay routable)
  return 8;
}

bool DivPlatformLA32::hasSoftPan(int ch) {
  return true;
}

bool DivPlatformLA32::keyOffAffectsArp(int ch) {
  return false;
}

bool DivPlatformLA32::keyOffAffectsPorta(int ch) {
  return false;
}

bool DivPlatformLA32::getLegacyAlwaysSetVolume() {
  return false;
}

unsigned int DivPlatformLA32::getMaxFreq(int ch) {
  return 8000 * 1024;
}

int DivPlatformLA32::getPortaFloor(int ch) {
  return -60;
}

void DivPlatformLA32::notifyInsChange(int ins) {
  for (int i = 0; i < LA32_CHANS; i++) {
    if (chan[i].ins == ins) {
      chan[i].insChanged = true;
    }
  }
}

void DivPlatformLA32::notifyInsDeletion(void* ins) {
  for (int i = 0; i < LA32_CHANS; i++) {
    chan[i].std.notifyInsDeletion((DivInstrument*)ins);
  }
}

void DivPlatformLA32::notifyPitchTable(int sample) {
  // DivPitchTable::get returns freq * (divider/clock) * 32, so with
  // divider/clock = 32 calcFreq() is frequency * 1024 (fixed point Hz)
  pitchTable.init(parent->song.tuning, (double)LA32_RATE, (double)(LA32_RATE * 32),
                  0x7fffffff, false, parent->song.compatFlags.linearPitch);
  // sounding notes are NOT retuned here: freqChanged is left alone
  // so a tuning change applies from the next note-on (calcFreq at
  // key-on rebuilds from the new table), like the other platforms
}

void DivPlatformLA32::poke(unsigned int addr, unsigned short val) {
  // addr is a chip register word index (file * 32 + slot)
  regWrite((addr & 0x1ff) << 1, (uint8_t)(val & 0xff));
  regWrite(((addr & 0x1ff) << 1) | 1, (uint8_t)(val >> 8));
}

unsigned char* DivPlatformLA32::getRegisterPool() {
  return regPool;
}

int DivPlatformLA32::getRegisterPoolSize() {
  return 0x200;
}

void DivPlatformLA32::poke(std::vector<DivRegWrite>& wlist) {
  for (DivRegWrite& i : wlist) {
    poke(i.addr, i.val);
  }
}

const void* DivPlatformLA32::getSampleMem(int index) {
  return index == 0 ? (const void*)pcmRom.data() : NULL;
}

size_t DivPlatformLA32::getSampleMemCapacity(int index) {
  return index == 0 ? 0x100000 : 0;
}

size_t DivPlatformLA32::getSampleMemUsage(int index) {
  return index == 0 ? romUsed : 0;
}

bool DivPlatformLA32::isSampleLoaded(int index, int sample) {
  if (index != 0) return false;
  return sampleUsable(sample);
}

const DivMemoryComposition* DivPlatformLA32::getMemCompo(int index) {
  return index == 0 ? &memCompo : NULL;
}

// Build the 1 MiB PCM wave ROM from the song's samples, encoded in
// the chip's 14-bit log format (measured in test/la32/probe_la32.cpp:
// log = clamp(round(3FFFh + 1024*log2(|m|/32767)), 0, 3FFFh), sign in
// bit 7 of the first byte). Each sample gets a power-of-two page
// window (2048 samples per page, at most 128 pages = 262144 samples);
// samples are packed sequentially (each window aligned to its own
// size) into pages 0..254 and a sample that does not fit simply is
// not loaded (the partial then plays the reserved silent page: no
// sound at all). Page 255 is reserved as a shared silent page for
// empty and unloaded samples, so they never alias another sample.
//
// Looping uses the chip window loop, which wraps to the window base -
// the chip has no loop-start register. A looped sample's window content
// is therefore its prefix [0, loopEnd) tiled across the window:
// loopStart is ignored and backward/pingpong modes degrade to a
// forward loop (the sample editor warns about both, YM2608-style).
// When the cycle length does not divide
// the window length the wrap would click (measured in probe_pcm.cpp):
// a slightly larger window is chosen when one wraps seamlessly,
// otherwise the last 128 samples of the window are crossfaded into the
// cycle wrap. One-shot samples play their whole length and then the
// window's zero padding until the chip mutes the read at the window end.
// write the channel's wavetable page: the wave synth renders one
// cycle at width 256 (unipolar 0..255, center 127.5); stretch that
// cycle over the whole 2048-sample reserved page with linear
// interpolation and encode with the same log law as renderSamples.
// the chip loops the page, so the stretched cycle is the waveform.
void DivPlatformLA32::writeWavePage(int ch) {
  size_t base = (size_t)la32WavePage(ch) * 4096;
  for (int i = 0; i < 2048; i++) {
    int pos = i >> 3;
    int frac = i & 7;
    int a = chan[ch].ws.output[pos];
    int b = chan[ch].ws.output[(pos + 1) & 255];
    int v255 = a + ((b - a) * frac) / 8;
    int32_t m = (int32_t)lround(((double)v255 / 255.0 * 2.0 - 1.0) * 32767.0);
    uint16_t lg = 0;
    if (m != 0) {
      double v = 16383.0 + 1024.0 * (log(fabs((double)m) / 32767.0) / log(2.0));
      if (v < 0) v = 0;
      if (v > 16383) v = 16383;
      lg = (uint16_t)(v + 0.5);
    }
    pcmRom[base + i * 2] = (uint8_t)((m < 0 ? 0x80 : 0) | ((lg >> 6) & 0x7f));
    pcmRom[base + i * 2 + 1] = (uint8_t)(((lg >> 13) & 1) << 6 | (lg & 0x3f));
  }
  la32.setPcmRom(pcmRom);
}

void DivPlatformLA32::renderSamples(int chipID) {
  if (parent == NULL) return;
  pcmRom.assign(0x100000, 0);
  memCompo=DivMemoryComposition();
  memCompo.name="Wave ROM";
  memCompo.capacity=0x100000;
  int n = parent->song.sampleLen;
  samplePage.assign(n, LA32_SILENT_PAGE);
  sampleWindowLog2.assign(n, 0);
  sampleLoop.assign(n, 0);
  sampleLoaded.assign(n, 0);
  int pageCursor = 0;
  // pages 223..254 are reserved for the per-channel wavetable pages
  // (see la32WavePage); page 255 stays silent (empty/unloaded samples)
  const int usablePages = LA32_WAVE_PAGE_BASE;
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
      // empty sample: play the reserved silent page
      samplePage[i] = usablePages;
      sampleLoaded[i] = 1;
      continue;
    }
    const auto sampleVal = [data16, data8](unsigned int idx) -> int32_t {
      return data16 != NULL ? (int32_t)data16[idx] : ((int32_t)data8[idx] << 8);
    };
    // the loop is the sample prefix [0, loopEnd): the chip has no
    // loop-start register and no backward/pingpong modes - both are
    // degraded here and warned about in the sample editor
    bool loop = s->loop && s->loopEnd > 0 && (unsigned int)s->loopEnd <= len;
    unsigned int cycleLen = loop ? (unsigned int)s->loopEnd : 0;
    const auto cycleVal = [cycleLen, &sampleVal, loop](unsigned int cpos) -> int32_t {
      return loop ? sampleVal(cpos % cycleLen) : 0;
    };
    // the chip derives the window base by masking the page register,
    // so a window must start at a page aligned to its own size; the
    // packing cursor is padded up (padding pages stay silent)
    const auto alignedCursor = [](int cursor, int pages) {
      return (cursor + pages - 1) & ~(pages - 1);
    };
    unsigned int need = loop ? cycleLen : len;
    int winLog2 = 0;
    while (winLog2 < 30 && (2048U << winLog2) < need) winLog2++;
    if (winLog2 > 7) continue; // larger than the whole ROM: not loaded
    if (loop) {
      // prefer a window whose length the cycle divides (or that wraps
      // onto a matching value), so the chip's wrap to the window base
      // continues the cycle seamlessly; stay within the first three
      // candidate sizes so one sample cannot starve the rest
      int chosen = -1;
      for (int cand = winLog2; cand <= winLog2 + 2 && cand <= 7; cand++) {
        int candPages = 1 << cand;
        if (alignedCursor(pageCursor, candPages) + candPages > usablePages) break;
        unsigned int winLen = (unsigned int)candPages * 2048U;
        int32_t seam = cycleVal(winLen % cycleLen) - cycleVal(0);
        if (seam >= -64 && seam <= 64) {
          chosen = cand;
          break;
        }
      }
      if (chosen < 0) {
        if (alignedCursor(pageCursor, 1 << winLog2) + (1 << winLog2) > usablePages) continue;
        chosen = winLog2; // the tail crossfade below handles the wrap
      }
      winLog2 = chosen;
    } else {
      if (alignedCursor(pageCursor, 1 << winLog2) + (1 << winLog2) > usablePages) continue;
    }
    int winPages = 1 << winLog2;
    int placePage = alignedCursor(pageCursor, winPages);
    unsigned int winLen = (unsigned int)winPages * 2048U;
    std::vector<int32_t> wave(winLen);
    for (unsigned int pos = 0; pos < winLen; pos++) {
      if (loop) {
        wave[pos] = cycleVal(pos);
      } else {
        wave[pos] = pos < len ? sampleVal(pos) : 0;
      }
    }
    if (loop) {
      int32_t seam = cycleVal(winLen % cycleLen) - cycleVal(0);
      if (seam < -64 || seam > 64) {
        // crossfade the window tail into the values that precede the
        // cycle start, so the chip's wrap to the base is continuous
        unsigned int fade = cycleLen < 128 ? cycleLen : 128;
        if (fade > winLen) fade = winLen;
        unsigned int winMod = winLen % cycleLen;
        for (unsigned int k = 0; k < fade; k++) {
          unsigned int pos = winLen - fade + k;
          double a = double(k + 1) / double(fade);
          unsigned int cpos = (pos + cycleLen - winMod) % cycleLen;
          double target = double(cycleVal(cpos));
          wave[pos] = (int32_t)((1.0 - a) * double(wave[pos]) + a * target);
        }
      }
    }
    size_t base = (size_t)placePage * 4096;
    for (unsigned int pos = 0; pos < winLen; pos++) {
      int32_t m = wave[pos];
      uint16_t lg = 0;
      if (m != 0) {
        double v = 16383.0 + 1024.0 * (log(fabs((double)m) / 32767.0) / log(2.0));
        if (v < 0) v = 0;
        if (v > 16383) v = 16383;
        lg = (uint16_t)(v + 0.5);
      }
      pcmRom[base + pos * 2] = (uint8_t)((m < 0 ? 0x80 : 0) | ((lg >> 6) & 0x7f));
      pcmRom[base + pos * 2 + 1] = (uint8_t)(((lg >> 13) & 1) << 6 | (lg & 0x3f));
    }
    samplePage[i] = placePage;
    sampleWindowLog2[i] = winLog2;
    sampleLoop[i] = loop ? 1 : 0;
    sampleLoaded[i] = 1;
    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_SAMPLE,s->name,i,
                                              (size_t)placePage * 4096,
                                              (size_t)(placePage + winPages) * 4096));
    pageCursor = placePage + winPages;
  }
  romUsed = (size_t)pageCursor * 4096;
  memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_WAVE_RAM,"Wave RAM",-1,
                                            (size_t)LA32_WAVE_PAGE_BASE * 4096, (size_t)LA32_SILENT_PAGE * 4096));
  memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_RESERVED,"Silent page",-1,
                                            (size_t)LA32_SILENT_PAGE * 4096, (size_t)0x100000));
  memCompo.used=romUsed;
  memCompo.memory=pcmRom.data();
  la32.setPcmRom(pcmRom);
  regWrite(0x1c1, 0x40);
}

void DivPlatformLA32::setFlags(const DivConfig& flags) {
  rate = LA32_RATE;
}

int DivPlatformLA32::init(DivEngine* p, int channels, int sugRate, const DivConfig& flags) {
  parent = p;
  dumpWrites = false;
  skipRegisterWrites = false;

  for (int i = 0; i < LA32_CHANS; i++) {
    isMuted[i] = false;
    oscBuf[i] = new DivDispatchOscBuffer;
  }
  setFlags(flags);
  notifyPitchTable();
  reset();

  return LA32_CHANS;
}

void DivPlatformLA32::reset() {
  memset(regPool, 0, sizeof(regPool));
  la32.reset();
  la32.setPcmRom(pcmRom);
  regWrite(0x1c1, 0x40); // decode the 14-bit log PCM format
  // neutral group modulation for every group of 8 partials: the chip
  // smooths the state words towards target/2, settling at
  // 4000h (pulse width offset 0) / 4000h (cutoff offset 0) / 7FFEh
  // (amplitude unity)
  for (int g = 0; g < 4; g++) {
    writeWord(g * 8, LA32_R5_MOD, 0x8000);
    writeWord(g * 8 + 1, LA32_R5_MOD, 0x8000);
    writeWord(g * 8 + 2, LA32_R5_MOD, 0xfffc);
  }
  for (int i = 0; i < LA32_CHANS; i++) {
    writeWord(i, LA32_R3_PITCH, 0xf000);
    chan[i] = DivPlatformLA32::Channel(parent->song.compatFlags.linearPitch);
    chan[i].pitchTable = &pitchTable;
    chan[i].std.setEngine(parent);
    chan[i].ws.setEngine(parent);
    chan[i].ws.init(NULL,256,255,false);
  }

  forceIns();
}

void DivPlatformLA32::onSongLoop() {
}

void DivPlatformLA32::quit() {
  for (int i = 0; i < LA32_CHANS; i++) {
    delete oscBuf[i];
  }
}

DivPlatformLA32::DivPlatformLA32():
  romUsed(0) {
  memset(regPool, 0, sizeof(regPool));
  pcmRom.assign(0x100000, 0);
  memCompo.name="Wave ROM";
  memCompo.capacity=0x100000;
  memCompo.memory=pcmRom.data();
}

DivPlatformLA32::~DivPlatformLA32() {
}
