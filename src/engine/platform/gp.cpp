/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2026 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/* Roland GP (Toshiba TC24SC201AF) tone generator platform.
 *
 * FCE-DPCM - the wave ROM layout the chip expects (24-bit address space:
 * a 20-bit play pointer plus a 4-bit bank register per voice = 16 banks of
 * 1 MiB). Each bank holds a 32 KiB delta-scalar table at its start and the
 * delta streams after it:
 *
 *   [0x00000, 0x00400)  reserved
 *   [0x00400, 0x08000)  block exponent table
 *   [0x08000, 0x100000) DPCM delta streams
 *
 * Sample data is 8-bit signed DPCM deltas. Every 16 consecutive deltas form
 * a block which shares one 4-bit exponent nibble; the nibble for the block
 * starting at ROM address A lives in byte (A >> 5) of the same bank
 * (low nibble if bit 4 of A is clear, high nibble otherwise) - that fetch
 * pattern is hardwired into the chip's address decoder, which is what forces
 * the table/data split above.
 *
 * Delta scale for exponent n:
 *   n = 0..10 -> 2^(n+1)
 *   n = 15    -> 1
 * The decoded accumulator value is the running sum of (delta * scale).
 *
 * Address registers (all start addresses are ROM byte addresses in the
 * 20-bit bank window):
 *   AddrCurrent = start + pos
 *   AddrEnd    = last byte played (inclusive)
 *   AddrLoop   = loop restart address; when the pointer hits AddrEnd it
 *                jumps to AddrLoop exactly. For one-shot samples AddrLoop is
 *                set to AddrEnd so the voice parks on a zero delta.
 * Note off vs note release (user's request, 2026-12-21):
 *   OFF (plain key-off)  - hard cut. Both TV volume stages are set to target 0
 *                          at the instant rate and the voice mask bit is
 *                          cleared, so the channel is dead at once. No release
 *                          envelope runs, whatever the instrument says.
 *   === (note release)   - the ONLY thing that starts the instrument's release
 *                          stage chain (gp.rel), with the voice left keyed on
 *                          so the DPCM keeps advancing under the fade. With
 *                          relEnable off or an empty rel chain it falls back to
 *                          the hard cut.
 *   DIV_MACRO_REL / note-cut "macro release" releases the tracker macros only
 *                          and does NOT start the GP release envelope.
 *
 * Loop regions must accumulate to exactly 0 over [loopStart, loopEnd) or the
 * accumulator drifts on every pass. The encoder enforces this for both the
 * stored delta sum and the chip's folded accumulator step (each loop block
 * runs at an even scale, see fceEncode in sample.cpp). Where the closing
 * correction goes is decided per sample by DivSample::render():
 *   - if the loop already closes on its own (the normal case for a loop that
 *     spans a whole number of periods) nothing is inserted at all;
 *   - otherwise a one-sample seam is inserted at loopStart so the loop proper
 *     starts one position later (AddrLoop = start + loopStart + 1) and every
 *     pass enters it in the same state. That seam sample is played once, in
 *     the first pass, and the sample's own length is NOT grown to account for
 *     it - the waveform the editor draws skips it (see fceDecodeDisplay).
 *
 * Reverse (AddrControl b7) and ping-pong (b6) playback:
 *   the hardware walks the address backwards and simply ADDS the deltas it
 *   finds there (verified against Nuked-SC55). To retrace the waveform the
 *   ROM stream for a reverse-played sample is stored with every delta
 *   sign-inverted, which is exactly how reverse samples are laid out in the
 *   original ROMs. Ping-pong bounces at AddrEnd/AddrLoop via the direction
 *   latch (Phase b15) without jumping, so its return leg plays the same
 *   deltas walking back.
 */

#include "gp.h"
#include "sound/gp/gp_presets.h"
#include "../engine.h"
#include "../../ta-log.h"
#include <string.h>
#include <math.h>

// FCE-DPCM layout: 16 banks of 1 MiB = 16 MiB wave ROM space
#define FCE_ROM_SIZE 0x1000000
#define FCE_BANK_SIZE 0x100000
#define FCE_BANK_DATA (FCE_BANK_SIZE-0x8000)
#define FCE_EXP_BASE 0x400
#define FCE_DATA_BASE 0x8000

// clocks per voice iteration: (28 voices + 1 spare slot) * 25 clocks
#define GP_CLOCKS_PER_ITER 725
// phase accumulator base: Pitch units per source step per iteration
#define GP_PITCH_BASE 16384

// envelope rate/shape byte: fast clock, linear branch, zero step shift
// (level snaps to target immediately)
#define GP_ENV_RATE_INSTANT 0xBA

// RAM1 slots
#define GP_R1_END 0
#define GP_R1_LOOP 2
#define GP_R1_CUR 4
// RAM2 slots
#define GP_R2_PITCH 0
#define GP_R2_PAN 1
#define GP_R2_SENDS 2
#define GP_R2_VOL1 3
#define GP_R2_VOL2 4
#define GP_R2_CUTOFF 5
#define GP_R2_CTRL 6
#define GP_R2_ADDRCTL 7
#define GP_R2_PHASE 8
#define GP_R2_VOL1LEVEL 9
#define GP_R2_VOL2LEVEL 10
#define GP_R2_CUTOFFLEVEL 11

void DivPlatformGP::selectChannel(int ch) {
  gp.write8(0x3e,ch&0x1f);
}

// RAM1 slot -> base address of its 4-address write group
static inline int gpRam1Base(int slot) {
  return ((slot&1)?0x24:0x04)+((slot&4)?0:((slot&2)?4:8));
}

// RAM2 slot -> address of its high byte
static inline int gpRam2Base(int slot) {
  return ((slot&8)?0x30:0x10)+((slot&7)<<1);
}

void DivPlatformGP::writeRam1(int ch, int slot, unsigned int val) {
  selectChannel(ch);
  int base=gpRam1Base(slot);
  gp.write8(base+1,(val>>16)&0xf);
  gp.write8(base+2,(val>>8)&0xff);
  gp.write8(base+3,val&0xff);
}

void DivPlatformGP::writeRam2(int ch, int slot, unsigned short val) {
  selectChannel(ch);
  int base=gpRam2Base(slot);
  gp.write8(base,(val>>8)&0xff);
  gp.write8(base+1,val&0xff);
}

void DivPlatformGP::commitVoiceMask() {
  gp.write8(0x00,(voiceMask>>24)&0xf);
  gp.write8(0x01,(voiceMask>>16)&0xff);
  gp.write8(0x02,(voiceMask>>8)&0xff);
  gp.write8(0x03,voiceMask&0xff);
  // any read of the mask window commits the pending mask
  gp.read8(0x00);
}

// How close to its target a TV ramp can get: the level only moves when the
// scaled error plus the envelope-clock dither reaches the next level unit, so
// a slow proportional rate stalls a little short of the target (the chip's
// calcTv does exactly this). The stage chain advances within this band; the
// instrument editor uses the same rule so its timing matches playback.
static int gpSettleBand(unsigned char rate) {
  bool w1=(rate&0xf0)==0;
  bool w2=w1||(rate&0x10)!=0;
  bool w3=((rate&0x80)==0)||(((rate&0x40)==0)&&(!w2||(rate&0x20)==0));
  if (w3) return 1; // constant-speed branch snaps onto the target
  int shift=(10-(rate&15))&15;
  return (shift>4)?((1<<(shift-4))-1):1;
}

void DivPlatformGP::keyOnChip(int ch) {
  const Channel& c=chan[ch];
  if (c.sample<0 || c.sample>=parent->song.sampleLen || !sampleLoaded[c.sample]) {
    keyOffChip(ch);
    return;
  }

  unsigned int start=sampleOff[c.sample];
  unsigned int end=sampleEndOff[c.sample];
  unsigned int loop=sampleLoopOff[c.sample];

  writeRam1(ch,GP_R1_END,end&0xfffff);
  writeRam1(ch,GP_R1_LOOP,loop&0xfffff);
  if (c.setPos) {
    writeRam1(ch,GP_R1_CUR,(start+c.audPos)&0xfffff);
  } else {
    writeRam1(ch,GP_R1_CUR,start&0xfffff);
  }
  // pitch source = own channel; bits 11:8 = wave ROM bank of the sample;
  // b6 = ping-pong (alt loop), b7 = reverse playback
  DivSample* smp=(c.sample>=0 && c.sample<parent->song.sampleLen)?parent->song.sample[c.sample]:NULL;
  unsigned int bank=(start>>20)&15;
  unsigned short addrCtl=(unsigned short)((ch&31)|(bank<<8));
  if (smp!=NULL) {
    if (smp->loopMode==DIV_SAMPLE_LOOP_PINGPONG) addrCtl|=0x40;
    if (smp->loopMode==DIV_SAMPLE_LOOP_BACKWARD) addrCtl|=0x80;
  }
  writeRam2(ch,GP_R2_ADDRCTL,addrCtl);
  writeRam2(ch,GP_R2_PHASE,0);
  // re-assert the current sends (instrument value or the macro's first step —
  // the macro tick runs before keyOnChip in the same tick, and used to be
  // clobbered here, which made the first macro step a no-op)
  writeSends(ch);

  // TV envelopes from the instrument (DivInstrumentGP).
  // Vol1 carries the volume envelope (multi-stage), Vol2 the tracker volume.
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);

  // Control: bits14:8 = TVF damping (77 -> q=1.2, critically damped),
  // bit1 = tap: 1 -> highpass (v3), 0 -> lowpass
  writeRam2(ch,GP_R2_CTRL,(unsigned short)((ins->gp.cutDamp<<8)|(ins->gp.cutHighpass?2:0)));

  chan[ch].envPos=0;
  chan[ch].relPos=0;
  chan[ch].cutPos=0;
  chan[ch].inRelease=false;
  chan[ch].relNote=false;
  chan[ch].envPrevLevel=-1;
  chan[ch].cutPrevLevel=-1;
  // the pattern's 13xx-18xx ramp state lasts until the next note: the
  // instrument re-takes control of the filter and the envelopes here
  chan[ch].cutRampManual=false;
  chan[ch].cutRampArmed=false;
  chan[ch].volRampManual=false;
  chan[ch].volRampArmed=false;
  chan[ch].cutRampRate=0;
  chan[ch].volRampRate=0;
  chan[ch].cutSlide=0;
  writeRam2(ch,GP_R2_VOL1LEVEL,(unsigned short)(ins->gp.volInit<<7));
  writeRam2(ch,GP_R2_CUTOFFLEVEL,(unsigned short)(ins->gp.cutInit<<7));
  // levels to hold while the envelopes are off (see the "Use envelope"
  // checkboxes); the Cutoff / Volume Ramp Target macros overwrite these
  chan[ch].cutHold=ins->gp.cutInit;
  chan[ch].cutHoldReg=(unsigned short)((ins->gp.cutInit<<7)&0x7fff);
  chan[ch].cutIndexHeld=false;
  chan[ch].volHold=ins->gp.volInit;
  // The chip's key-on iteration is an inactive pass: it zeroes the TV
  // volume levels and its cutoff envelope step rewrites the cutoff level
  // register (see gpLib voicePass/calcTv), so the initial levels written
  // above would be lost. stepEnvelopes re-asserts them once that iteration
  // has run (it is detected via the AddrControl key latch).
  chan[ch].envInitPending=true;
  if (!ins->gp.volEnvEnable) {
    // volume envelope switched off: Vol1 holds the initial level and its
    // ramp register is pinned at the instant rate (the level simply stays,
    // measured in test/gp/probe_svfhold.cpp), so the Volume Ramp Speed and
    // Volume Ramp Target macros own the volume ramp from here on.
    chan[ch].envTargetLevel=-1;
    chan[ch].envSettleBand=1;
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((ins->gp.volInit<<8)|GP_ENV_RATE_INSTANT));
  } else if (!ins->gp.vol.point.empty()) {
    const DivInstrumentGPPoint& p=ins->gp.vol.point[0];
    chan[ch].envTargetLevel=p.level<<7;
    chan[ch].envSettleBand=gpSettleBand(p.rate);
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((p.level<<8)|p.rate));
  } else {
    chan[ch].envTargetLevel=-1;
  }
  if (!ins->gp.cutEnvEnable) {
    // cutoff envelope switched off: same as above for the filter - the
    // cutoff holds cutInit and the Cutoff / Resonance macros drive it.
    chan[ch].cutTargetLevel=-1;
    chan[ch].cutSettleBand=1;
    writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((ins->gp.cutInit<<8)|GP_ENV_RATE_INSTANT));
  } else if (!ins->gp.cut.point.empty()) {
    const DivInstrumentGPPoint& p=ins->gp.cut.point[0];
    chan[ch].cutTargetLevel=p.level<<7;
    chan[ch].cutSettleBand=gpSettleBand(p.rate);
    writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((p.level<<8)|p.rate));
  } else {
    chan[ch].cutTargetLevel=-1;
  }
  writeVol(ch);
  writePitch(ch);
  writePan(ch);

  voiceMask|=1<<ch;
  commitVoiceMask();
}

// Reset the pattern-driven (13xx-18xx) ramp state; it ends with the note.
void DivPlatformGP::resetRampState(int ch) {
  Channel& c=chan[ch];
  c.cutRampManual=false;
  c.cutRampArmed=false;
  c.volRampManual=false;
  c.volRampArmed=false;
  c.cutRampRate=0;
  c.volRampRate=0;
  c.envPrevLevel=-1;
  c.cutPrevLevel=-1;
}

// OFF - plain key-off: cut the channel dead, right now.
//
// The user asked (2026-12-21): «я хочу, чтобы релиз огибающей был только при
// ===, ноте релиза, а OFF, простой key-off обрезал канал». Measured before
// this change (test/gp/chkrelease.py, saw + relEnable=1 + a slow release
// chain): OFF did NOT cut anything - it ran the release chain and the voice
// was still fading 1.8 s later. It is now an immediate cut.
void DivPlatformGP::cutChip(int ch) {
  resetRampState(ch);
  chan[ch].inRelease=false;
  chan[ch].relNote=false;
  chan[ch].envTargetLevel=-1;
  chan[ch].cutTargetLevel=-1;
  chan[ch].envInitPending=false;
  // Silence both TV volume stages at the INSTANT rate first, so the cut does
  // not depend on when the voice-mask write lands in the chip's iteration.
  // Target 0 + rate 0xBA is a fixed point of the linear branch (see
  // pinVolRamp), so level and multiplier both settle on 0 and stay there.
  writeRam2(ch,GP_R2_VOL1,(unsigned short)GP_ENV_RATE_INSTANT);
  writeRam2(ch,GP_R2_VOL1LEVEL,0);
  writeRam2(ch,GP_R2_VOL2,(unsigned short)GP_ENV_RATE_INSTANT);
  writeRam2(ch,GP_R2_VOL2LEVEL,0);
  // ... and un-key the voice so the chip stops walking the DPCM stream.
  voiceMask&=~(1<<ch);
  commitVoiceMask();
}

// === - note release: run the instrument's release stage chain, keeping the
// voice keyed on so the DPCM keeps advancing under the fade. This is the ONLY
// place the GP release envelope is started (user's request, 2026-12-21).
void DivPlatformGP::releaseChip(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  resetRampState(ch);
  if (ins->gp.relEnable && !ins->gp.rel.point.empty()) {
    chan[ch].inRelease=true;
    chan[ch].relPos=0;
    const DivInstrumentGPPoint& p=ins->gp.rel.point[0];
    chan[ch].envTargetLevel=p.level<<7;
    chan[ch].envSettleBand=gpSettleBand(p.rate);
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((p.level<<8)|p.rate));
    return;
  }
  // no release chain in this instrument: the voice must not hang keyed on
  // forever, so fall back to the hard cut
  cutChip(ch);
}

void DivPlatformGP::keyOffChip(int ch) {
  // keyOffChip() is now always the hard cut: it is what a note-on with an
  // unusable sample falls back to. The release envelope is reached only via
  // releaseChip(), which === (note release) triggers.
  cutChip(ch);
}

// The chip's TV envelope glitch, and the one register write that avoids it.
//
// In the EXPONENTIAL branch of gpLib::GP::calcTv() (the chip is frozen, so
// this cannot be fixed there) the iteration that carries the level across the
// target clamps the LEVEL register to target<<7 but still derives the volume
// MULTIPLIER from the unclamped extrapolated value:
//
//     if(write && m_regs.nfs) { if(xnor) *levelcur=...; else *levelcur=target<<7; }
//     if(e==0) *volmul = sum2_l & 0x7ffe;          // <-- unclamped sum2_l
//
// When that extrapolated value has gone negative, `sum2_l & 0x7ffe` turns it
// into a near-full-scale multiplier for exactly one chip iteration. Measured
// through the engine (test/gp/chkrelease.py, a 220 Hz sine, release rate
// 0x1E, which IS an exponential-family rate - see tvShape() in gp_internal.h):
// the output jumps from 0 to -4209 for two samples at the exact instant the
// release level reaches 0. That is the click the user reported.
//
// A rate byte of 0xBA is NOT exponential (tvShape() gives exponential=0, so
// the chip takes the linear branch) and with level==target it is a fixed
// point: sum1 = 0, shifted = 0, so both the level and the multiplier land on
// the target and stay there forever. So the resting state of every ramp must
// be (target<<8)|0xBA, and pinning it the moment the target is reached keeps
// the shaped branch from ever crossing its own target.
void DivPlatformGP::pinVolRamp(int ch) {
  int target=chan[ch].envTargetLevel;
  if (target<0) return;
  unsigned char level=(unsigned char)((target>>7)&255);
  writeRam2(ch,GP_R2_VOL1,(unsigned short)((level<<8)|GP_ENV_RATE_INSTANT));
  writeRam2(ch,GP_R2_VOL1LEVEL,(unsigned short)((level<<7)&0x7fff));
  chan[ch].envPrevLevel=-1;
}

void DivPlatformGP::pinCutRamp(int ch) {
  int target=chan[ch].cutTargetLevel;
  if (target<0) return;
  unsigned char level=(unsigned char)((target>>7)&255);
  writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((level<<8)|GP_ENV_RATE_INSTANT));
  writeRam2(ch,GP_R2_CUTOFFLEVEL,(unsigned short)((level<<7)&0x7fff));
  chan[ch].cutPrevLevel=-1;
}

// advance the volume (or release) stage chain once its current target is hit
void DivPlatformGP::advanceVolChain(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  DivInstrumentGPEnvelope& env=chan[ch].inRelease?ins->gp.rel:ins->gp.vol;
  unsigned char& pos=chan[ch].inRelease?chan[ch].relPos:chan[ch].envPos;
  if (env.point.empty()) {
    pinVolRamp(ch);
    chan[ch].envTargetLevel=-1;
    return;
  }
  if (pos+1<env.point.size()) {
    pos++;
  } else if (env.loopEnd!=255 && env.loopEnd<env.point.size() && env.loopStart<=env.loopEnd && env.loopStart<env.point.size()) {
    pos=env.loopStart;
  } else {
    // chain finished: hold at the last target. This USED to just stop
    // watching the register - "hold at the last target" without ever writing
    // it - which left an exponential-family rate byte running forever and
    // produced the click described above. Pin it instead.
    pinVolRamp(ch);
    chan[ch].envTargetLevel=-1;
    return;
  }
  // pin the stage that just settled before the next stage's (possibly
  // exponential) ramp takes over, so the crossing itself cannot glitch
  pinVolRamp(ch);
  const DivInstrumentGPPoint& p=env.point[pos];
  chan[ch].envTargetLevel=p.level<<7;
  chan[ch].envSettleBand=gpSettleBand(p.rate);
  chan[ch].envPrevLevel=-1;
  writeRam2(ch,GP_R2_VOL1,(unsigned short)((p.level<<8)|p.rate));
}

// advance the filter stage chain
void DivPlatformGP::advanceCutChain(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  DivInstrumentGPEnvelope& env=ins->gp.cut;
  if (env.point.empty()) {
    pinCutRamp(ch);
    chan[ch].cutTargetLevel=-1;
    return;
  }
  if (chan[ch].cutPos+1<env.point.size()) {
    chan[ch].cutPos++;
  } else if (env.loopEnd!=255 && env.loopEnd<env.point.size() && env.loopStart<=env.loopEnd && env.loopStart<env.point.size()) {
    chan[ch].cutPos=env.loopStart;
  } else {
    // chain finished: hold at the last cutoff target (same pin as the volume)
    pinCutRamp(ch);
    chan[ch].cutTargetLevel=-1;
    return;
  }
  pinCutRamp(ch);
  const DivInstrumentGPPoint& p=env.point[chan[ch].cutPos];
  chan[ch].cutTargetLevel=p.level<<7;
  chan[ch].cutSettleBand=gpSettleBand(p.rate);
  chan[ch].cutPrevLevel=-1;
  writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((p.level<<8)|p.rate));
}

// per-output-frame envelope sequencer: the TV levels move at chip rate, so
// stage completion is detected here (once per rendered frame) rather than at
// the 60Hz tracker tick rate
void DivPlatformGP::stepEnvelopes() {
  const gpLib::GP::Regs& r=gp.regs();
  for (int i=0; i<28; i++) {
    if (chan[i].envInitPending) {
      // re-assert the instrument's initial levels: the chip's key-on
      // iteration (an inactive pass) zeroes the TV volume levels and
      // rewrites the cutoff level register, so the values written at
      // key-on are lost. The AddrControl key latch tells us when that
      // iteration has actually run; until then the writes are idempotent.
      // re-assert whatever the channel is holding: the instrument's init
      // level, or the level the Cutoff / Volume Ramp Target macro wrote
      // while the envelope is switched off (cutHold/volHold above)
      writeRam2(i,GP_R2_VOL1LEVEL,(unsigned short)(chan[i].volHold<<7));
      // re-assert the RAW cutoff register: with the widened Cutoff macro the
      // fine coefficient bits live in there and cutHold<<7 would wipe them.
      // the RATE register has to be re-asserted too - key-on leaves the
      // instant rate 0xBA in it, and that rate rewrites the level register
      // to target<<7 on every chip iteration, destroying the fine bits
      if (chan[i].cutIndexHeld) {
        writeCutoffIndexReg(i);
      } else {
        writeRam2(i,GP_R2_CUTOFFLEVEL,chan[i].cutHoldReg);
      }
      if (r.ram2[i][GP_R2_ADDRCTL]&0x20) {
        // key-on iteration passed: the ramps start from the levels above
        chan[i].envInitPending=false;
      }
      continue; // no settle detection until the ramps really start
    }
    if (chan[i].envTargetLevel>=0) {
      int level=r.ram2[i][GP_R2_VOL1LEVEL]&0x7fff;
      // The glitch happens on the chip iteration that CARRIES the level across
      // the target, and a register write only takes effect on the next one -
      // so waiting until the level has already arrived is too late for a fast
      // ramp (measured: rate 0x35 steps 4->0 in a single iteration and still
      // clicked). Watch how far the level moved since the previous call and
      // pin as soon as the NEXT iteration would reach the target.
      int step=(chan[i].envPrevLevel>=0)?abs(level-chan[i].envPrevLevel):0;
      chan[i].envPrevLevel=level;
      if (abs(level-chan[i].envTargetLevel)<=chan[i].envSettleBand+step) {
        if (chan[i].volRampManual) {
          // a pattern-driven volume sweep reached its target: hold the
          // level instead of advancing the instrument's chain. pin the
          // ramp register to the instant rate - with an exponential-family
          // rate the shaped branch can collapse the level to zero exactly
          // at its target (chip quirk, see probe_tv.cpp), so the resting
          // state must always be the linear instant rate.
          writeRam2(i,GP_R2_VOL1,(unsigned short)(((chan[i].envTargetLevel>>7)&255)<<8|GP_ENV_RATE_INSTANT));
          chan[i].volRampManual=false;
          chan[i].envTargetLevel=-1;
        } else {
          advanceVolChain(i);
        }
      }
    }
    if (chan[i].cutTargetLevel>=0) {
      int level=r.ram2[i][GP_R2_CUTOFFLEVEL]&0x7fff;
      int step=(chan[i].cutPrevLevel>=0)?abs(level-chan[i].cutPrevLevel):0;
      chan[i].cutPrevLevel=level;
      if (abs(level-chan[i].cutTargetLevel)<=chan[i].cutSettleBand+step) {
        if (chan[i].cutRampManual) {
          // a pattern-driven filter sweep reached its target: hold the
          // level instead of advancing the instrument's chain (same pin as
          // the volume ramp above).
          writeRam2(i,GP_R2_CUTOFF,(unsigned short)(((chan[i].cutTargetLevel>>7)&255)<<8|GP_ENV_RATE_INSTANT));
          chan[i].cutRampManual=false;
          chan[i].cutTargetLevel=-1;
        } else {
          advanceCutChain(i);
        }
      }
    }
  }
}

void DivPlatformGP::writePitch(int ch) {
  unsigned int freq=chan[ch].freq;
  if (freq>0xffff) freq=0xffff;
  writeRam2(ch,GP_R2_PITCH,(unsigned short)freq);
}

void DivPlatformGP::writeVol(int ch) {
  // Vol2 carries the tracker volume: coarse coefficient = outVol/64, max ~2.0.
  // Vol1 is left to the instrument's volume envelope.
  int target=chan[ch].outVol;
  if (target>255) target=255;
  if (target<0) target=0;
  regVol2[ch]=((unsigned short)target<<8)|GP_ENV_RATE_INSTANT;
  writeRam2(ch,GP_R2_VOL2,regVol2[ch]);
}

void DivPlatformGP::writePan(int ch) {
  unsigned short pan=0;
  if (!isMuted[ch]) {
    pan=(((unsigned short)(chan[ch].panL>>1))<<8)|((unsigned short)(chan[ch].panR>>1));
  }
  regPan[ch]=pan;
  writeRam2(ch,GP_R2_PAN,pan);
}

void DivPlatformGP::writeSends(int ch) {
  unsigned short sends=0;
  if (!isMuted[ch]) {
    sends=(((unsigned short)(chan[ch].sendA>>1))<<8)|((unsigned short)(chan[ch].sendB>>1));
  }
  writeRam2(ch,GP_R2_SENDS,sends);
}

// ---- filter / volume ramp controls ------------------------------------
// shared by the 13xx-18xx pattern effects and the Cutoff / Resonance /
// Volume Ramp Speed / Volume Ramp Target macros, so a macro step and the
// matching pattern effect do exactly the same thing.

// TvCutoffLevel register value for a coefficient index n (0..8192).
//
// The frozen chip decodes the 15-bit level register as (gpLib::GP
// renderVoice, src/engine/platform/sound/gp/gp.cpp:760-763)
//     coarse = (int8_t)(reg >> 8)        fine = (reg >> 1) & 127
// and the SVF loop uses coarse/128 + fine/8192, so the coefficient is
//     f = coarse/128 + fine/8192 = (64*coarse + fine)/8192
// i.e. the single integer n = 64*coarse + fine decides the cutoff. That is why
// the 32768 register values only express 8256 distinct cutoffs, and why
// (coarse=k, fine=64) and (coarse=k+1, fine=0) are the same setting. coarse is
// an int8_t, so it must stay in 0..127; above n=8191 that forces coarse=127
// with fine>63. Measured in test/gp/probe_cutoffres.cpp.
static unsigned short gpCutoffRegForIndex(int n) {
  if (n<0) n=0;
  if (n>8192) n=8192;
  int coarse=n/64;
  int fine=n%64;
  if (coarse>127) { coarse=127; fine=n-64*127; }
  return (unsigned short)((coarse<<8)|(fine<<1));
}

// The inverse: which coefficient index a register value carries.
static int gpCutoffIndexForReg(unsigned int reg) {
  reg&=0x7fff;
  int coarse=(int)((reg>>8)&0xff);
  int fine=(int)((reg>>1)&127);
  if (coarse>127) coarse=127;
  return 64*coarse+fine;
}

void DivPlatformGP::setCutoffLevel(int ch, unsigned char level) {
  chan[ch].cutIndexHeld=false;
  // 13xx: set the cutoff level directly (00 to FF -> level << 7, the same
  // scale as the instrument's Initial slider). any running sweep and the
  // instrument's cutoff chain stop for the rest of this note. the ramp
  // register is pinned at the instant rate so nothing drifts.
  chan[ch].cutRampManual=false;
  chan[ch].cutRampArmed=false;
  chan[ch].cutTargetLevel=-1;
  chan[ch].cutHold=level;
  chan[ch].cutHoldReg=(unsigned short)((level<<7)&0x7fff);
  writeRam2(ch,GP_R2_CUTOFFLEVEL,(unsigned short)((level<<7)&0x7fff));
  writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((level<<8)|GP_ENV_RATE_INSTANT));
}

// The Cutoff macro: the value IS the coefficient index n (0..8192),
// so the whole fine resolution of the TVF becomes reachable.
//
// This cannot use the instant rate: with rate 0xBA calcTv() rewrites the level
// register to target<<7 on every chip iteration and the fine bits are lost -
// which is exactly why the old 0..255 macro only ever reached 129 distinct
// cutoff frequencies. Rate 0x00 is the HOLD, and it holds a direct poke of the
// register including the fine bits, but only while levelcur <= target<<7. The
// target byte is 8 bits, so 255 is the ceiling and target 255 gives a ceiling
// of 32640. Measured (test/gp/probe_cutoffres.cpp and the ceiling probes):
// 32640 is held by 256 of 256 rate bytes, and NO rate byte holds anything
// above it, so n = 0..8192 (8193 distinct cutoffs) is the real maximum even
// though the register itself expresses 8256.
void DivPlatformGP::setCutoffIndex(int ch, int index) {
  chan[ch].cutRampManual=false;
  chan[ch].cutRampArmed=false;
  chan[ch].cutTargetLevel=-1;
  unsigned short reg=gpCutoffRegForIndex(index);
  chan[ch].cutHoldReg=reg;
  chan[ch].cutHold=(unsigned char)((reg>>7)&255);
  chan[ch].cutIndexHeld=true;
  // target 255 + rate 0x00: hold whatever we poke, with the highest ceiling
  // the 8-bit target byte can give (255<<7 = 32640)
  writeCutoffIndexReg(ch);
}

// Write the pair of registers that makes the fine cutoff coefficient bits
// stick. The rate byte must be 0x00 (HOLD) - at the instant rate 0xBA the
// chip rewrites the level register to target<<7 on every iteration and the
// fine bits are gone - and the target byte 255 gives the highest ceiling the
// 8-bit target can express (255<<7 = 32640). Measured in
// test/gp/probe_cutoffres.cpp: 256 of 256 rate bytes hold 32640, and none
// holds anything above it.
void DivPlatformGP::writeCutoffIndexReg(int ch) {
  writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((255<<8)|0x00));
  writeRam2(ch,GP_R2_CUTOFFLEVEL,chan[ch].cutHoldReg);
}

void DivPlatformGP::setDamping(int ch, unsigned char damp, int tap) {
  // 14xx: bits 6:0 = TVF damping (0 = self-oscillation at the cutoff
  // frequency, 127 = heavy damping) - raw, like the instrument's Damping
  // slider; bit 7 = output tap (0 = lowpass, 1 = highpass). Control
  // bits 14:8 hold the damping, bit 1 the tap (bit 0 stays clear, as in
  // keyOnChip). tap < 0 keeps whatever tap the instrument (or a previous
  // 14xx) selected - that is what the Resonance macro passes, since its
  // 0..127 scale is raw damping only and says nothing about the tap.
  if (tap<0) {
    const gpLib::GP::Regs& r=gp.regs();
    tap=(r.ram2[ch][GP_R2_CTRL]&2)?1:0;
  }
  writeRam2(ch,GP_R2_CTRL,(unsigned short)(((damp&0x7f)<<8)|(tap?2:0)));
}

void DivPlatformGP::setVolRampSpeed(int ch, unsigned char rate) {
  // 17xx: set the volume ramp speed. this drives Vol1 - the instrument's
  // volume envelope (volInit and its stage chain); Vol2 is the tracker
  // volume and stays with the volume column / 0Axy. same rules as 15xx.
  const gpLib::GP::Regs& r=gp.regs();
  chan[ch].volRampRate=rate;
  if (chan[ch].envTargetLevel>=0) {
    int level=r.ram2[ch][GP_R2_VOL1LEVEL]&0x7fff;
    int target=(r.ram2[ch][GP_R2_VOL1]>>8)&255;
    if (abs(level-(target<<7))<=gpSettleBand(rate)) {
      chan[ch].volRampManual=false;
      chan[ch].volRampArmed=false;
      chan[ch].envTargetLevel=-1;
      writeRam2(ch,GP_R2_VOL1,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
    } else {
      chan[ch].volRampManual=true;
      chan[ch].volRampArmed=false;
      chan[ch].envSettleBand=gpSettleBand(rate);
      writeRam2(ch,GP_R2_VOL1,(unsigned short)((target<<8)|rate));
    }
  } else {
    int level=r.ram2[ch][GP_R2_VOL1LEVEL]&0x7fff;
    unsigned char target=(unsigned char)((level>>7)&255);
    chan[ch].volRampManual=false;
    chan[ch].volRampArmed=true;
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
  }
}

void DivPlatformGP::setVolRampTarget(int ch, unsigned char target) {
  // 18xx: set the volume ramp target (Vol1). sweeps while a ramp is
  // running, sets the level directly when idle. same rules as 16xx.
  //
  // volHold is only updated in the branches that actually WRITE the level:
  // it is what stepEnvelopes re-asserts while the chip's key-on iteration
  // is still wiping the level registers, and it must therefore hold the
  // level the ramp STARTS from, not its target - pinning the target there
  // would make every macro-driven volume ramp jump to full on its first
  // frame (measured: the Volume Ramp Speed macro had no audible effect at
  // all until this was fixed, see test/gp/chkmacros.py S7).
  const gpLib::GP::Regs& r=gp.regs();
  if (chan[ch].envTargetLevel>=0 || chan[ch].volRampArmed) {
    int level=r.ram2[ch][GP_R2_VOL1LEVEL]&0x7fff;
    unsigned char rate;
    if (chan[ch].volRampManual || chan[ch].volRampArmed) {
      rate=chan[ch].volRampRate;
    } else {
      // the instrument's own envelope is running: keep its stage rate
      rate=r.ram2[ch][GP_R2_VOL1]&255;
    }
    if (abs(level-(target<<7))<=gpSettleBand(rate)) {
      chan[ch].volRampManual=false;
      chan[ch].volRampArmed=false;
      chan[ch].envTargetLevel=-1;
      chan[ch].volHold=target;
      writeRam2(ch,GP_R2_VOL1LEVEL,(unsigned short)(target<<7));
      writeRam2(ch,GP_R2_VOL1,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
    } else {
      chan[ch].volRampManual=true;
      chan[ch].volRampArmed=false;
      chan[ch].envTargetLevel=target<<7;
      chan[ch].envSettleBand=gpSettleBand(rate);
      writeRam2(ch,GP_R2_VOL1,(unsigned short)((target<<8)|rate));
    }
  } else {
    chan[ch].volRampManual=false;
    chan[ch].volRampArmed=false;
    chan[ch].envTargetLevel=-1;
    chan[ch].volHold=target;
    writeRam2(ch,GP_R2_VOL1LEVEL,(unsigned short)(target<<7));
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
  }
}

// The Cutoff / Resonance macros drive the filter only while the cutoff
// envelope is switched off, and the Volume Ramp Speed / Volume Ramp Target
// macros only while the volume envelope is switched off. With the envelope
// in use it owns those registers and the macros are ignored (that is what
// the "Use envelope" checkbox in the instrument means).
void DivPlatformGP::applyFilterMacros(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  if (!ins->gp.cutEnvEnable) {
    if (chan[ch].std.alg.had) {
      // the Cutoff macro value IS the TVF coefficient index 0..8192.
      // legacy 0..255 values were converted to this index on load
      // (DivInstrument::readInsDataNew), so there is no scale branch here.
      int v=chan[ch].std.alg.val;
      if (v<0) v=0;
      if (v>8192) v=8192;
      setCutoffIndex(ch,v);
    }
    if (chan[ch].std.ex2.had) {
      setDamping(ch,(unsigned char)(chan[ch].std.ex2.val&127),-1);
    }
  }
  if (!ins->gp.volEnvEnable) {
    // speed BEFORE target, on purpose: setVolRampSpeed arms the ramp from
    // idle (the level is pinned at the instant rate, so arming is
    // inaudible) and setVolRampTarget then sweeps to its value at that
    // speed - which is the whole point of having both macros. the other
    // order would make the target jump instantly and the speed would never
    // be heard. with no speed macro present the target still sets the
    // level directly, exactly like 18xx does when idle.
    if (chan[ch].std.ex6.had) {
      setVolRampSpeed(ch,(unsigned char)(chan[ch].std.ex6.val&255));
    }
    if (chan[ch].std.ex7.had) {
      setVolRampTarget(ch,(unsigned char)(chan[ch].std.ex7.val&255));
    }
  }
}

// The DSP effect program: ERAM delay layout + coefficients for the
// reverb/chorus section. Values are validated in test/gp/fxsim.py (an exact
// Python mirror of the effects microprogram) — all internal multiplies are
// c/64 (unity 64) and the reverb feedbacks must satisfy:
//   hi/64 + mix*(lo_d/64)/(1-f0/64)/(1-hi/64) < ~0.85
// so the comb feedback maps to 16..48, the damping pole to 0..24 and the
// effects-envelope mix gain is fixed at 0.5 (target 64).
// The effect program this module asks for, in the engine's precedence
// order: manual register words (chip config) > captured SC-55 preset >
// words computed from the legacy sliders. Split out of writeEffectProgram()
// so onSongLoop() can restore single bytes of it without recomputing the
// precedence rules.
void DivPlatformGP::computeEffectProgram(unsigned short* wa, unsigned short* wb, unsigned short* wc, unsigned short* wl, unsigned int* wl3) {
  for (int i=0; i<12; i++) {
    wa[i]=0; wb[i]=0; wc[i]=0; wl[i]=0;
  }
  for (int i=0; i<3; i++) wl3[i]=0;
  // Manual effect-register mode (chip config): the words below are written
  // to the chip verbatim, taking precedence over presets and sliders. This
  // exposes every coefficient of the effects microprogram directly.
  if (fxManualActive) {
    for (int i=0; i<12; i++) wa[i]=fxWordA[i];
    for (int i=0; i<12; i++) wb[i]=fxWordB[i];
    for (int i=0; i<12; i++) wc[i]=fxWordC[i];
    for (int i=0; i<12; i++) wl[i]=fxWordL[i];
    for (int i=0; i<3; i++) wl3[i]=fxWordLine[i]&0xfffff;
    return;
  }
  // GS effect-type presets captured from real SC-55 ROMs (gp_presets.h).
  // Either both types are set (preset program) or both are Custom (the
  // chip-config sliders below compute the program).
  if (fxReverbType>0 || fxChorusType>0) {
    const GpFxPreset* pre=gpFxPreset(fxReverbType>0?fxReverbType-1:0,fxChorusType>0?fxChorusType-1:0);
    if (pre) {
      // Only words 0..11 exist in the RAM2 address window (0x10..0x1F and
      // 0x30..0x37). "Words" 12..15 alias the chip's config/select registers
      // (0x3C/0x3D/0x3E) - writing them reconfigures the chip (and word 14
      // zeroes config_reg_3c/3d, killing the output), which is why the
      // captured firmware dumps keep them at 0.
      for (int i=0; i<12; i++) wa[i]=pre->fxa[i];
      for (int i=0; i<12; i++) wb[i]=pre->fxb[i];
      for (int i=0; i<12; i++) wc[i]=pre->dac[i];
      for (int i=0; i<12; i++) wl[i]=pre->lfo[i];
      for (int i=0; i<3; i++) wl3[i]=pre->line[i];
      return;
    }
  }
  // Legacy "Custom" mode: compute the program from the chip-config sliders.
  // gpFxComputeWords() keeps the exact original formulas, so modules saved
  // before the register editor sound identical.
  gpFxComputeWords(fxTime,fxDamp,fxReverb,fxChorusRate,fxChorusDepth,fxChorusLevel,wa,wb,wc,wl,wl3);
}

void DivPlatformGP::writeEffectProgram() {
  unsigned short wa[12], wb[12], wc[12], wl[12];
  unsigned int wl3[3];
  computeEffectProgram(wa,wb,wc,wl,wl3);
  for (int i=0; i<12; i++) writeRam2(28,i,wa[i]);
  for (int i=0; i<12; i++) writeRam2(29,i,wb[i]);
  for (int i=0; i<12; i++) writeRam2(30,i,wc[i]);
  for (int i=0; i<12; i++) writeRam2(31,i,wl[i]);
  writeRam1(31,GP_R1_END,wl3[0]);
  writeRam1(31,GP_R1_LOOP,wl3[1]);
  writeRam1(31,GP_R1_CUR,wl3[2]);
  // the chip now holds exactly the module's program: nothing to restore
  memset(dspDirty,0,sizeof(dspDirty));
}

// The song loops back to the first order. DivEngine::reset() is NOT called on
// this path (only playSub() resets the dispatches), so anything the pattern
// wrote through 19xx/1Axx would leak into the next pass and the module would
// sound different every time around. Put the poked bytes back the way the
// module wants them and rewind the register latch.
//
// Only the bytes that were actually written are touched: rewriting the whole
// program here would move the chorus line's CUR register, and jumping the
// running sweep position is audible. (The 11xx/12xx sends are deliberately
// left alone - they behave like the SC-55's CC91/CC93 and survive the loop,
// measured in test/gp/chkdsp.py.)
void DivPlatformGP::onSongLoop() {
  bool any=false;
  for (int i=0; i<105; i++) {
    if (dspDirty[i]) { any=true; break; }
  }
  if (!any) {
    dspRegSel=0;
    return;
  }
  unsigned short wa[12], wb[12], wc[12], wl[12];
  unsigned int wl3[3];
  computeEffectProgram(wa,wb,wc,wl,wl3);
  for (int idx=0; idx<105; idx++) {
    if (!dspDirty[idx]) continue;
    dspDirty[idx]=false;
    if (idx<0x60) {
      const int grp=28+(idx/0x18);
      const int w=(idx%0x18)>>1;
      const int hi=idx&1;
      unsigned short want=0;
      switch (grp) {
        case 28: want=wa[w]; break;
        case 29: want=wb[w]; break;
        case 30: want=wc[w]; break;
        default: want=wl[w]; break;
      }
      const unsigned short cur=gp.regs().ram2[grp][w];
      const unsigned short nv=hi?(unsigned short)((cur&0x00ff)|(want&0xff00))
                                :(unsigned short)((cur&0xff00)|(want&0x00ff));
      writeRam2(grp,w,nv);
    } else {
      const int li=idx-0x60;
      static const int lineSlot[3]={GP_R1_END,GP_R1_LOOP,GP_R1_CUR};
      const int slot=lineSlot[li/3];
      const int byteIdx=li%3;
      const unsigned int want=wl3[li/3]&0xfffff;
      const unsigned int cur=gp.regs().ram1[31][slot]&0xfffff;
      unsigned int nv;
      if (byteIdx==0) {
        nv=(cur&~0x000ffu)|(want&0x000ffu);
      } else if (byteIdx==1) {
        nv=(cur&~0x0ff00u)|(want&0x0ff00u);
      } else {
        nv=(cur&~0xf0000u)|(want&0xf0000u);
      }
      writeRam1(31,slot,nv&0xfffff);
    }
  }
  dspRegSel=0;
}

// One byte of the DSP effect program's register file, addressed by the
// 19xx pattern effect and written by 1Axx. The index enumerates BYTES, not
// words: a pattern effect carries a single byte while the DSP registers are
// 16-bit (Ram2) or 20-bit (Ram1), so writing one takes two commands.
//
//   index  register                contents
//   00..17 Ram2[28] (fxa)          words 0..11, low byte then high byte
//   18..2F Ram2[29] (fxb)          words 0..11
//   30..47 Ram2[30] (dac)          words 0..11
//   48..5F Ram2[31] (lfo)          words 0..11
//   60..62 Ram1[31] chorus line    END  bits 7:0 / 15:8 / 19:16
//   63..65 Ram1[31] chorus line    LOOP bits 7:0 / 15:8 / 19:16
//   66..68 Ram1[31] chorus line    CUR  bits 7:0 / 15:8 / 19:16
//   69..FF reserved                the write does nothing
//
// Even index = bits 7:0 of the word, odd index = bits 15:8 (little-endian,
// like the chip's own bus order).
//
// Only words 0..11 of each group are reachable. "Words" 12..15 alias the
// chip's config/select registers at 0x3C/0x3D/0x3E - writing those
// reconfigures the chip (word 14 zeroes config_reg_3c/3d and kills the
// output), which is why the captured SC-55 presets leave them at 0 and why
// they are deliberately not exposed here.
//
// Three of the reachable words are recomputed by the effects microprogram on
// every iteration, so a write to them is gone again within one chip cycle
// (measured, see test/gp/README.md): fxb words 10/11 (the chorus tap read
// addresses, rewritten by chorusLfo()), lfo words 9/10 (the chorus crossfade
// gains) and dac word 9 (the effects channel's own envelope level).
void DivPlatformGP::writeDspRegByte(int idx, unsigned char val) {
  const gpLib::GP::Regs& r=gp.regs();
  if (idx>=0 && idx<105) dspDirty[idx]=true;
  if (idx<0x60) {
    const int grp=28+(idx/0x18);      // 28..31
    const int w=(idx%0x18)>>1;        // word 0..11
    const int hi=idx&1;               // 0 = low byte, 1 = high byte
    if (w>11) return;
    const unsigned short cur=r.ram2[grp][w];
    const unsigned short nv=hi?(unsigned short)((cur&0x00ff)|((unsigned short)val<<8))
                              :(unsigned short)((cur&0xff00)|val);
    writeRam2(grp,w,nv);
    return;
  }
  // Ram1[31] holds the chorus line's three 20-bit registers. Slots 1 and 3
  // are the running mix sums and stay untouched.
  const int li=idx-0x60;
  if (li>=9) return;                  // 69..FF reserved
  static const int lineSlot[3]={GP_R1_END,GP_R1_LOOP,GP_R1_CUR};
  const int slot=lineSlot[li/3];
  const int byteIdx=li%3;
  const unsigned int cur=r.ram1[31][slot]&0xfffff;
  unsigned int nv;
  if (byteIdx==0) {
    nv=(cur&~0x000ffu)|val;
  } else if (byteIdx==1) {
    nv=(cur&~0x0ff00u)|((unsigned int)val<<8);
  } else {
    nv=(cur&~0xf0000u)|(((unsigned int)val&0x0fu)<<16);
  }
  writeRam1(31,slot,nv&0xfffff);
}

void DivPlatformGP::acquire(short** buf, size_t len) {
  for (int i=0; i<28; i++) {
    oscBuf[i]->begin(len);
  }

  for (size_t h=0; h<len; h++) {
    gpLib::GP::SampleFrame f=gp.renderFrame();
    // multi-stage envelopes advance at chip rate
    stepEnvelopes();

    // oscilloscope: the final voice output (after the filter and both
    // volume stages), scaled like a centred voice in the mixed output;
    // muted channels show a flat line
    const gpLib::GP::Regs& r=gp.regs();
    for (int i=0; i<28; i++) {
      if (isMuted[i]) {
        oscBuf[i]->putSample(h,0);
        continue;
      }
      int v=(int)(r.voiceOut[i]<<12)>>12; // sign-extend 20-bit
      v>>=2; // sample3/4 ~= the voice's share of the output scale (pan 127)
      CLAMP_VAR(v,-32768,32767);
      oscBuf[i]->putSample(h,v);
    }

    int l=f.first>>8;
    int rt=f.second>>8;
    CLAMP_VAR(l,-32768,32767);
    CLAMP_VAR(rt,-32768,32767);
    buf[0][h]=l;
    buf[1][h]=rt;
  }

  for (int i=0; i<28; i++) {
    oscBuf[i]->end(len);
  }
}

void DivPlatformGP::tick(bool sysTick) {
  for (int i=0; i<28; i++) {
    chan[i].std.next();

    if (chan[i].std.vol.had) {
      // multiplicative macro: macroVolMul = full scale (matches the GUI range)
      int mul=chan[i].macroVolMul;
      if (mul<1) mul=1;
      int mv=chan[i].std.vol.val;
      if (mv>mul) mv=mul;
      if (mv<0) mv=0;
      chan[i].outVol=((chan[i].vol&0xff)*mv)/mul;
      writeVol(i);
    }

    if (NEW_ARP_STRAT) {
      chan[i].handleArp();
    } else if (chan[i].std.arp.had && !chan[i].rawFreq) {
      if (!chan[i].inPorta) {
        chan[i].baseFreq=chan[i].calcBaseFreq(parent->calcArp(chan[i].note,chan[i].std.arp.val));
      }
      chan[i].freqChanged=true;
    }

    if (chan[i].std.pitch.had) {
      if (chan[i].std.pitch.mode) {
        chan[i].pitch2+=chan[i].std.pitch.val;
        CLAMP_VAR(chan[i].pitch2,-131071,131071);
      } else {
        chan[i].pitch2=chan[i].std.pitch.val;
      }
      chan[i].freqChanged=true;
    }

    if (chan[i].std.panL.had) {
      // per-ear volume macros are 0..255 (the pan registers are a full byte
      // per ear); legacy Amiga-type instruments use 0..127
      int mul=chan[i].macroPanMul;
      if (mul<1) mul=1;
      int pv=(255*(chan[i].std.panL.val&255))/mul;
      if (pv>255) pv=255;
      if (pv<0) pv=0;
      chan[i].panL=pv;
      writePan(i);
    }
    if (chan[i].std.panR.had) {
      int mul=chan[i].macroPanMul;
      if (mul<1) mul=1;
      int pv=(255*(chan[i].std.panR.val&255))/mul;
      if (pv>255) pv=255;
      if (pv<0) pv=0;
      chan[i].panR=pv;
      writePan(i);
    }

    // effect send macros (Ex4 = Send A/reverb, Ex5 = Send B/chorus),
    // full byte 0..255 like the pan macros
    if (chan[i].std.ex4.had) {
      int sv=chan[i].std.ex4.val&255;
      chan[i].sendA=sv;
      writeSends(i);
    }
    if (chan[i].std.ex5.had) {
      int sv=chan[i].std.ex5.val&255;
      chan[i].sendB=sv;
      writeSends(i);
    }

    // Phase Reset macro: restart the sample phase (play pointer back to the
    // top and the fractional sub-phase to zero) without re-triggering the
    // envelopes - same semantics as the C140 phase reset.
    if (chan[i].std.phaseReset.had) {
      if (chan[i].std.phaseReset.val==1 && chan[i].active) {
        chan[i].audPos=0;
        chan[i].setPos=true;
        writeRam2(i,GP_R2_PHASE,0);
      }
    }
  }

  for (int i=0; i<28; i++) {
    if (chan[i].freqChanged || chan[i].keyOn || chan[i].keyOff) {
      if (chan[i].keyOn) {
        chan[i].freq=chan[i].calcFreq();
        keyOnChip(i);
        chan[i].keyOn=false;
      } else if (chan[i].keyOff) {
        if (chan[i].relNote) {
          releaseChip(i);
        } else {
          keyOffChip(i);
        }
        chan[i].keyOff=false;
        chan[i].relNote=false;
      } else if (chan[i].freqChanged) {
        chan[i].freq=chan[i].calcFreq();
        writePitch(i);
      }
      chan[i].freqChanged=false;
    }
    if (chan[i].setPos) {
      if (chan[i].active) {
        writeRam1(i,GP_R1_CUR,sampleOff[chan[i].sample]+chan[i].audPos);
      }
      chan[i].setPos=false;
    }
    // the filter / volume ramp macros are applied AFTER the key-on handling:
    // keyOnChip writes the instrument's own filter and volume levels, so
    // running them earlier (like the volume/pan/send macros above) would
    // make their first step on a note row a no-op.
    applyFilterMacros(i);
    // 1Bxx/1Cxx cutoff slide: move the cutoff level by the signed
    // per-tick amount. like repeated 13xx, the first step that actually
    // moves stops the cutoff chain/sweep for this note. runs after the
    // key-on handling and the filter macros, so this tick's macro-written
    // level is the base (a slide armed on the note row itself is dropped
    // by the key-on reset, like 15xx/16xx).
    if (sysTick && chan[i].cutSlide!=0 && chan[i].active) {
      const gpLib::GP::Regs& r=gp.regs();
      int level=(r.ram2[i][GP_R2_CUTOFFLEVEL]&0x7fff)>>7;
      int v=level+chan[i].cutSlide;
      if (v<0) v=0;
      if (v>255) v=255;
      if (v!=level) setCutoffLevel(i,(unsigned char)v);
    }
  }
}

int DivPlatformGP::dispatch(DivCommand c) {
  switch (c.cmd) {
    case DIV_CMD_NOTE_ON: {
      DivInstrument* ins=parent->getIns(chan[c.chan].ins,DIV_INS_AMIGA);
      chan[c.chan].macroVolMul=(ins->type==DIV_INS_AMIGA)?64:255;
      chan[c.chan].macroPanMul=(ins->type==DIV_INS_AMIGA)?127:255;
      // sends: the instrument's Send A/B are applied on instrument change
      // (see DIV_CMD_INSTRUMENT). as a compatibility fallback for songs whose
      // first note never wrote an instrument column, they are also applied on
      // the first note-on. once anything has set the sends (instrument change,
      // 11xx/12xx pattern effect or macro), note-on leaves them alone.
      if (!chan[c.chan].sendsSet) {
        chan[c.chan].sendA=ins->gp.sendA;
        chan[c.chan].sendB=ins->gp.sendB;
        chan[c.chan].sendsSet=true;
        writeSends(c.chan);
      }
      if (c.value!=DIV_NOTE_NULL) {
        chan[c.chan].sample=ins->amiga.getSample(c.value);
        chan[c.chan].pitchTable=samplePitchTable.get(chan[c.chan].sample);
        chan[c.chan].sampleNote=c.value;
        c.value=ins->amiga.getFreq(c.value);
        chan[c.chan].sampleNoteDelta=c.value-chan[c.chan].sampleNote;
      }
      if (c.value!=DIV_NOTE_NULL) {
        chan[c.chan].baseFreq=chan[c.chan].calcBaseFreq(c.value);
      }
      if (chan[c.chan].sample<0 || chan[c.chan].sample>=parent->song.sampleLen) {
        chan[c.chan].sample=-1;
      }
      if (c.value!=DIV_NOTE_NULL) {
        chan[c.chan].freqChanged=true;
        chan[c.chan].note=c.value;
      }
      chan[c.chan].active=true;
      chan[c.chan].keyOn=true;
      chan[c.chan].relNote=false;
      chan[c.chan].setPos=false;
      chan[c.chan].macroInit(ins);
      if (!chan[c.chan].std.vol.will) {
        chan[c.chan].outVol=chan[c.chan].vol;
      }
      break;
    }
    case DIV_CMD_NOTE_OFF:
      // OFF - plain key-off. Hard cut, NO release envelope (user's request).
      chan[c.chan].sample=-1;
      chan[c.chan].active=false;
      chan[c.chan].keyOff=true;
      chan[c.chan].relNote=false;
      chan[c.chan].macroInit(NULL);
      break;
    case DIV_CMD_NOTE_OFF_ENV:
      // === - note release. This, and only this, starts the GP release
      // envelope. It used to do nothing at all here - only the tracker macros
      // were released, so a === in the pattern was measured to have NO effect
      // on the sound whatsoever (test/gp/chkrelease.py).
      chan[c.chan].keyOff=true;
      chan[c.chan].relNote=true;
      chan[c.chan].std.release();
      break;
    case DIV_CMD_ENV_RELEASE:
      // macro release (DIV_MACRO_REL, and note-cut type 2 "macro release"):
      // releases the tracker macros only. The user asked for the GP release
      // envelope on === specifically, so this deliberately does NOT start it.
      chan[c.chan].std.release();
      break;
    case DIV_CMD_VOLUME:
      if (chan[c.chan].vol!=c.value) {
        chan[c.chan].vol=c.value;
        if (!chan[c.chan].std.vol.has) {
          chan[c.chan].outVol=c.value;
          writeVol(c.chan);
        }
      }
      break;
    case DIV_CMD_GET_VOLUME:
      return chan[c.chan].vol;
      break;
    case DIV_CMD_INSTRUMENT:
      if (chan[c.chan].ins!=c.value || c.value2==1) {
        chan[c.chan].insChanged=true;
        // an instrument change brings its own Send A/B levels. this used to
        // happen on every note-on instead; note-on no longer resets the
        // sends so that the 11xx/12xx pattern effects persist across notes
        // (like the SC-55's CC91/CC93, the sends are part-level controllers).
        DivInstrument* ins=parent->getIns(c.value,DIV_INS_AMIGA);
        chan[c.chan].sendA=ins->gp.sendA;
        chan[c.chan].sendB=ins->gp.sendB;
        chan[c.chan].sendsSet=true;
        writeSends(c.chan);
      }
      chan[c.chan].ins=c.value;
      break;
    case DIV_CMD_PANNING:
      chan[c.chan].panL=c.value;
      chan[c.chan].panR=c.value2;
      writePan(c.chan);
      break;
    case DIV_CMD_GP_REVERB_SEND:
      // 11xx: set Send A (reverb) level, full byte 0..255 (register = >>1)
      chan[c.chan].sendA=c.value&255;
      chan[c.chan].sendsSet=true;
      writeSends(c.chan);
      break;
    case DIV_CMD_GP_CHORUS_SEND:
      // 12xx: set Send B (chorus) level, full byte 0..255 (register = >>1)
      chan[c.chan].sendB=c.value&255;
      chan[c.chan].sendsSet=true;
      writeSends(c.chan);
      break;
    case DIV_CMD_GP_CUTOFF:
      // 13xx: set the cutoff level directly (see setCutoffLevel, shared with
      // the Cutoff macro)
      setCutoffLevel(c.chan,(unsigned char)(c.value&255));
      break;
    case DIV_CMD_GP_DAMPING: {
      // 14xx: bits 6:0 = raw TVF damping, bit 7 = output tap (see
      // setDamping, shared with the Resonance macro)
      unsigned char v=c.value&255;
      setDamping(c.chan,(unsigned char)(v&0x7f),(v>>7)?1:0);
      break;
    }
    case DIV_CMD_GP_CUTOFF_RAMP_SPEED: {
      // 15xx: set the filter ramp speed. while a ramp is running it is
      // re-timed toward its current target; from idle the sweep is armed
      // (the speed is remembered and the level pinned at the instant rate,
      // so arming is inaudible and the next 16xx starts a real sweep).
      //
      // chip quirk (measured, see test/gp/probe_tv.cpp): with an
      // exponential-family rate byte the ramp's shaped branch can land on
      // sum2_l=0x8000 when the level sits exactly at its target, and the
      // 15-bit mask then collapses the level to zero - silence. so the
      // register is only ever left with an exponential rate while a sweep
      // is actually moving; at rest it is pinned to the instant rate 0xBA
      // (linear branch, the level simply holds).
      unsigned char rate=c.value&255;
      const gpLib::GP::Regs& r=gp.regs();
      chan[c.chan].cutRampRate=rate;
      if (chan[c.chan].cutTargetLevel>=0) {
        int level=r.ram2[c.chan][GP_R2_CUTOFFLEVEL]&0x7fff;
        int target=(r.ram2[c.chan][GP_R2_CUTOFF]>>8)&255;
        if (abs(level-(target<<7))<=gpSettleBand(rate)) {
          // already there: hold instead of re-timing a finished sweep
          chan[c.chan].cutRampManual=false;
          chan[c.chan].cutRampArmed=false;
          chan[c.chan].cutTargetLevel=-1;
          writeRam2(c.chan,GP_R2_CUTOFF,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
        } else {
          chan[c.chan].cutRampManual=true;
          chan[c.chan].cutRampArmed=false;
          chan[c.chan].cutSettleBand=gpSettleBand(rate);
          writeRam2(c.chan,GP_R2_CUTOFF,(unsigned short)((target<<8)|rate));
        }
      } else {
        int level=r.ram2[c.chan][GP_R2_CUTOFFLEVEL]&0x7fff;
        unsigned char target=(unsigned char)((level>>7)&255);
        chan[c.chan].cutRampManual=false;
        chan[c.chan].cutRampArmed=true;
        writeRam2(c.chan,GP_R2_CUTOFF,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
      }
      break;
    }
    case DIV_CMD_GP_CUTOFF_RAMP_TARGET: {
      // 16xx: set the filter ramp target. while a ramp is running (the
      // instrument's envelope, an armed or a manual sweep) the running
      // sweep's target is changed and it continues at its current speed;
      // when idle the cutoff level is set directly.
      unsigned char target=c.value&255;
      const gpLib::GP::Regs& r=gp.regs();
      if (chan[c.chan].cutTargetLevel>=0 || chan[c.chan].cutRampArmed) {
        int level=r.ram2[c.chan][GP_R2_CUTOFFLEVEL]&0x7fff;
        unsigned char rate;
        if (chan[c.chan].cutRampManual || chan[c.chan].cutRampArmed) {
          rate=chan[c.chan].cutRampRate;
        } else {
          // the instrument's own envelope is running: keep its stage rate
          rate=r.ram2[c.chan][GP_R2_CUTOFF]&255;
        }
        if (abs(level-(target<<7))<=gpSettleBand(rate)) {
          // the new target is where we already are: pin and stop
          chan[c.chan].cutRampManual=false;
          chan[c.chan].cutRampArmed=false;
          chan[c.chan].cutTargetLevel=-1;
          writeRam2(c.chan,GP_R2_CUTOFFLEVEL,(unsigned short)(target<<7));
          writeRam2(c.chan,GP_R2_CUTOFF,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
        } else {
          chan[c.chan].cutRampManual=true;
          chan[c.chan].cutRampArmed=false;
          chan[c.chan].cutTargetLevel=target<<7;
          chan[c.chan].cutSettleBand=gpSettleBand(rate);
          writeRam2(c.chan,GP_R2_CUTOFF,(unsigned short)((target<<8)|rate));
        }
      } else {
        chan[c.chan].cutRampManual=false;
        chan[c.chan].cutRampArmed=false;
        chan[c.chan].cutTargetLevel=-1;
        writeRam2(c.chan,GP_R2_CUTOFFLEVEL,(unsigned short)(target<<7));
        writeRam2(c.chan,GP_R2_CUTOFF,(unsigned short)((target<<8)|GP_ENV_RATE_INSTANT));
      }
      break;
    }
    case DIV_CMD_GP_CUTOFF_SLIDE:
      // 1Bxx/1Cxx: filter cutoff slide, xx units per tick (value2 =
      // direction); xx=00 stops the slide. applied in tick(), like
      // repeated 13xx; lasts until the next note (keyOnChip resets)
      chan[c.chan].cutSlide=c.value*c.value2;
      break;
    case DIV_CMD_GP_VOLUME_RAMP_SPEED:
      // 17xx: set the volume ramp speed (see setVolRampSpeed, shared with
      // the Volume Ramp Speed macro)
      setVolRampSpeed(c.chan,(unsigned char)(c.value&255));
      break;
    case DIV_CMD_GP_VOLUME_RAMP_TARGET:
      // 18xx: set the volume ramp target (see setVolRampTarget, shared with
      // the Volume Ramp Target macro)
      setVolRampTarget(c.chan,(unsigned char)(c.value&255));
      break;
    case DIV_CMD_GP_DSP_REG_SEL:
      // 19xx: select the DSP effect program register byte that 1Axx writes.
      // The latch is chip-wide, like a chip manager's address register: the
      // DSP section is shared by all 28 voices, so the channel the effect is
      // written on does not matter.
      dspRegSel=c.value&0xff;
      break;
    case DIV_CMD_GP_DSP_REG_VAL:
      // 1Axx: write the value to the selected register byte. It takes effect
      // on the chip's next iteration (the effects microprogram reads these
      // registers every cycle) and lasts until the song restarts or loops -
      // reset() rewrites the whole effect program from the module's flags.
      writeDspRegByte(dspRegSel,(unsigned char)(c.value&0xff));
      break;
    case DIV_CMD_PITCH:
      chan[c.chan].pitch=c.value;
      chan[c.chan].freqChanged=true;
      break;
    case DIV_CMD_NOTE_PORTA: {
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
      chan[c.chan].baseFreq=chan[c.chan].calcBaseFreq(c.value+chan[c.chan].sampleNoteDelta+((HACKY_LEGATO_MESS)?(chan[c.chan].std.arp.val-12):(0)));
      chan[c.chan].note=c.value;
      chan[c.chan].freqChanged=true;
      break;
    }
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
    case DIV_CMD_GET_VOLMAX:
      return 255;
      break;
    case DIV_CMD_PRE_PORTA:
      if (chan[c.chan].active && c.value2) {
        if (parent->song.compatFlags.resetMacroOnPorta) chan[c.chan].macroInit(parent->getIns(chan[c.chan].ins,DIV_INS_AMIGA));
      }
      if (!chan[c.chan].inPorta && c.value && !parent->song.compatFlags.brokenPortaArp && chan[c.chan].std.arp.will && !NEW_ARP_STRAT) {
        chan[c.chan].baseFreq=chan[c.chan].calcBaseFreq(chan[c.chan].note);
      }
      chan[c.chan].inPorta=c.value;
      break;
    case DIV_CMD_PRE_NOTE:
      break;
    default:
      break;
  }
  return 1;
}

void DivPlatformGP::muteChannel(int ch, bool mute) {
  isMuted[ch]=mute;
  writePan(ch);
  writeSends(ch);
}

void DivPlatformGP::forceIns() {
  for (int i=0; i<28; i++) {
    chan[i].insChanged=true;
    chan[i].freqChanged=true;
    writePan(i);
    writeVol(i);
  }
}

SharedChannel* DivPlatformGP::getChanState(int chan) {
  return &this->chan[chan];
}

DivMacroInt* DivPlatformGP::getChanMacroInt(int ch) {
  return &chan[ch].std;
}

unsigned short DivPlatformGP::getPan(int chan) {
  return (this->chan[chan].panL<<8)|this->chan[chan].panR;
}

DivDispatchOscBuffer* DivPlatformGP::getOscBuffer(int ch) {
  return oscBuf[ch];
}

float DivPlatformGP::getPostAmp() {
  return 1.0f;
}

int DivPlatformGP::getOutputCount() {
  return 2;
}

bool DivPlatformGP::hasSoftPan(int ch) {
  return true;
}

bool DivPlatformGP::keyOffAffectsArp(int ch) {
  return false;
}

bool DivPlatformGP::keyOffAffectsPorta(int ch) {
  return false;
}

bool DivPlatformGP::getLegacyAlwaysSetVolume() {
  return false;
}

unsigned int DivPlatformGP::getMaxFreq(int ch) {
  return 0xffff;
}

int DivPlatformGP::getPortaFloor(int ch) {
  return -60;
}

void DivPlatformGP::notifyInsChange(int ins) {
  for (int i=0; i<28; i++) {
    if (chan[i].ins==ins) {
      chan[i].insChanged=true;
    }
  }
}

void DivPlatformGP::notifyInsDeletion(void* ins) {
  for (int i=0; i<28; i++) {
    chan[i].std.notifyInsDeletion((DivInstrument*)ins);
  }
}

void DivPlatformGP::notifyPitchTable(int sample) {
  samplePitchTable.update<Channel>(chan,28,parent->song.tuning,chipClock,16384.0*GP_CLOCKS_PER_ITER,0xffff,false,parent->song.compatFlags.linearPitch,sample);
}

void DivPlatformGP::poke(unsigned int addr, unsigned short val) {
  // reserved
}

void DivPlatformGP::poke(std::vector<DivRegWrite>& wlist) {
  // reserved
}

const void* DivPlatformGP::getSampleMem(int index) {
  return (index==0)?romImage.data():NULL;
}

size_t DivPlatformGP::getSampleMemCapacity(int index) {
  return (index==0)?0x1000000:0;
}

size_t DivPlatformGP::getSampleMemUsage(int index) {
  return (index==0)?romLen:0;
}

bool DivPlatformGP::isSampleLoaded(int index, int sample) {
  if (index!=0) return false;
  if (sample<0 || sample>=getMaxSamples(index)) return false;
  return sampleLoaded[sample];
}

const DivMemoryComposition* DivPlatformGP::getMemCompo(int index) {
  return (index==0)?&memCompo:NULL;
}

// ---------------------------------------------------------------------------
// Wave ROM placement (FCE-DPCM)
//
// The stored per-sample stream (DivSample dataFCE) is unpacked straight into
// the ROM; samples in any other depth are converted by DivSample::render.
// Reverse-played samples are placed with every delta sign-inverted (see the
// header comment). Samples pack into the 992 KiB data area of bank 0 first,
// then bank 1, and so on up to bank 15.
// ---------------------------------------------------------------------------

void DivPlatformGP::installWaveRom() {
  // The chip's wave-ROM address decoder maps the 24-bit fetch address
  // A=(hiaddr<<20)|off20 onto eight chip selects:
  //   config 0x3d bit5=0: 512KiB selects, select=(A>>19)&7 -> 4MiB reachable
  //   config 0x3d bit5=1:   2MiB selects, select=(A>>21)&7 -> 16MiB reachable
  // Each fitted select wraps within its own size; unfitted selects read 0.
  // Our ROM image is one flat 16MiB buffer in the real Roland 1MiB-bank layout
  // (32KiB scalars + 992KiB deltas per bank), so it must be chopped into the
  // selects the decoder actually reads - installing the whole image as a
  // single select-0 ROM made everything above 0x80000 read as zeros.
  const size_t selSize=romWideBanks?0x200000:0x80000;
  for (unsigned int sel=0; sel<gpLib::GP::BankCount; sel++) {
    std::vector<uint8_t> chunk(selSize,0);
    size_t base=(size_t)sel*selSize;
    if (base<romImage.size()) {
      size_t n=selSize;
      if (base+n>romImage.size()) n=romImage.size()-base;
      memcpy(chunk.data(),romImage.data()+base,n);
    }
    gp.setWaveRom(sel,chunk);
  }
}

void DivPlatformGP::renderSamples(int chipID) {
  romImage.assign(FCE_ROM_SIZE,0);
  romWideBanks=false;
  memset(sampleOff,0,getMaxSamples()*sizeof(unsigned int));
  memset(sampleLoopOff,0,getMaxSamples()*sizeof(unsigned int));
  memset(sampleEndOff,0,getMaxSamples()*sizeof(unsigned int));
  memset(sampleLoaded,0,getMaxSamples()*sizeof(bool));
  memset(sampleIsLoop,0,getMaxSamples()*sizeof(bool));

  memCompo=DivMemoryComposition();
  memCompo.name="Wave ROM";

  // full 16MiB address space: each 1MiB bank opens with a 32KiB
  // delta-scalar table, then the delta streams
  for (int b=0; b<16; b++) {
    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_RESERVED,"Scalars",0,(size_t)b*FCE_BANK_SIZE,(size_t)b*FCE_BANK_SIZE+0x8000));
  }

  size_t memUsed=0;
  unsigned int bank=0;
  size_t bankPos=0;

  for (int i=0; i<parent->song.sampleLen; i++) {
    DivSample* s=parent->song.sample[i];
    if (!s->renderOn[0][chipID]) {
      sampleOff[i]=0;
      continue;
    }

    if (s->samples<1) {
      sampleOff[i]=0;
      sampleLoaded[i]=true;
      continue;
    }

    // ensure an FCE-DPCM stream exists (encoded from PCM for other depths)
    if (s->depth!=DIV_SAMPLE_DEPTH_FCE_DPCM) {
      s->render(1U<<DIV_SAMPLE_DEPTH_FCE_DPCM);
    }
    if (s->dataFCE==NULL || s->lengthFCE<8) {
      logW("GP: no FCE-DPCM data for sample %d, skipping",i);
      sampleOff[i]=0;
      continue;
    }

    unsigned int deltaCount=(unsigned int)s->dataFCE[0]|((unsigned int)s->dataFCE[1]<<8)|((unsigned int)s->dataFCE[2]<<16)|((unsigned int)s->dataFCE[3]<<24);
    if (deltaCount<1 || 4+deltaCount+((deltaCount+15)/16)>s->lengthFCE) {
      logW("GP: bad FCE-DPCM stream for sample %d, skipping",i);
      sampleOff[i]=0;
      continue;
    }
    const signed char* deltas=(const signed char*)(s->dataFCE+4);
    const unsigned char* nibbles=s->dataFCE+4+deltaCount;

    bool looped=s->loop && s->loopStart>=0 && s->loopEnd>s->loopStart && (unsigned int)s->loopEnd<=s->samples;
    bool reverse=(s->loopMode==DIV_SAMPLE_LOOP_BACKWARD);
    bool pingpong=(s->loopMode==DIV_SAMPLE_LOOP_PINGPONG);

    // Placement rule: a sample is placed into a bank only if its WHOLE stream
    // (deltas + guard block) fits that bank's data area [0x8000, 0x100000).
    // The play pointer is 20-bit and the bank is latched per voice at key-on,
    // so a stream crossing a bank boundary would have its upper part fetched
    // from the wrong bank - it is never crammed into a bank that cannot hold
    // it in full. Instead it goes to the next bank, and if no bank can hold
    // it (larger than any bank's data area) it is skipped with a warning.
    //
    // EVERY stream starts on a 16-byte block boundary, and so does the guard
    // block. The chip's per-block exponent nibble lives at ROM byte
    // (blockAddr>>5), low nibble when bit 4 of the block address is clear and
    // high nibble otherwise, so two blocks collide exactly when their addresses
    // are congruent modulo 32 - i.e. when they are NOT on a 16-byte grid.
    // Measured (the reported "accumulating DC" bug): with two samples in one
    // module, sample 0 had 65 deltas and sample 1 started at 0x8041, so sample
    // 1's block 0 and sample 0's block 4 BOTH wrote the low nibble of ROM byte
    // 0x402. The chip then read exponent 6 instead of 5 for sample 0's last
    // block, that block contributed twice as much as intended on every loop
    // pass (+2048 measured), and the loop DC accumulated without bound. On a
    // 16-byte grid the address -> (nibble byte, half) map is injective
    // (verified: 0 collisions over 4096 blocks), so aligned streams can never
    // share a nibble.
    size_t alignedPos=((size_t)bankPos+15)&~(size_t)15;
    size_t total;
    if (looped) {
      total=(size_t)deltaCount;
    } else if (reverse) {
      // guard block sits just before the data (the data starts 16 bytes in)
      total=(size_t)deltaCount+16;
    } else {
      // forward one-shot: the guard block starts at the next block boundary
      // after the data, so its scale-1 exponent cannot land on the last data
      // block's nibble (same collision, within a single sample)
      total=(((size_t)deltaCount+15)&~(size_t)15)+16;
    }
    if (total>FCE_BANK_DATA) {
      // larger than any bank's data area - it can never be placed
      logW("GP: sample %d (%u bytes) does not fit in one wave ROM bank, skipping!",i,(unsigned int)total);
      sampleOff[i]=0;
      continue;
    }
    if (alignedPos+total>FCE_BANK_DATA) {
      bank++;
      alignedPos=0;
    }
    if (bank>=16) {
      logW("out of GP wave ROM for sample %d!",i);
      break;
    }
    // explicit guarantee (never place where there is not enough room)
    if (FCE_DATA_BASE+alignedPos+total>FCE_BANK_SIZE) {
      logW("GP: sample %d does not fit in wave ROM bank %u, skipping!",i,bank);
      sampleOff[i]=0;
      continue;
    }
    bankPos=alignedPos;
    // Narrow (512KiB select) mode can only address FCE banks 0..3 (4MiB).
    // Anything beyond that needs the chip's 2MiB-select mode, where all 16
    // banks are reachable.
    if (bank>=4) romWideBanks=true;

    unsigned int bankBase=bank*FCE_BANK_SIZE;
    unsigned int dataAddr=(unsigned int)(FCE_DATA_BASE+bankPos);   // 16-aligned
    unsigned int streamAddr=dataAddr+(reverse&&!looped?16:0);      // 16-aligned
    // where the one-shot guard block (zero deltas, scale-1 exponent) lives:
    // reverse keeps it just before the data; forward puts it at the next
    // block boundary after the data.
    unsigned int guardAddr=(!looped && !reverse)?(((streamAddr+deltaCount)+15)&~15u):dataAddr;

    // deltas; reverse playback walks the address backwards and adds, so the
    // stream is stored sign-inverted to retrace the waveform
    for (unsigned int j=0; j<deltaCount; j++) {
      int d=(int)deltas[j];
      romImage[bankBase+streamAddr+j]=(unsigned char)((reverse?-d:d)&0xff);
    }
    // exponent nibbles: block b's nibble lives at byte (blockAddr>>5) of the
    // same bank, high nibble when bit 4 of the block address is set
    unsigned int blocks=(deltaCount+15)/16;
    for (unsigned int b=0; b<blocks; b++) {
      unsigned int blockAddr=streamAddr+(b<<4);
      unsigned int nibAddr=blockAddr>>5;
      if (nibAddr>=FCE_EXP_BASE && nibAddr<FCE_DATA_BASE) {
        if (blockAddr&0x10) {
          romImage[bankBase+nibAddr]=(romImage[bankBase+nibAddr]&0x0f)|((nibbles[b]&15)<<4);
        } else {
          romImage[bankBase+nibAddr]=(romImage[bankBase+nibAddr]&0xf0)|(nibbles[b]&15);
        }
      }
    }
    // guard block: zero deltas with a scale-1 exponent (15). Its nibble is
    // written at guardAddr, which is block-aligned, so it can never overwrite
    // a data block's exponent.
    if (!looped) {
      unsigned int gAddr=guardAddr;
      unsigned int gNib=gAddr>>5;
      if (gNib>=FCE_EXP_BASE && gNib<FCE_DATA_BASE) {
        if (gAddr&0x10) {
          romImage[bankBase+gNib]=(romImage[bankBase+gNib]&0x0f)|(15<<4);
        } else {
          romImage[bankBase+gNib]=(romImage[bankBase+gNib]&0xf0)|15;
        }
      }
    }

    // addresses (20-bit, within the bank window; the bank is carried in
    // AddrControl bits 11:8)
    unsigned int absBase=bankBase+streamAddr;
    if (looped) {
      // The chip plays from AddrCurrent up to AddrEnd and then jumps to
      // AddrLoop, so a looped sample's loop always runs to AddrEnd: the first
      // pass is 0..loopEnd-1 and the loop is [loopStart, loopEnd) - exactly the
      // loop points the user set. AddrEnd must therefore be the loop's last
      // position and not the end of the stream, which may be longer (a loop
      // that ends before the sample's last sample keeps all of its data, the
      // chip simply never plays the tail).
      //
      // Streams are told apart by their delta count, the only thing a stored
      // stream carries (the sample's own length `s->samples` is the reference):
      //   deltaCount == samples              -> plain layout, one delta per
      //                                         sample, nothing inserted. This
      //                                         is also what EVERY stream written
      //                                         before this change looks like,
      //                                         including the old seam layout
      //                                         (the old encoder set the sample
      //                                         count from the delta count, so
      //                                         there too deltaCount == samples)
      //   deltaCount == samples+1..samples+5 -> a lead delta in front of the
      //                                         sample (FCE_LAYOUT_LEAD); it is
      //                                         never played, so playback starts
      //                                         one position into the stream
      //   the seam layout has deltaCount == samples+1 as well, but its first
      //   delta IS played - it sits at the sample's loopStart. The two are told
      //   apart by the sample's own fceLayout, which is remembered on the
      //   sample; for streams from older builds that field is plain and the
      //   delta count equals `samples`, so the plain reading is the right one.
      unsigned int lead=0;
      if (s->fceLayout==1 && deltaCount>(unsigned int)s->samples &&
          deltaCount-(unsigned int)s->samples<=5) {
        lead=1;
      }
      unsigned int ls=(unsigned int)s->loopStart;
      unsigned int le=(unsigned int)s->loopEnd;
      unsigned int seam=0;
      if (s->fceLayout==2) {
        seam=1;
        // the seam sample occupies the loop's first slot, so the loop proper
        // starts one position later and the stream ends one position later too
        ls=ls+1;
        le=le+1;
      } else if (deltaCount==(unsigned int)s->loopEnd+1 && lead==0 &&
                 deltaCount!=(unsigned int)s->samples) {
        // legacy seam layout written by 14a9868..this change, where the sample
        // count was grown to match the delta count (kept for old modules)
        seam=1;
        ls=ls+1;
        le=deltaCount;
      }
      ls+=lead;
      le+=lead;
      if (!reverse) {
        sampleOff[i]=absBase+lead;
        sampleEndOff[i]=absBase+le-1;
        sampleLoopOff[i]=absBase+ls;
      } else {
        // reverse playback walks the address DOWN, so it starts at the top of
        // the loop and restarts there after reaching the loop's low end
        sampleOff[i]=absBase+le-1;
        sampleEndOff[i]=absBase+ls;
        sampleLoopOff[i]=absBase+le-1;
      }
      (void)seam;
    } else {
      // park inside the guard block (zero deltas, scale 1) so a finished
      // one-shot voice contributes nothing - not even a DC step
      unsigned int park=bankBase+guardAddr;
      sampleOff[i]=reverse?(absBase+deltaCount-1):absBase;
      sampleEndOff[i]=park;
      sampleLoopOff[i]=park;
    }
    sampleIsLoop[i]=looped;
    sampleLoaded[i]=true;
    (void)pingpong;

    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_SAMPLE,"Sample",i,(size_t)(bankBase+dataAddr),(size_t)(bankBase+dataAddr+total)));
    memUsed+=total;
    bankPos+=total;
  }

  romLen=memUsed;
  memCompo.used=memUsed+16*0x8000;
  memCompo.capacity=0x1000000;

  // install the ROM in the chip as real chip selects, and set the bank
  // geometry to match (see installWaveRom)
  gp.write8(0x3d,27|(romWideBanks?0x20:0));
  installWaveRom();
}

void DivPlatformGP::setFlags(const DivConfig& flags) {
  gpLib::GpConfig cfg;
  switch (flags.getInt("clockSel",0)) {
    case 1: // SC-55mkI (first-gen silicon)
      cfg.chipClockHz=20000000;   // is for some reason clocked at 20mhz instead of 24
      cfg.saturatingFilter=true;  // interestingly CPUs of mk1 and mk2 were clocked at half the rate of the sound chip
      break;
    default: // SC-55mkII
      cfg.chipClockHz=24000000;
      cfg.saturatingFilter=false;
      break;
  }
  chipClock=cfg.chipClockHz;
  CHECK_CUSTOM_CLOCK;
  cfg.chipClockHz=chipClock;

  gp=gpLib::GP(cfg);
  gp.write8(0x3c,0xc0); // noise shaping + 2x oversampling
  gp.write8(0x3d,27|(romWideBanks?0x20:0)); // 28 voice slots; bit5 = 2MiB wave-ROM selects
  installWaveRom();

  fxTime=flags.getInt("fxTime",180);
  fxDamp=flags.getInt("fxDamp",64);
  fxReverb=flags.getInt("fxReverb",180);
  fxChorusRate=flags.getInt("fxChorusRate",400);
  fxChorusDepth=flags.getInt("fxChorusDepth",128);
  fxChorusLevel=flags.getInt("fxChorusLevel",160);
  fxReverbType=flags.getInt("fxReverbType",0);
  fxChorusType=flags.getInt("fxChorusType",0);
  fxManual=flags.getInt("fxManual",0);
  fxManualActive=false;
  gpFxComputeWords(fxTime,fxDamp,fxReverb,fxChorusRate,fxChorusDepth,fxChorusLevel,fxWordA,fxWordB,fxWordC,fxWordL,fxWordLine);
  if (fxManual) {
    std::vector<int> wa=flags.getIntList("fxWordsA",{});
    std::vector<int> wb=flags.getIntList("fxWordsB",{});
    std::vector<int> wc=flags.getIntList("fxWordsC",{});
    std::vector<int> wl=flags.getIntList("fxWordsL",{});
    std::vector<int> wn=flags.getIntList("fxWordsLine",{});
    if (wa.size()==12 && wb.size()==12 && wc.size()==12 && wl.size()==12 && wn.size()==3) {
      for (int i=0; i<12; i++) {
        fxWordA[i]=(unsigned short)CLAMP(wa[i],0,0xffff);
        fxWordB[i]=(unsigned short)CLAMP(wb[i],0,0xffff);
        fxWordC[i]=(unsigned short)CLAMP(wc[i],0,0xffff);
        fxWordL[i]=(unsigned short)CLAMP(wl[i],0,0xffff);
      }
      for (int i=0; i<3; i++) fxWordLine[i]=(unsigned int)CLAMP(wn[i],0,0xfffff);
      fxManualActive=true;
    }
  }
  writeEffectProgram();

  rate=(int)(gp.dacRate()+0.5);

  for (int i=0; i<28; i++) {
    oscBuf[i]->setRate(rate);
  }

  notifyPitchTable();
}

int DivPlatformGP::init(DivEngine* p, int channels, int sugRate, const DivConfig& flags) {
  parent=p;
  samplePitchTable.init(parent);
  dumpWrites=false;
  skipRegisterWrites=false;

  for (int i=0; i<28; i++) {
    isMuted[i]=false;
    oscBuf[i]=new DivDispatchOscBuffer;
  }
  romImage.assign(FCE_ROM_SIZE,0);
  romLen=0;
  romWideBanks=false;
  setFlags(flags);
  reset();

  return 28;
}

void DivPlatformGP::reset() {
  gp.reset();
  gp.write8(0x3c,0xc0);
  gp.write8(0x3d,27|(romWideBanks?0x20:0));
  installWaveRom();
  writeEffectProgram();

  // the 19xx register latch starts at the first fxa byte; the effect program
  // itself was just rewritten from the module's flags, so anything a previous
  // pass of the song wrote through 1Axx is gone (same runtime-only rule as
  // the 11xx/12xx sends)
  dspRegSel=0;

  voiceMask=0;

  for (int i=0; i<28; i++) {
    chan[i]=DivPlatformGP::Channel(parent->song.compatFlags.linearPitch);
    chan[i].pitchTable=samplePitchTable.get(-1);
    chan[i].std.setEngine(parent);
    regPan[i]=0;
    regVol2[i]=0;
    regCtrl[i]=0;
  }

  forceIns();
}

void DivPlatformGP::quit() {
  for (int i=0; i<28; i++) {
    delete oscBuf[i];
  }
}

DivPlatformGP::DivPlatformGP() {
  sampleOff=new unsigned int[32768];
  sampleLoopOff=new unsigned int[32768];
  sampleEndOff=new unsigned int[32768];
  sampleLoaded=new bool[32768];
  sampleIsLoop=new bool[32768];
  voiceMask=0;
  romLen=0;
}

DivPlatformGP::~DivPlatformGP() {
  delete[] sampleOff;
  delete[] sampleLoopOff;
  delete[] sampleEndOff;
  delete[] sampleLoaded;
  delete[] sampleIsLoop;
  samplePitchTable.destroy<Channel>(chan,28);
}
