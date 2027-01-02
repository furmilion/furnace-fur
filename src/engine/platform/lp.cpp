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
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

/* Roland LP (Fujitsu MB87419 + MB87420) PCM platform.
 *
 * The chip (gearmulator core in sound/lp/, frozen) is a 32-voice DPCM
 * sample engine clocked at 32000 Hz: engines render one sample per
 * renderSample() call, so the chip rate is 32000 Hz and one Furnace
 * channel is one voice. The MB87420 interpolation ROM image is shared
 * with GP/XP (../gp/pcmInterpolation.h). Chorus/tremolo voices are not
 * modelled by the core and do not exist here.
 *
 * Samples are packed into a 4 MiB ROM image (16 banks of 256 KiB) in the
 * chip's DPCM byte format (sign-magnitude exponent/mantissa, see
 * lpEncodeDelta in test/lp/probe_lp.cpp for the measured law):
 *   delta = sign * (shift ? (0x10 + mantissa) << (shift - 1) : mantissa)
 * The encoder is greedy with exact predictor feedback: it simulates
 * the chip's signed 12-bit predictor (starting at 0, where every voice
 * enable leaves it) and picks the byte whose decoded delta lands
 * closest to each target sample (16-bit PCM scaled to 12 bit).
 *
 * Loop geometry matters and is exact:
 * - the byte at loopAddress is the DPCM anchor: consumed on the first
 *   pass only; repeats start at the following byte. The byte at
 *   endAddress is fetched once per pass and is encoded as the wrap
 *   delta that takes the predictor back to the anchor value, so
 *   repeats continue seamlessly. (Alternate mode bounces at
 *   endAddress instead - see the traversal paragraph below.)
 * - loopAddress and endAddress are stored shifted (word << 2), so
 *   both byte positions must be 4-aligned. The packing aligns the
 *   anchor; when the loop length is not a multiple of 4, a few
 *   hold-bytes (encoding the last loop value) are inserted inside the
 *   loop, which lengthens the loop by at most 3 samples.
 * - one-shot samples get a short decay tail that walks the predictor
 *   to 0, then zero-delta bytes up to the end point; with loop == end
 *   the voice then re-reads the same zero byte forever (silence)
 *   instead of freezing at a DC level.
 * A sample that does not fit the ROM is not loaded; its voice points
 * at a reserved silent byte and stays silent (never a fallback sound).
 * Backward/ping-pong loops use the chip's hardware traversal bits
 * (reverse/alternate in bankMode), exactly like the GP platform's
 * addrCtl bits: the core walks the stream backwards, or bounces
 * between the loop points, integrating the stored signed deltas in
 * fetch order (the probe's captured alternate-loop program pins
 * this behavior, delta-mirrored return leg included). Backward
 * loops are stored in mirror order (playback runs from high
 * addresses down: intro forward, loop reversed). Ping-pong uses
 * the normal forward layout with the cycle made to sum to exactly
 * zero (the bounce fetches every cycle byte twice per round trip),
 * sacrificing the first-pass anchor sample to the loop-end value.
 *
 * Pitch: word2 is a 14-bit-fraction byte step per output sample
 * (0x4000 = one DPCM byte per sample = the sample's center rate at
 * 32 kHz). The sample plays at its center rate at note 108 (C-4,
 * 261.63 Hz at A440), scaled by the note frequency ratio - the same
 * convention as the other sample platforms. The sample map's freq
 * column drives the sounding pitch independently of the pattern note
 * (sampleNoteDelta carries it into legato/porta/arp, as on LA32).
 *
 * Envelopes: one chip envelope per voice (rate byte + target byte on
 * the exponential level curve). The instrument chain is sequenced by
 * the chip's completion IRQ queue: a segment that reaches its target
 * queues its voice number, and stepEnvelopes advances that voice's
 * stage (arriving ramps clamp exactly onto the target, so an equality
 * check on IRQ'd voices also drops stale entries queued before a
 * retrigger or takeover). Snap stages (rate 0xff) load immediately
 * without an IRQ (see test/lp/probe_lp.cpp), so they are still caught
 * by an equality poll; rate 0 holds and never completes. At most one
 * stage advances per voice per sample, which also tames loops made
 * entirely of snap stages.
 *
 * Volume: the envelope target carries the channel volume - targets
 * are computed as envelopeLevel(level) * outVol / 255 mapped back to
 * the nearest target byte, so the stage curve shape is preserved.
 * A volume change reprograms the running stage at the fastest
 * non-snap rate (0x7f; a snap stage stays 0xff, a rate-0 hold drifts
 * to the rescaled level) - the same compromise as the LA32 platform.
 *
 * Note-off vs note release (same rule as the GP/LA32 platforms):
 *   OFF (plain key-off) - the voice enable bit drops, dead at once.
 *   === (note release)  - runs the instrument's release chain, then
 *                         drops the enable bit.
 *
 * Gain staging: a full-scale predictor (+-2047) at full envelope
 * (volume >> 10 = 63496) produces ~+-127000 in core units, about 4x
 * int16 full scale, so per-voice output is shifted down by 2 (and the
 * mix likewise) before clamping.
 */

#include "lp.h"
#include "../engine.h"
#include "../../ta-log.h"
#include <string.h>
#include <math.h>

#define LP_RATE 32000
#define LP_CHANS 32

// PCM ROM: 16 banks of 256 KiB (the bank field selects the bank, the
// 18-bit high phase addresses bytes inside it) - the chip's full
// 4 MiB address space. Byte 0x100 of bank 0 is reserved as the shared
// silent byte for empty/unloaded samples.
#define LP_ROM_SIZE 0x400000
#define LP_BANK_SIZE 0x40000
static const int LP_SILENT_POS = 0x100;
static const int LP_PACK_START = 0x1000;

void DivPlatformLP::regWrite(uint32_t addr, uint8_t val) {
  lp->write((uint8_t)addr, val);
  if (addr < 0x20) regPool[addr] = val;
}

void DivPlatformLP::selectVoice(int v) {
  if (v != regSelected) {
    regSelected = v;
    regWrite(0x1f, (uint8_t)v);
  }
}

void DivPlatformLP::writeParamWord(int v, int word, uint16_t val) {
  // the chip commits the parameter word on the low-byte write and
  // reads both bytes from its register file, so the high byte must be
  // written first (see lpLib::LP::write in sound/lp/lp.cpp)
  selectVoice(v);
  uint8_t off = (uint8_t)(word * 2);
  regWrite(off + 1, (uint8_t)(val >> 8));
  regWrite(off, (uint8_t)(val & 0xff));
}

void DivPlatformLP::setVoiceEnabled(int v, bool en) {
  int g = (v >> 3) & 3;
  if (en) {
    enableMask[g] |= (uint8_t)(1 << (v & 7));
  } else {
    enableMask[g] &= (uint8_t)~(1 << (v & 7));
  }
  regWrite(0x11 + (g * 2), enableMask[g]);
}

int DivPlatformLP::levelToByte(int level, int outVol) {
  static int32_t table[256];
  static bool tableInit = false;
  if (!tableInit) {
    for (int i = 0; i < 256; i++) {
      table[i] = lpLib::LP::envelopeLevel((uint8_t)i);
    }
    tableInit = true;
  }
  if (level < 0) level = 0;
  if (level > 255) level = 255;
  if (outVol < 0) outVol = 0;
  if (outVol > 255) outVol = 255;
  int64_t desired = (int64_t)table[level] * outVol / 255;
  // the level table is non-decreasing: find the largest byte whose
  // level does not exceed the desired 26-bit target, then take the
  // closer of it and its successor
  int lo = 0, hi = 255;
  while (lo < hi) {
    int mid = (lo + hi + 1) >> 1;
    if (table[mid] <= desired) {
      lo = mid;
    } else {
      hi = mid - 1;
    }
  }
  if (lo < 255) {
    int64_t dLo = desired - table[lo];
    int64_t dHi = table[lo + 1] - desired;
    if (dHi < dLo) lo++;
  }
  return lo;
}

// single choke point for envelope word3 writes: the Ex1 macro rate
// override wins over whatever rate the caller picked (chain stage
// rate, 2Exx armed rate, volume rescale rate - LA32 Ex9 recipe).
// holdStage bypasses this on purpose (its rate must stay 0).
void DivPlatformLP::programEnv(int ch, int rawLevel, int rate) {
  if (chan[ch].effRate >= 0) rate = chan[ch].effRate;
  if (rawLevel < 0) rawLevel = 0;
  if (rawLevel > 255) rawLevel = 255;
  if (rate < 0) rate = 0;
  if (rate > 255) rate = 255;
  int tb = levelToByte(rawLevel, chan[ch].outVol);
  chan[ch].curLevel = rawLevel;
  chan[ch].curRate = rate;
  chan[ch].curTargetByte = tb;
  chan[ch].curTarget26 = lpLib::LP::envelopeLevel((uint8_t)tb);
  chan[ch].lastOutVol = chan[ch].outVol;
  // word3 commit: arms the chip envelope when the voice is enabled
  writeParamWord(ch, 3, (unsigned short)((tb << 8) | rate));
}

void DivPlatformLP::programStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LP);
  DivInstrumentLPEnvelope& env = chan[ch].inRelease ? ins->lp.rel : ins->lp.vol;
  int& pos = chan[ch].inRelease ? chan[ch].relPos : chan[ch].volPos;
  if (env.point.empty()) {
    holdStage(ch);
    return;
  }
  if (pos < 0 || pos >= (int)env.point.size()) pos = (int)env.point.size() - 1;
  const DivInstrumentLPPoint& p = env.point[pos];
  int level = p.level;
  int rate = p.rate;
  // while the Ex2 macro owns the level the chain levels are bypassed
  // (the release chain is exempt: === takes over from the macro)
  if (!chan[ch].inRelease && chan[ch].levelByMacro) {
    level = chan[ch].macroLevel;
  }
  // a 2Exx rate captured for this note overrides every chain stage
  // after the first (the attack stage keeps the instrument rate);
  // the Ex1 macro override still wins inside programEnv
  if (chan[ch].rampFirstDone && chan[ch].fxRateNote >= 0) {
    rate = chan[ch].fxRateNote;
  }
  programEnv(ch, level, rate);
  chan[ch].rampFirstDone = true;
  // a macro-owned level never completes a stage (chain paused);
  // everywhere else the stage is in flight iff its rate is not 0
  chan[ch].stageActive = chan[ch].curRate != 0 &&
    !(!chan[ch].inRelease && chan[ch].levelByMacro);
}

// chain finished outside release: freeze the volume where it is
// (rate 0 holds the current volume in the chip; the target byte is
// ignored while the rate is 0)
void DivPlatformLP::holdStage(int ch) {
  chan[ch].stageActive = false;
  chan[ch].curRate = 0;
  writeParamWord(ch, 3, (unsigned short)(chan[ch].curTargetByte << 8));
}

void DivPlatformLP::advanceStage(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LP);
  DivInstrumentLPEnvelope& env = chan[ch].inRelease ? ins->lp.rel : ins->lp.vol;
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
      // release finished: drop the voice
      chan[ch].inRelease = false;
      chan[ch].stageActive = false;
      chan[ch].curLevel = -1;
      chan[ch].curRate = -1;
      chan[ch].voiceOn = false;
      setVoiceEnabled(ch, false);
    } else {
      holdStage(ch);
    }
    return;
  }
  programStage(ch);
}

// per-sample envelope sequencer (runs right after each renderSample).
// completions arrive through the chip's IRQ queue (voice numbers in
// arrival order); snap stages (rate 0xff) never queue - they load on
// the next render - so they are caught by the equality poll instead.
// the equality check on IRQ'd voices drops stale queue entries (a
// completion queued before a retrigger or a release takeover whose
// target no longer matches the running stage).
void DivPlatformLP::stepEnvelopes() {
  bool irqDone[LP_CHANS] = {};
  while (lp->interruptActive()) {
    irqDone[lp->read(0) & (LP_CHANS - 1)] = true;
  }
  for (int i = 0; i < LP_CHANS; i++) {
    if (!chan[i].voiceOn || !chan[i].stageActive) continue;
    bool done = irqDone[i];
    if (!done && chan[i].curRate == 0xff) {
      done = lp->voiceState(i).volume == chan[i].curTarget26;
    }
    if (!done) continue;
    if (lp->voiceState(i).volume != chan[i].curTarget26) continue;
    // a manual (2Fxx) ramp just holds its level on completion; the
    // envelope chain resumes on the next note
    if (chan[i].manualRamp) {
      chan[i].manualRamp = false;
      holdStage(i);
    } else {
      advanceStage(i);
    }
  }
}

// the channel volume moved: reprogram the running stage onto the
// rescaled target (fast rate 0x7f; a snap stage stays a snap). a
// rate-0 hold keeps stageActive=false and merely drifts to the new
// level. arrival at the rescaled target still completes a running
// stage through the IRQ in stepEnvelopes (snaps through the poll).
void DivPlatformLP::rescaleStage(int ch) {
  if (chan[ch].curLevel < 0) return;
  // fast move to the rescaled target (0x7f; a snap stays a snap);
  // the Ex1 macro rate override still wins inside programEnv
  int rate = chan[ch].curRate == 0xff ? 0xff : 0x7f;
  programEnv(ch, chan[ch].curLevel, rate);
}

void DivPlatformLP::writeStep(int ch) {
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
  double playRate = (baseHz > 0.0 && hz > 0.0) ? center * hz / baseHz : 0.0;
  long step = lround(playRate * 16384.0 / (double)LP_RATE);
  if (step < 1) step = 1;
  if (step > 0xffff) step = 0xffff;
  writeParamWord(ch, 2, (unsigned short)step);
}

void DivPlatformLP::writeSampleRegs(int ch, bool keepVolume) {
  int bankMode = 0;
  uint32_t addr = (uint32_t)LP_SILENT_POS << 14;
  int endWord = LP_SILENT_POS >> 2;
  int loopWord = LP_SILENT_POS >> 2;
  if (sampleUsable(chan[ch].sample)) {
    bankMode = sampleBank[chan[ch].sample] << 2;
    if (samplePlayMode[chan[ch].sample] == 1) bankMode |= 0x40; // reverse traversal
    else if (samplePlayMode[chan[ch].sample] == 2) bankMode |= 0x80; // alternate traversal
    addr = (uint32_t)sampleStart[chan[ch].sample] << 14;
    endWord = sampleEndWord[chan[ch].sample];
    loopWord = sampleLoopWord[chan[ch].sample];
  }
  if (keepVolume) {
    // live instrument change: preserve the running envelope volume
    // (word1 bits 0..9 are its high bits, word0 its low bits - word0
    // is not touched at all here)
    uint16_t oldW1 = lp->lp1RamA()[ch * 4 + 1];
    writeParamWord(ch, 1, (unsigned short)(((unsigned short)bankMode << 8) | (oldW1 & 0x03ff)));
  } else {
    // key-on: the envelope starts from silence (word0/1 volume = 0)
    writeParamWord(ch, 0, 0);
    writeParamWord(ch, 1, (unsigned short)((unsigned short)bankMode << 8));
  }
  writeParamWord(ch, 4, (unsigned short)(addr & 0xffff));
  writeParamWord(ch, 5, (unsigned short)(addr >> 16));
  writeParamWord(ch, 6, (unsigned short)endWord);
  writeParamWord(ch, 7, (unsigned short)loopWord);
}

bool DivPlatformLP::sampleUsable(int s) {
  return s >= 0 && s < (int)sampleLoaded.size() && sampleLoaded[s];
}

// Resolve the song sample for the channel (pattern note through the
// sample map). The LP is a pure sample player (like the GP): there
// is no synth fallback, so resolution is unconditional - the shared
// useSample flag is not consulted and the editor hides its checkbox.
// chan.note stays the pattern note; the freq column of the map row
// was already folded into baseFreq at note-on.
void DivPlatformLP::refreshSample(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LP);
  chan[ch].sample = -1;
  short s = ins->amiga.getSample(chan[ch].note);
  if (s >= 0) chan[ch].sample = s;
}

// Resolve the effective envelope overrides from the instrument
// macros: Ex1 = envelope rate (0-255, wins over every stage rate),
// Ex2 = envelope level (0-255, owns the volume chain's level while
// present; the release chain is exempt). Called at key-on (after
// the tick's macro advance, so first macro values are in) and on
// instrument change. Live values keep arriving through tick().
void DivPlatformLP::refreshFx(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LP);
  chan[ch].effRate = ins->std.ex1Macro.len > 0 ? (chan[ch].std.ex1.val & 255) : -1;
  chan[ch].levelByMacro = ins->std.ex2Macro.len > 0;
  chan[ch].macroLevel = chan[ch].std.ex2.val & 255;
}

void DivPlatformLP::keyOnChip(int ch) {
  chan[ch].volPos = 0;
  chan[ch].relPos = 0;
  chan[ch].inRelease = false;
  chan[ch].stageActive = false;
  chan[ch].curLevel = -1;
  chan[ch].curRate = -1;
  chan[ch].lastOutVol = -1;
  chan[ch].manualRamp = false;
  // playback dispatches pattern effects before the note-on, so a 2Exx
  // on this very row is already stored here: capture its rate for this
  // note's stages after the first. a rate set during a previous note
  // (pending long cleared) does not carry over - the new note plays
  // at the instrument stage rates again.
  if (!chan[ch].fxRatePending) {
    chan[ch].fxRateNote = -1;
  }
  chan[ch].fxRatePending = false;
  chan[ch].fxRate = -1;
  chan[ch].rampFirstDone = false;
  refreshFx(ch);
  refreshSample(ch);
  // stop the voice first (also lands the predictor reset on the rising
  // enable edge below), program every word, then enable
  setVoiceEnabled(ch, false);
  writeSampleRegs(ch, false);
  writeStep(ch);
  programStage(ch);
  setVoiceEnabled(ch, true);
  chan[ch].voiceOn = true;
}

// OFF - plain key-off: cut the voice dead, right now.
void DivPlatformLP::cutChip(int ch) {
  chan[ch].voiceOn = false;
  chan[ch].inRelease = false;
  chan[ch].stageActive = false;
  chan[ch].curLevel = -1;
  chan[ch].curRate = -1;
  chan[ch].fxRate = -1;
  chan[ch].fxRateNote = -1;
  chan[ch].fxRatePending = false;
  chan[ch].rampFirstDone = false;
  chan[ch].manualRamp = false;
  setVoiceEnabled(ch, false);
}

// === - note release: run the instrument's release chain. This is the
// ONLY thing that starts it.
void DivPlatformLP::releaseChip(int ch) {
  DivInstrument* ins = parent->getIns(chan[ch].ins, DIV_INS_LP);
  if (ins->lp.relEnable && !ins->lp.rel.point.empty() && chan[ch].voiceOn) {
    chan[ch].inRelease = true;
    chan[ch].relPos = 0;
    // the release chain plays at the instrument's release rates; a
    // manual ramp in flight is superseded by the release takeover
    chan[ch].fxRateNote = -1;
    chan[ch].manualRamp = false;
    programStage(ch);
    return;
  }
  cutChip(ch);
}

void DivPlatformLP::acquire(short** buf, size_t len) {
  for (int i = 0; i < LP_CHANS; i++) {
    oscBuf[i]->begin(len);
  }

  for (size_t h = 0; h < len; h++) {
    lpLib::LP::Voices v = lp->renderSample();
    // envelope sequencer advances at chip rate
    stepEnvelopes();

    int mix = 0;
    for (int i = 0; i < LP_CHANS; i++) {
      int s = isMuted[i] ? 0 : (int)v[i];
      mix += s;
      int o = s >> 2;
      CLAMP_VAR(o, -32768, 32767);
      oscBuf[i]->putSample(h, o);
    }
    mix >>= 2;
    CLAMP_VAR(mix, -32768, 32767);
    buf[0][h] = (short)mix;
  }

  for (int i = 0; i < LP_CHANS; i++) {
    oscBuf[i]->end(len);
  }
}

void DivPlatformLP::tick(bool sysTick) {
  for (int i = 0; i < LP_CHANS; i++) {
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

    // envelope macros: Ex1 rate (reprograms the current stage live),
    // Ex2 level (owns the level while present; the chain pauses).
    // Values are stored into the effective state as they arrive;
    // key-on resolves everything via refreshFx.
    {
      bool live = chan[i].voiceOn;
      if (chan[i].std.ex1.had) {
        chan[i].effRate = chan[i].std.ex1.val & 255;
        if (live && !chan[i].manualRamp) {
          if (chan[i].levelByMacro && !chan[i].inRelease) {
            programEnv(i, chan[i].macroLevel, chan[i].effRate);
            chan[i].stageActive = false;
          } else {
            programStage(i);
          }
        }
      }
      if (chan[i].std.ex2.had) {
        chan[i].levelByMacro = true;
        chan[i].macroLevel = chan[i].std.ex2.val & 255;
        if (live && !chan[i].inRelease) {
          // the macro takes over the level from a manual ramp too
          chan[i].manualRamp = false;
          int rate = chan[i].effRate >= 0 ? chan[i].effRate :
            (chan[i].stageActive ? chan[i].curRate : 0x7f);
          programEnv(i, chan[i].macroLevel, rate);
          chan[i].stageActive = false;
        }
      }
    }
  }

  for (int i = 0; i < LP_CHANS; i++) {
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
          writeStep(i);
        }
      }
      chan[i].freqChanged = false;
    }
    if (chan[i].insChanged) {
      // instrument change on a sounding voice: re-resolve the sample
      // and the envelope macro overrides, and reprogram the sample
      // registers + step (the envelope keeps running; the new chains
      // apply from the next note)
      refreshSample(i);
      refreshFx(i);
      if (chan[i].voiceOn) {
        writeSampleRegs(i, true);
        writeStep(i);
        if (chan[i].levelByMacro && !chan[i].inRelease && !chan[i].manualRamp) {
          int rate = chan[i].effRate >= 0 ? chan[i].effRate :
            (chan[i].curRate >= 0 ? chan[i].curRate : 0x7f);
          programEnv(i, chan[i].macroLevel, rate);
          chan[i].stageActive = false;
        }
      }
      chan[i].insChanged = false;
    }
  }
  // a 2Exx not consumed by a key-on this tick was aimed at the
  // still-running note (its rate already applies there via
  // fxRateNote); it must not be captured by a later note
  for (int i = 0; i < LP_CHANS; i++) {
    chan[i].fxRatePending = false;
  }
}

int DivPlatformLP::dispatch(DivCommand c) {
  switch (c.cmd) {
    case DIV_CMD_NOTE_ON: {
      DivInstrument* ins = parent->getIns(chan[c.chan].ins, DIV_INS_LP);
      chan[c.chan].macroVolMul = 255;
      if (c.value2 > 0) {
        chan[c.chan].vol = c.value2;
      }
      if (c.value != DIV_NOTE_NULL) {
        chan[c.chan].note = c.value;
        // sample map: the row for the played note carries the note the
        // sample actually sounds at (its freq column), independent of
        // the pattern note. chan.note stays the pattern note -
        // refreshSample resolves the sample through it - while pitch
        // starts from the mapped note; sampleNoteDelta carries the
        // offset into legato/porta/arp, which arrive in pattern-note
        // space (same convention as GP/LA32/PCE/Amiga). Unconditional:
        // the LP always plays its sample (no useSample gate, as on GP).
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
      }
      break;
    case DIV_CMD_PITCH:
      // pitch offset (E5xx fine pitch, vibrato): chan.pitch is in 1/128
      // semitone in linear mode; tick() applies it via calcFreq()
      chan[c.chan].pitch = c.value;
      chan[c.chan].freqChanged = true;
      break;
    case DIV_CMD_NOTE_PORTA: {
      // pitch slides (01xy/02xy/E1xy/E2xy) and tone portamento (03xy):
      // step baseFreq toward the target by c.value per tick; the engine
      // stops when we return 2 (target reached). baseFreq units are
      // note<<7 in linear pitch mode (speed 255 ~= 2 semitones/tick).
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
      // instant pitch change without retriggering (arpeggio 0xy, legato
      // notes, portamento arrival): envelope and sample phase keep
      // running, only the step word moves (applied in tick())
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
        if (parent->song.compatFlags.resetMacroOnPorta) chan[c.chan].macroInit(parent->getIns(chan[c.chan].ins, DIV_INS_LP));
      }
      if (!chan[c.chan].inPorta && c.value && !parent->song.compatFlags.brokenPortaArp && chan[c.chan].std.arp.will && !NEW_ARP_STRAT) {
        chan[c.chan].baseFreq = chan[c.chan].calcBaseFreq(chan[c.chan].note);
      }
      chan[c.chan].inPorta = c.value;
      break;
    case DIV_CMD_LP_ENV_RATE: {
      // 2Exx: envelope rate (full byte; 00 = hold, FF = snap). armed
      // for the next 2Fxx and, while a stage is in flight, the running
      // ramp is reprogrammed at the new rate at once (target
      // unchanged; the Ex1 macro rate still wins inside programEnv).
      // it also becomes this note's chain-stage override (stages
      // after the first; see programStage). pending marks it as set
      // in the current row batch so a same-row note-on captures it in
      // keyOnChip instead of resetting to the instrument rates.
      chan[c.chan].fxRate = c.value & 255;
      chan[c.chan].fxRateNote = c.value & 255;
      chan[c.chan].fxRatePending = true;
      if (chan[c.chan].voiceOn && chan[c.chan].stageActive) {
        programEnv(c.chan, chan[c.chan].curLevel, c.value & 255);
        chan[c.chan].stageActive = chan[c.chan].curRate != 0;
      }
      return 1;
    }
    case DIV_CMD_LP_ENV_TARGET: {
      // 2Fxx: manual envelope target at the armed rate (or the
      // current stage rate). completion holds the level; the
      // envelope chain resumes on the next note. ignored while the
      // Ex2 macro owns the level or the release chain is running.
      if (chan[c.chan].voiceOn && !chan[c.chan].levelByMacro && !chan[c.chan].inRelease) {
        int rate = chan[c.chan].fxRate;
        if (rate < 0) rate = chan[c.chan].fxRateNote;
        if (rate < 0) {
          rate = chan[c.chan].curRate >= 0 ? chan[c.chan].curRate : 0x40;
        }
        chan[c.chan].manualRamp = true;
        programEnv(c.chan, c.value & 255, rate);
        chan[c.chan].stageActive = chan[c.chan].curRate != 0;
      }
      return 1;
    }
    case DIV_CMD_PANNING:
      // the LP is a mono mixing engine (no per-voice pan in the chip);
      // accepted and ignored
      break;
    default:
      break;
  }
  return 0;
}

void DivPlatformLP::muteChannel(int ch, bool mute) {
  // output gating only (see acquire): the voice and its envelope keep
  // running, its contribution is simply not mixed.
  isMuted[ch] = mute;
}

void DivPlatformLP::forceIns() {
  for (int i = 0; i < LP_CHANS; i++) {
    chan[i].insChanged = true;
    chan[i].freqChanged = true;
  }
}

SharedChannel* DivPlatformLP::getChanState(int chan) {
  return &this->chan[chan];
}

DivMacroInt* DivPlatformLP::getChanMacroInt(int ch) {
  return &chan[ch].std;
}

unsigned short DivPlatformLP::getPan(int chan) {
  // mono engine: report center for the GUI pan display
  return (128 << 8) | 128;
}

DivDispatchOscBuffer* DivPlatformLP::getOscBuffer(int ch) {
  return oscBuf[ch];
}

float DivPlatformLP::getPostAmp() {
  return 1.0f;
}

int DivPlatformLP::getOutputCount() {
  return 1;
}

bool DivPlatformLP::hasSoftPan(int ch) {
  return false;
}

bool DivPlatformLP::keyOffAffectsArp(int ch) {
  return false;
}

bool DivPlatformLP::keyOffAffectsPorta(int ch) {
  return false;
}

bool DivPlatformLP::getLegacyAlwaysSetVolume() {
  return false;
}

unsigned int DivPlatformLP::getMaxFreq(int ch) {
  return 8000 * 1024;
}

int DivPlatformLP::getPortaFloor(int ch) {
  return -60;
}

void DivPlatformLP::notifyInsChange(int ins) {
  for (int i = 0; i < LP_CHANS; i++) {
    if (chan[i].ins == ins) {
      chan[i].insChanged = true;
    }
  }
}

void DivPlatformLP::notifyInsDeletion(void* ins) {
  for (int i = 0; i < LP_CHANS; i++) {
    chan[i].std.notifyInsDeletion((DivInstrument*)ins);
  }
}

void DivPlatformLP::notifyPitchTable(int sample) {
  // DivPitchTable::get returns freq * (divider/clock) * 32, so with
  // divider/clock = 32 calcFreq() is frequency * 1024 (fixed point Hz)
  pitchTable.init(parent->song.tuning, (double)LP_RATE, (double)(LP_RATE * 32),
                  0x7fffffff, false, parent->song.compatFlags.linearPitch);
  // sounding notes are NOT retuned here: freqChanged is left alone
  // so a tuning change applies from the next note-on (calcFreq at
  // key-on rebuilds from the new table), like the other platforms
}

void DivPlatformLP::poke(unsigned int addr, unsigned short val) {
  // addr is a chip parameter word index (voice * 8 + word)
  int voice = (addr >> 3) & 31;
  int word = addr & 7;
  writeParamWord(voice, word, val);
}

unsigned char* DivPlatformLP::getRegisterPool() {
  return regPool;
}

int DivPlatformLP::getRegisterPoolSize() {
  return 0x20;
}

void DivPlatformLP::poke(std::vector<DivRegWrite>& wlist) {
  for (DivRegWrite& i : wlist) {
    poke(i.addr, i.val);
  }
}

const void* DivPlatformLP::getSampleMem(int index) {
  return index == 0 ? (const void*)pcmRom.data() : NULL;
}

size_t DivPlatformLP::getSampleMemCapacity(int index) {
  return index == 0 ? LP_ROM_SIZE : 0;
}

size_t DivPlatformLP::getSampleMemUsage(int index) {
  return index == 0 ? romUsed : 0;
}

bool DivPlatformLP::isSampleLoaded(int index, int sample) {
  if (index != 0) return false;
  return sampleUsable(sample);
}

const DivMemoryComposition* DivPlatformLP::getMemCompo(int index) {
  return index == 0 ? &memCompo : NULL;
}

// --- DPCM encoder --------------------------------------------------------
// greedy with exact predictor feedback: the chip predictor is a signed
// 12-bit accumulator starting at 0 on every voice enable; for each
// target, emit the byte whose decoded delta lands closest (measured
// law in test/lp/probe_lp.cpp). representable magnitudes are limited
// by the signed byte: 0..127 positive, 0..128 negative (shift 8,
// mantissa 0).
static int lpWrap12(int v) {
  int u = v & 0xfff;
  return (u & 0x800) ? u - 0x1000 : u;
}

static int lpDecDelta(int8_t b) {
  int sign = b < 0 ? -1 : 1;
  int v = b < 0 ? -b : b;
  int sh = v >> 4;
  v &= 15;
  return sign * (sh ? ((16 + v) << (sh - 1)) : v);
}

static int8_t lpEncDelta(int d) {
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

struct LpEncoder {
  int pred;
  LpEncoder():
    pred(0) {}
  uint8_t emit(int target12) {
    int8_t b = lpEncDelta(lpWrap12(target12 - pred));
    pred = lpWrap12(pred + lpDecDelta(b));
    return (uint8_t)b;
  }
};

// Build the 4 MiB PCM ROM from the song's samples, DPCM-encoded as
// described in the file header. Samples are packed sequentially into
// the sixteen 256 KiB banks (never crossing a bank boundary, loop
// anchors 4-aligned); a sample that does not fit simply is not loaded
// (its voice then reads the reserved silent byte: no sound at all).
void DivPlatformLP::renderSamples(int chipID) {
  if (parent == NULL) return;
  pcmRom.assign(LP_ROM_SIZE, 0);
  memCompo = DivMemoryComposition();
  memCompo.name = "PCM ROM";
  memCompo.capacity = LP_ROM_SIZE;
  int n = parent->song.sampleLen;
  sampleBank.assign(n, 0);
  samplePlayMode.assign(n, 0);
  sampleStart.assign(n, LP_SILENT_POS);
  sampleLoopWord.assign(n, LP_SILENT_POS >> 2);
  sampleEndWord.assign(n, LP_SILENT_POS >> 2);
  sampleLoaded.assign(n, 0);
  int cursor = LP_PACK_START;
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
      // empty sample: play the reserved silent byte
      sampleLoaded[i] = 1;
      continue;
    }
    const auto sampleVal = [data16, data8](unsigned int idx) -> int32_t {
      return data16 != NULL ? (int32_t)data16[idx] : ((int32_t)data8[idx] << 8);
    };
    const auto target12 = [&sampleVal](unsigned int idx) -> int {
      long v = lround((double)sampleVal(idx) / 16.0);
      if (v > 2047) v = 2047;
      if (v < -2048) v = -2048;
      return (int)v;
    };
    // loop region [loopStart, loopEnd): the chip loops between the
    // anchor byte at loopStart and the end byte at loopEnd. anything
    // past loopEnd is not played, sample data after the region is
    // dropped (Furnace loop semantics). backward/ping-pong modes use
    // the chip's hardware traversal bits (reverse/alternate in
    // bankMode, from samplePlayMode in writeSampleRegs), like the GP
    // platform's addrCtl bits: the core walks the stream backwards
    // (reverse) or bounces between the loop points (alternate),
    // integrating the stored signed deltas in fetch order. the
    // packer lays out and encodes each mode for its traversal (see
    // the file header); the intro before the loop plays forward.
    bool loop = s->loop && s->loopStart >= 0 && s->loopEnd > s->loopStart &&
                (unsigned int)s->loopEnd <= len;
    unsigned int ls = loop ? (unsigned int)s->loopStart : 0;
    unsigned int le = loop ? (unsigned int)s->loopEnd : len;
    unsigned int loopLen = le - ls;
    bool backward = loop && s->loopMode == DIV_SAMPLE_LOOP_BACKWARD;
    bool pingpong = loop && s->loopMode == DIV_SAMPLE_LOOP_PINGPONG && loopLen >= 2;
    // loopAddress/endAddress are stored as word << 2 in the chip, so
    // both byte positions must be 4-aligned: k hold-bytes inside the
    // loop align the end point (forward/backward: the wrap byte;
    // ping-pong: its last cycle byte, the bounce point).
    int k = 0;
    if (loop) {
      k = pingpong ? ((4 - ((int)(loopLen - 1) & 3)) & 3)
                   : ((4 - ((int)loopLen & 3)) & 3);
    }
    unsigned int total = loop ? (pingpong ? (le + (unsigned int)k)
                                          : (le + (unsigned int)k + 1))
                              : (len + 8);
    // larger than one bank can never be placed (the placement loop
    // below would never terminate): not loaded, voice stays silent
    if ((int)total > LP_BANK_SIZE) continue;
    // placement: stay inside one bank; for loops also align the
    // anchor (backward: its mirror image, total-1-ls bytes into the
    // block, since playback runs from high addresses down)
    for (;;) {
      int bankPos = cursor & (LP_BANK_SIZE - 1);
      if (bankPos + (int)total > LP_BANK_SIZE) {
        cursor += LP_BANK_SIZE - bankPos;
        continue;
      }
      if (loop) {
        int anchorOff = backward ? (int)(total - 1 - ls) : (int)ls;
        if (((bankPos + anchorOff) & 3) != 0) {
          cursor += (4 - ((bankPos + anchorOff) & 3)) & 3;
          continue;
        }
      }
      break;
    }
    if (cursor + (int)total > LP_ROM_SIZE) continue; // does not fit: not loaded
    int bank = cursor >> 18;
    int basePos = cursor & (LP_BANK_SIZE - 1);
    int startPos = basePos;
    size_t out = (size_t)cursor;
    LpEncoder enc;
    unsigned int written = 0;
    // The wrap/final byte must return the predictor to the exact
    // value it had right after the anchor byte, or repeats drift by
    // the anchor/wrap quantization mismatch every cycle until the
    // 12-bit predictor wraps through its rail (audible plunge). If
    // that exact delta is not representable, nudge the last emitted
    // byte (a hold byte, or the final cycle byte - never the anchor
    // itself) by the smallest amount that makes both it and the
    // wrap delta exact, so the cycle sums to exactly zero.
    const auto exactZeroTweak = [&](int anchorPred, size_t lastPos, bool canTweak) {
      int need = lpWrap12(anchorPred - enc.pred);
      if (!canTweak || lpDecDelta(lpEncDelta(need)) == need) return;
      int lastDelta = lpDecDelta((int8_t)pcmRom[lastPos]);
      for (int mag = 1; mag <= 256; mag++) {
        bool tweaked = false;
        for (int sgn = -1; sgn <= 1 && !tweaked; sgn += 2) {
          int d = sgn * mag;
          int newLast = lastDelta + d;
          int need2 = lpWrap12(anchorPred - (enc.pred + d));
          if (lpDecDelta(lpEncDelta(newLast)) == newLast &&
              lpDecDelta(lpEncDelta(need2)) == need2) {
            pcmRom[lastPos] = (uint8_t)lpEncDelta(newLast);
            enc.pred = lpWrap12(enc.pred + d);
            tweaked = true;
          }
        }
        if (tweaked) break;
      }
    };
    if (loop && backward) {
      // mirror layout: playback byte j lives at top-j (top = block
      // base + total - 1); the anchor byte is playback byte ls and
      // the wrap byte sits at the block base (endAddress). the
      // core's reverse traversal fetches intro, anchor, cycle, wrap,
      // then repeats the cycle - the forward scheme in mirror image.
      const auto qIdx = [&](unsigned int p) -> unsigned int {
        return p < ls ? p : (le - 1 - (p - ls));
      };
      size_t o = (size_t)cursor + total - 1;
      int anchorPred = 0;
      for (unsigned int p = 0; p < le; p++) {
        pcmRom[o--] = enc.emit(target12(qIdx(p)));
        if (p == ls) anchorPred = enc.pred;
        written++;
      }
      int holdT = target12(qIdx(le - 1));
      for (int j = 0; j < k; j++) {
        pcmRom[o--] = enc.emit(holdT);
        written++;
      }
      exactZeroTweak(anchorPred, o + 1, written > ls + 1);
      pcmRom[o--] = enc.emit(anchorPred);
      written++;
      sampleLoopWord[i] = (basePos + (int)(total - 1 - ls)) >> 2;
      sampleEndWord[i] = basePos >> 2;
      startPos = basePos + (int)total - 1;
      samplePlayMode[i] = 1;
    } else if (loop && pingpong) {
      // forward layout; the alternate bounce fetches every cycle byte
      // twice per round trip, so the cycle must sum to exactly zero:
      // the final cycle byte (at endAddress, the bounce point) emits
      // the anchor predictor instead of the loop-end target, and the
      // anchor byte carries the loop-end value instead of the
      // loop-start value (one first-pass sample at the loop entry).
      int anchorPred = 0;
      for (unsigned int p = 0; p + 1 < le; p++) {
        int tgt = (p == ls) ? target12(le - 1) : target12(p);
        pcmRom[out++] = enc.emit(tgt);
        if (p == ls) anchorPred = enc.pred;
        written++;
      }
      int holdT = target12(le - 1);
      for (int j = 0; j < k; j++) {
        pcmRom[out++] = enc.emit(holdT);
        written++;
      }
      exactZeroTweak(anchorPred, out - 1, written > ls + 1);
      pcmRom[out++] = enc.emit(anchorPred);
      written++;
      sampleLoopWord[i] = (basePos + (int)ls) >> 2;
      sampleEndWord[i] = (basePos + (int)le - 1 + k) >> 2;
      samplePlayMode[i] = 2;
    } else if (loop) {
      int anchorPred = 0;
      for (unsigned int p = 0; p < le; p++) {
        pcmRom[out++] = enc.emit(target12(p));
        if (p == ls) anchorPred = enc.pred;
        written++;
      }
      int holdT = target12(le - 1);
      for (int j = 0; j < k; j++) {
        pcmRom[out++] = enc.emit(holdT);
        written++;
      }
      exactZeroTweak(anchorPred, out - 1, written > ls + 1);
      pcmRom[out++] = enc.emit(anchorPred);
      written++;
      sampleLoopWord[i] = (basePos + (int)ls) >> 2;
      sampleEndWord[i] = (basePos + (int)le + k) >> 2;
    } else {
      for (unsigned int p = 0; p < len; p++) {
        pcmRom[out++] = enc.emit(target12(p));
        written++;
      }
      // decay tail: walk the predictor to 0 (silence) rather than
      // freezing at the last sample value (a 0x00 byte is delta 0, so
      // plain zero padding would hold a DC level forever)
      pcmRom[out++] = enc.emit(enc.pred * 3 / 4);
      written++;
      pcmRom[out++] = enc.emit(enc.pred / 2);
      written++;
      pcmRom[out++] = enc.emit(0);
      written++;
      pcmRom[out++] = enc.emit(0);
      written++;
      // pad with zero-delta bytes to the 4-aligned end point; with
      // loop == end the voice re-reads the same zero byte: silence
      int endPos = basePos + (int)written;
      while ((endPos & 3) != 0) {
        pcmRom[out++] = enc.emit(0);
        written++;
        endPos++;
      }
      sampleLoopWord[i] = endPos >> 2;
      sampleEndWord[i] = endPos >> 2;
    }
    sampleBank[i] = bank;
    sampleStart[i] = startPos;
    sampleLoaded[i] = 1;
    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_SAMPLE, s->name, i,
                                              (size_t)cursor, (size_t)cursor + written));
    cursor += (int)written;
  }
  romUsed = (size_t)cursor;
  memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_RESERVED, "Silent byte", -1,
                                            LP_SILENT_POS, LP_SILENT_POS + 1));
  memCompo.used = romUsed;
  memCompo.memory = pcmRom.data();
}

void DivPlatformLP::setFlags(const DivConfig& flags) {
  rate = LP_RATE;
}

int DivPlatformLP::init(DivEngine* p, int channels, int sugRate, const DivConfig& flags) {
  parent = p;
  dumpWrites = false;
  skipRegisterWrites = false;

  for (int i = 0; i < LP_CHANS; i++) {
    isMuted[i] = false;
    oscBuf[i] = new DivDispatchOscBuffer;
  }
  setFlags(flags);
  notifyPitchTable();
  reset();

  return LP_CHANS;
}

void DivPlatformLP::reset() {
  memset(regPool, 0, sizeof(regPool));
  memset(enableMask, 0, sizeof(enableMask));
  regSelected = -1;
  lp->reset();
  for (int i = 0; i < LP_CHANS; i++) {
    chan[i] = DivPlatformLP::Channel(parent->song.compatFlags.linearPitch);
    chan[i].pitchTable = &pitchTable;
    chan[i].std.setEngine(parent);
  }

  forceIns();
}

void DivPlatformLP::onSongLoop() {
}

void DivPlatformLP::quit() {
  for (int i = 0; i < LP_CHANS; i++) {
    delete oscBuf[i];
  }
}

DivPlatformLP::DivPlatformLP():
  romUsed(0),
  regSelected(-1) {
  memset(regPool, 0, sizeof(regPool));
  memset(enableMask, 0, sizeof(enableMask));
  pcmRom.assign(LP_ROM_SIZE, 0);
  lp = new lpLib::LP(pcmRom);
  memCompo.name = "PCM ROM";
  memCompo.capacity = LP_ROM_SIZE;
  memCompo.memory = pcmRom.data();
}

DivPlatformLP::~DivPlatformLP() {
  delete lp;
}
