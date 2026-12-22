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
 * FCE-DPCM v0 - the wave ROM layout the chip expects (bank 0, 512 KiB):
 *
 *   [0x00000, 0x00400)  reserved
 *   [0x00400, 0x08000)  block exponent table
 *   [0x08000, 0x80000)  DPCM delta streams
 *
 * Sample data is 8-bit signed DPCM deltas. Every 16 consecutive deltas form
 * a block which shares one 4-bit exponent nibble; the nibble for the block
 * starting at ROM address A lives in byte (A >> 5) of the same ROM
 * (low nibble if bit 4 of A is clear, high nibble otherwise) - that fetch
 * pattern is hardwired into the chip's address decoder, which is what forces
 * the table/data split above.
 *
 * Delta scale for exponent n:
 *   n = 0..10 -> 2^(n+1)
 *   n = 15    -> 1
 * The decoded accumulator value is the running sum of (delta * scale).
 *
 * Address registers (all start addresses are ROM byte addresses):
 *   AddrCurrent = start + pos
 *   AddrEnd    = last byte played (inclusive)
 *   AddrLoop   = loop restart address; when the pointer hits AddrEnd it
 *                jumps to AddrLoop exactly. For one-shot samples AddrLoop is
 *                set to AddrEnd so the voice parks on a zero delta.
 * Loop regions must accumulate to exactly 0 over [loopStart, loopEnd) or the
 * accumulator drifts on every pass; the encoder enforces this.
 */

#include "gp.h"
#include "../engine.h"
#include "../../ta-log.h"
#include <string.h>
#include <math.h>

// FCE-DPCM layout
#define FCE_ROM_SIZE 0x80000
#define FCE_EXP_BASE 0x400
#define FCE_DATA_BASE 0x8000
#define FCE_DATA_SIZE (FCE_ROM_SIZE-FCE_DATA_BASE)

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

void DivPlatformGP::keyOnChip(int ch) {
  const Channel& c=chan[ch];
  if (c.sample<0 || c.sample>=parent->song.sampleLen || !sampleLoaded[c.sample]) {
    keyOffChip(ch);
    return;
  }

  unsigned int start=sampleOff[c.sample];
  unsigned int end=sampleEndOff[c.sample];
  unsigned int loop=sampleLoopOff[c.sample];

  writeRam1(ch,GP_R1_END,end);
  writeRam1(ch,GP_R1_LOOP,loop);
  if (c.setPos) {
    writeRam1(ch,GP_R1_CUR,start+c.audPos);
  } else {
    writeRam1(ch,GP_R1_CUR,start);
  }
  // pitch source = own channel, bank 0
  writeRam2(ch,GP_R2_ADDRCTL,(unsigned short)(ch&31));
  writeRam2(ch,GP_R2_PHASE,0);
  writeRam2(ch,GP_R2_SENDS,0);
  // Control: bits14:8 = TVF damping (77 -> q=1.2, critically damped),
  // bit1 = 1 -> v3 tap (wide-open passthrough-ish highpass; the lowpass tap
  // with its coefficient g would cut everything above ~100Hz at g=1/64)
  writeRam2(ch,GP_R2_CTRL,(77<<8)|2);

  // TV envelopes from the instrument (DivInstrumentGP).
  // Vol1 carries the volume envelope (multi-stage), Vol2 the tracker volume.
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  chan[ch].envPos=0;
  chan[ch].relPos=0;
  chan[ch].cutPos=0;
  chan[ch].inRelease=false;
  writeRam2(ch,GP_R2_VOL1LEVEL,(unsigned short)(ins->gp.volInit<<7));
  writeRam2(ch,GP_R2_CUTOFFLEVEL,(unsigned short)(ins->gp.cutInit<<7));
  if (!ins->gp.vol.point.empty()) {
    const DivInstrumentGPPoint& p=ins->gp.vol.point[0];
    chan[ch].envTargetLevel=p.level<<7;
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((p.level<<8)|p.rate));
  } else {
    chan[ch].envTargetLevel=-1;
  }
  if (!ins->gp.cut.point.empty()) {
    const DivInstrumentGPPoint& p=ins->gp.cut.point[0];
    chan[ch].cutTargetLevel=p.level<<7;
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

void DivPlatformGP::keyOffChip(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  if (ins->gp.relEnable && !ins->gp.rel.point.empty()) {
    // release: run the release stage chain; keep the voice keyed on so the
    // DPCM keeps advancing under the fade
    chan[ch].inRelease=true;
    chan[ch].relPos=0;
    const DivInstrumentGPPoint& p=ins->gp.rel.point[0];
    chan[ch].envTargetLevel=p.level<<7;
    writeRam2(ch,GP_R2_VOL1,(unsigned short)((p.level<<8)|p.rate));
    return;
  }
  voiceMask&=~(1<<ch);
  commitVoiceMask();
}

// advance the volume (or release) stage chain once its current target is hit
void DivPlatformGP::advanceVolChain(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  DivInstrumentGPEnvelope& env=chan[ch].inRelease?ins->gp.rel:ins->gp.vol;
  unsigned char& pos=chan[ch].inRelease?chan[ch].relPos:chan[ch].envPos;
  if (env.point.empty()) {
    chan[ch].envTargetLevel=-1;
    return;
  }
  if (pos+1<env.point.size()) {
    pos++;
  } else if (env.loopEnd!=255 && env.loopEnd<env.point.size() && env.loopStart<=env.loopEnd && env.loopStart<env.point.size()) {
    pos=env.loopStart;
  } else {
    // chain finished: hold at the last target
    chan[ch].envTargetLevel=-1;
    return;
  }
  const DivInstrumentGPPoint& p=env.point[pos];
  chan[ch].envTargetLevel=p.level<<7;
  writeRam2(ch,GP_R2_VOL1,(unsigned short)((p.level<<8)|p.rate));
}

// advance the filter stage chain
void DivPlatformGP::advanceCutChain(int ch) {
  DivInstrument* ins=parent->getIns(chan[ch].ins,DIV_INS_GP);
  DivInstrumentGPEnvelope& env=ins->gp.cut;
  if (env.point.empty()) {
    chan[ch].cutTargetLevel=-1;
    return;
  }
  if (chan[ch].cutPos+1<env.point.size()) {
    chan[ch].cutPos++;
  } else if (env.loopEnd!=255 && env.loopEnd<env.point.size() && env.loopStart<=env.loopEnd && env.loopStart<env.point.size()) {
    chan[ch].cutPos=env.loopStart;
  } else {
    chan[ch].cutTargetLevel=-1;
    return;
  }
  const DivInstrumentGPPoint& p=env.point[chan[ch].cutPos];
  chan[ch].cutTargetLevel=p.level<<7;
  writeRam2(ch,GP_R2_CUTOFF,(unsigned short)((p.level<<8)|p.rate));
}

// per-output-frame envelope sequencer: the TV levels move at chip rate, so
// stage completion is detected here (once per rendered frame) rather than at
// the 60Hz tracker tick rate
void DivPlatformGP::stepEnvelopes() {
  const gpLib::GP::Regs& r=gp.regs();
  for (int i=0; i<28; i++) {
    if (chan[i].envTargetLevel>=0) {
      int level=r.ram2[i][GP_R2_VOL1LEVEL]&0x7fff;
      if (abs(level-chan[i].envTargetLevel)<=1) advanceVolChain(i);
    }
    if (chan[i].cutTargetLevel>=0) {
      int level=r.ram2[i][GP_R2_CUTOFFLEVEL]&0x7fff;
      if (abs(level-chan[i].cutTargetLevel)<=1) advanceCutChain(i);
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

void DivPlatformGP::acquire(short** buf, size_t len) {
  for (int i=0; i<28; i++) {
    oscBuf[i]->begin(len);
  }

  for (size_t h=0; h<len; h++) {
    gpLib::GP::SampleFrame f=gp.renderFrame();
    // multi-stage envelopes advance at chip rate
    stepEnvelopes();

    // pre-envelope voice signal for the oscilloscopes
    const gpLib::GP::Regs& r=gp.regs();
    for (int i=0; i<28; i++) {
      int v=(int)(r.ram1[i][5]<<12)>>12; // sign-extend 20-bit
      v<<=2;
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
      // pan macros are 0..127 (per-side gain); the pan registers are 0..255
      int pv=(255*(chan[i].std.panL.val&255))/127;
      if (pv>255) pv=255;
      if (pv<0) pv=0;
      chan[i].panL=pv;
      writePan(i);
    }
    if (chan[i].std.panR.had) {
      int pv=(255*(chan[i].std.panR.val&255))/127;
      if (pv>255) pv=255;
      if (pv<0) pv=0;
      chan[i].panR=pv;
      writePan(i);
    }
  }

  for (int i=0; i<28; i++) {
    if (chan[i].freqChanged || chan[i].keyOn || chan[i].keyOff) {
      if (chan[i].keyOn) {
        chan[i].freq=chan[i].calcFreq();
        keyOnChip(i);
        chan[i].keyOn=false;
      } else if (chan[i].keyOff) {
        keyOffChip(i);
        chan[i].keyOff=false;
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
  }
}

int DivPlatformGP::dispatch(DivCommand c) {
  switch (c.cmd) {
    case DIV_CMD_NOTE_ON: {
      DivInstrument* ins=parent->getIns(chan[c.chan].ins,DIV_INS_AMIGA);
      chan[c.chan].macroVolMul=(ins->type==DIV_INS_AMIGA)?64:255;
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
      chan[c.chan].setPos=false;
      chan[c.chan].macroInit(ins);
      if (!chan[c.chan].std.vol.will) {
        chan[c.chan].outVol=chan[c.chan].vol;
      }
      break;
    }
    case DIV_CMD_NOTE_OFF:
      chan[c.chan].sample=-1;
      chan[c.chan].active=false;
      chan[c.chan].keyOff=true;
      chan[c.chan].macroInit(NULL);
      break;
    case DIV_CMD_NOTE_OFF_ENV:
    case DIV_CMD_ENV_RELEASE:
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
      }
      chan[c.chan].ins=c.value;
      break;
    case DIV_CMD_PANNING:
      chan[c.chan].panL=c.value;
      chan[c.chan].panR=c.value2;
      writePan(c.chan);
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
  return (index==0)?FCE_DATA_SIZE:0;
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
// FCE-DPCM encoder
// ---------------------------------------------------------------------------

// quantized scale candidates: 1, 2, 4 ... 2048 (exponent nibbles 15, 0..10)
static inline int fceScaleToNibble(int scale) {
  if (scale<=1) return 15;
  int n=0;
  while (scale>2 && n<10) {
    scale>>=1;
    n++;
  }
  return n;
}

static inline int fceNibbleToScale(int nib) {
  return (nib==15)?1:(2<<(nib&15));
}

// encode `count` source samples (16-bit) into DPCM deltas.
// `targets` = desired accumulator values (one per stored position).
// Looped streams use CIRCULAR deltas: the wrap step (targets[loopStart] -
// targets[count-1]) lives at position loopStart, so the ideal loop sum is
// exactly zero. Quantization is error-feedback (bounded tracking error) with
// per-16-sample-block scales; the loop sum of the encoded stream is then
// closed exactly using a fine-granularity block (scale 1) inside the loop.
static void fceEncode(const int* targets, unsigned int count, bool looped,
                      unsigned int loopStart,
                      std::vector<unsigned char>& deltas,
                      std::vector<unsigned char>& nibbles) {
  if (count==0) {
    deltas.clear();
    nibbles.clear();
    return;
  }
  unsigned int blocks=(count+15)>>4;
  deltas.assign(count,0);
  nibbles.assign(blocks,0);

  // 1. ideal deltas
  std::vector<int> ideal(count,0);
  if (looped && loopStart<count) {
    ideal[0]=targets[0]; // key-on start (accum 0 -> targets[0])
    for (unsigned int i=1; i<count; i++) ideal[i]=targets[i]-targets[i-1];
    // wrap step: plays at loopStart on every loop iteration
    ideal[loopStart]=targets[loopStart]-targets[count-1];
    if (loopStart==0) ideal[0]=targets[0]-targets[count-1];
  } else {
    ideal[0]=targets[0];
    for (unsigned int i=1; i<count; i++) ideal[i]=targets[i]-targets[i-1];
  }

  // 2. per-block scales from ideal delta magnitudes
  std::vector<int> scale(blocks,1);
  std::vector<int> blockMax(blocks,0);
  for (unsigned int b=0; b<blocks; b++) {
    unsigned int base=b*16;
    unsigned int n=MIN(16u,count-base);
    int m=1;
    for (unsigned int k=0; k<n; k++) {
      int d=ideal[base+k];
      if (d<0) d=-d;
      if (d>m) m=d;
    }
    blockMax[b]=m;
    int s=1;
    while (s<2048 && m>127*s) s<<=1;
    scale[b]=s;
  }

  // 3. looped: guarantee one scale-1 block fully inside the loop region so
  // the loop sum can be closed with unit granularity (its deltas are usually
  // tiny anyway - quiet/flat regions quantize losslessly at scale 1).
  unsigned int closureBase=0;
  bool haveClosure=false;
  if (looped && loopStart<count) {
    int best=-1;
    unsigned int lb=(loopStart+15)/16;      // first block fully inside loop
    unsigned int le=(count-1)/16;           // last block (always inside)
    for (unsigned int b=lb; b<=le; b++) {
      if (best<0 || blockMax[b]<blockMax[best]) best=(int)b;
    }
    if (best<0) {
      // tiny loop: fall back to the (partial) loopStart block
      best=(int)(loopStart/16);
    }
    scale[best]=1;
    closureBase=(unsigned int)best*16;
    haveClosure=true;
    // re-check: scale-1 may clamp large deltas in that block; that only
    // distorts the quietest block of the loop - acceptable.
  }

  // 4. error-feedback quantization
  {
    int e=0;
    for (unsigned int i=0; i<count; i++) {
      unsigned int b=i>>4;
      if (looped && i==loopStart && loopStart>0) e=0; // fresh state at loop entry
      int s=scale[b];
      int x=ideal[i]+e;
      int q;
      if (x>=0) q=(x+s/2)/s;
      else q=-((-x+s/2)/s);
      if (q>127) q=127;
      if (q<-127) q=-127;
      deltas[i]=(unsigned char)(q&0xff);
      e=x-q*s;
    }
  }

  // 5. close the loop sum exactly via the scale-1 closure block
  if (looped && haveClosure && count>loopStart) {
    long sum=0;
    for (unsigned int i=loopStart; i<count; i++) {
      sum+=(long)scale[i>>4]*(signed char)deltas[i];
    }
    unsigned int cbase=closureBase;
    if (cbase<loopStart) cbase=loopStart; // partial-block fallback
    for (unsigned int i=cbase; i<count && i<cbase+16 && sum!=0; i++) {
      if (i<loopStart) continue;
      signed char q=(signed char)deltas[i];
      long step=scale[i>>4]; // = 1 on the closure block
      if (sum>0 && q>-127) { q--; sum-=step; }
      else if (sum<0 && q<127) { q++; sum+=step; }
      deltas[i]=(unsigned char)(q&0xff);
    }
  }

  // 6. nibble table
  for (unsigned int b=0; b<blocks; b++) {
    nibbles[b]=(unsigned char)fceScaleToNibble(scale[b]);
  }
}

void DivPlatformGP::renderSamples(int chipID) {
  romImage.assign(FCE_ROM_SIZE,0);
  memset(sampleOff,0,getMaxSamples()*sizeof(unsigned int));
  memset(sampleLoopOff,0,getMaxSamples()*sizeof(unsigned int));
  memset(sampleEndOff,0,getMaxSamples()*sizeof(unsigned int));
  memset(sampleLoaded,0,getMaxSamples()*sizeof(bool));
  memset(sampleIsLoop,0,getMaxSamples()*sizeof(bool));

  memCompo=DivMemoryComposition();
  memCompo.name="Wave ROM";

  size_t memPos=0;
  std::vector<int> targets;

  for (int i=0; i<parent->song.sampleLen; i++) {
    DivSample* s=parent->song.sample[i];
    if (!s->renderOn[0][chipID]) {
      sampleOff[i]=0;
      continue;
    }

    unsigned int count=s->samples;
    if (count<1) {
      sampleOff[i]=0;
      continue;
    }

    // accumulator targets: full scale -> +/-131072 (20-bit datapath, half
    // scale so two volume stages x2 each reach +/-2^19 = DAC full scale)
    targets.resize(count);
    if (s->depth==DIV_SAMPLE_DEPTH_16BIT) {
      const short* src=(const short*)s->getCurBuf();
      for (unsigned int j=0; j<count; j++) {
        targets[j]=((int)src[j])*4;
      }
    } else if (s->depth==DIV_SAMPLE_DEPTH_8BIT) {
      const signed char* src=(const signed char*)s->getCurBuf();
      for (unsigned int j=0; j<count; j++) {
        targets[j]=((int)src[j])<<10;
      }
    } else {
      logW("GP: unsupported sample depth %d for sample %d, skipping",(int)s->depth,i);
      sampleOff[i]=0;
      continue;
    }

    bool looped=s->loop && s->loopStart>=0 && s->loopEnd>s->loopStart && (unsigned int)s->loopEnd<=count;
    unsigned int loopStart=looped?(unsigned int)s->loopStart:0;

    // looped: the stored stream is [0,loopEnd) - positions past loopEnd never
    // play (AddrEnd = loopEnd-1). one-shot: pad to 16 then add a 16-position
    // zero-delta guard block to park on (AddrEnd = AddrLoop = last guard pos).
    unsigned int encCount;
    if (looped) {
      encCount=(unsigned int)s->loopEnd;
    } else {
      encCount=(count+15)&~15u;
      encCount+=16;
    }

    if (memPos+encCount>FCE_DATA_SIZE) {
      logW("out of GP wave ROM for sample %d!",i);
      break;
    }

    std::vector<unsigned char> deltas, nibbles;
    std::vector<int> targetsPadded(targets);
    // tail padding holds the final level (zero deltas)
    targetsPadded.resize(encCount,count>0?targets[count-1]:0);
    fceEncode(targetsPadded.data(),encCount,looped,loopStart,deltas,nibbles);

    unsigned int addr=FCE_DATA_BASE+memPos;
    for (unsigned int j=0; j<encCount; j++) {
      romImage[addr+j]=deltas[j];
    }
    // exponent nibbles: byte (A>>5), nibble (A>>4)&1
    for (unsigned int b=0; b<nibbles.size(); b++) {
      unsigned int blockAddr=addr+(b<<4);
      unsigned int nibAddr=blockAddr>>5;
      if (nibAddr>=FCE_EXP_BASE && nibAddr<FCE_DATA_BASE) {
        if (blockAddr&0x10) {
          romImage[nibAddr]=(romImage[nibAddr]&0x0f)|((nibbles[b]&15)<<4);
        } else {
          romImage[nibAddr]=(romImage[nibAddr]&0xf0)|(nibbles[b]&15);
        }
      }
    }

    sampleOff[i]=addr;
    sampleEndOff[i]=addr+encCount-1;
    sampleLoopOff[i]=looped?(addr+loopStart):sampleEndOff[i];
    sampleIsLoop[i]=looped;
    sampleLoaded[i]=true;

    memCompo.entries.push_back(DivMemoryEntry(DIV_MEMORY_SAMPLE,"Sample",i,memPos,memPos+encCount));
    memPos+=encCount;
  }

  romLen=memPos;
  memCompo.used=memPos;
  memCompo.capacity=FCE_DATA_SIZE;

  // install the ROM in the chip
  gp.setWaveRom(0,romImage);
}

void DivPlatformGP::setFlags(const DivConfig& flags) {
  gpLib::GpConfig cfg;
  switch (flags.getInt("clockSel",0)) {
    case 1: // SC-55mkI (first-gen silicon)
      cfg.chipClockHz=24000000;
      cfg.saturatingFilter=true;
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
  gp.write8(0x3d,27);   // 28 voice slots, 512KiB banks
  gp.setWaveRom(0,romImage);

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
  setFlags(flags);
  reset();

  return 28;
}

void DivPlatformGP::reset() {
  gp.reset();
  gp.write8(0x3c,0xc0);
  gp.write8(0x3d,27);
  gp.setWaveRom(0,romImage);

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
