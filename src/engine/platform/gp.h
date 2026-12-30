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

#ifndef _GP_PLATFORM_H
#define _GP_PLATFORM_H

#include "../dispatch.h"
#include "sound/gp/gp.h"

class DivPlatformGP: public DivDispatch {
  protected:
    struct Channel: public SharedChannel {
      int sample;
      unsigned int audPos;
      int panL, panR;
      // DSP effect sends (0..255, unity 128): bus A = reverb, bus B = chorus
      int sendA, sendB;
      // whether the send levels have been initialized. the instrument's Send
      // A/B are applied on instrument change and (for compatibility) on the
      // first note-on; once a pattern effect (11xx/12xx) or a macro has set
      // them, note-on no longer resets them.
      bool sendsSet;
      // TV ramp state driven by the 13xx-18xx pattern effects (and the
      // 1Bxx/1Cxx cutoff slide): the pattern can take over the
      // cutoff/volume sweep within a note. key-on resets all of it and
      // re-applies the instrument's filter and envelopes, so the effects
      // last until the next note.
      bool cutRampManual; // the pattern owns the cutoff ramp (chain stopped)
      bool cutRampArmed; // 15xx armed a ramp from idle: the next 16xx sweeps
      bool volRampManual; // same pair for the volume (Vol1) ramp
      bool volRampArmed;
      bool setPos;
      int macroVolMul;
      // pan macros run at 0..255 (the pan registers are a full byte per ear);
      // legacy Amiga-type instruments use 0..127
      int macroPanMul;
      bool oneShot;
      // multi-stage TV envelope sequencer state
      unsigned char envPos, relPos, cutPos;
      int envTargetLevel, cutTargetLevel; // current stage target (<<7); -1 = chain done
      int envSettleBand, cutSettleBand; // how close the ramp can get (level units)
      bool inRelease;
      // set by DIV_CMD_NOTE_OFF_ENV (===, note release) so tick() runs the
      // release chain. OFF (plain key-off) leaves this false and hard-cuts.
      bool relNote;
      // set at key-on: the chip's key-on iteration runs inactive and zeroes
      // the TV volume levels / clobbers the cutoff level (gpLib renderVoice /
      // voicePass), so the instrument's initial levels are re-asserted once
      // that iteration has passed (see stepEnvelopes)
      bool envInitPending;
      // pattern-driven (13xx-18xx) ramp state: the sweep rate the last
      // 15xx/17xx armed with, kept here because the chip register is pinned
      // to the instant rate whenever a ramp is at rest (see gp.cpp)
      unsigned char cutRampRate, volRampRate;
      int cutSlide;         // 1Bxx/1Cxx signed per-tick cutoff delta, 0 = stopped
      // the TV levels to hold while the corresponding envelope is disabled
      // (the "Use envelope" checkbox off): seeded from the instrument's init
      // level at key-on and then driven by the Cutoff / Volume Ramp Target
      // macros. stepEnvelopes re-asserts these after the chip's key-on
      // iteration zeroes the level registers.
      // the TV levels to hold while the corresponding envelope is disabled.
      // cutHoldReg is the RAW TvCutoffLevel register value (0..32640) so the
      // fine coefficient bits survive; volHold stays a 0..255 level byte
      unsigned short cutHoldReg;
      unsigned char cutHold, volHold;
      // true while the widened Cutoff macro owns the cutoff registers: the
      // fine coefficient bits only survive at rate 0x00 (HOLD, target 255),
      // so nothing else may write the ramp register while this is set
      bool cutIndexHeld;
    // ramp tracking for the anti-glitch pin: the level seen on the previous
    // stepEnvelopes() call, so the ramp's own step size is known and the pin
    // can land one chip iteration BEFORE the level crosses its target
    int envPrevLevel, cutPrevLevel;
      Channel(bool linear=true):
        SharedChannel(127,linear),
        sample(-1),
        audPos(0),
        panL(128),
        panR(128),
        sendA(0),
        sendB(0),
        sendsSet(false),
        cutRampManual(false),
        cutRampArmed(false),
        volRampManual(false),
        volRampArmed(false),
        setPos(false),
        macroVolMul(255),
        macroPanMul(255),
        oneShot(false),
        envPos(0),
        relPos(0),
        cutPos(0),
        envTargetLevel(-1),
        cutTargetLevel(-1),
        envSettleBand(1),
        cutSettleBand(1),
        inRelease(false),
        envInitPending(false), cutRampRate(0), volRampRate(0), cutSlide(0),
        cutHoldReg(0), cutHold(0), volHold(0), cutIndexHeld(false) {}
    };
    Channel chan[28];
    DivDispatchOscBuffer* oscBuf[28];
    bool isMuted[28];
    DivPitchTableManager samplePitchTable;

    // the chip
    gpLib::GP gp;

    // FCE-DPCM wave ROM image (bank 0)
    std::vector<unsigned char> romImage;
    unsigned int* sampleOff;
    unsigned int* sampleLoopOff;
    unsigned int* sampleEndOff;
    bool* sampleLoaded;
    bool* sampleIsLoop;
    size_t romLen;
    // wave-ROM chip-select geometry: false = 512KiB selects (SC-55, 4MiB
    // reachable), true = 2MiB selects (16MiB reachable); matches config 0x3d bit5
    bool romWideBanks;
    DivMemoryComposition memCompo;

    // voice enable mask (registers 0x00-0x03)
    unsigned int voiceMask;
    // shadow of per-channel registers we care about
    unsigned short regPan[28];
    unsigned short regVol2[28];
    unsigned char regCtrl[28];

    friend void putDispatchChip(void*,int);
    friend void putDispatchChan(void*,int,int);

    // host-bus helpers
    void selectChannel(int ch);
    void writeRam1(int ch, int slot, unsigned int val);
    void writeRam2(int ch, int slot, unsigned short val);
    void commitVoiceMask();
    void keyOnChip(int ch);
    void keyOffChip(int ch);
    void resetRampState(int ch);
    void cutChip(int ch);      // OFF: cut the channel dead immediately
    void releaseChip(int ch);  // ===: run the instrument's release chain
    void writePitch(int ch);
    void writeVol(int ch);
    void writePan(int ch);
    void writeSends(int ch);
    // the filter / volume ramp controls shared by the 13xx-18xx pattern
    // effects and the Cutoff, Resonance, Volume Ramp Speed and Volume Ramp
    // Target macros, so both paths behave identically
    void setCutoffLevel(int ch, unsigned char level);    // 13xx pattern effect
    void setCutoffIndex(int ch, int index);
  void writeCutoffIndexReg(int ch);              // full Cutoff macro (0..8192)
    void setDamping(int ch, unsigned char damp, int tap); // 14xx / Resonance macro
    void setVolRampSpeed(int ch, unsigned char rate);    // 17xx / Volume Ramp Speed macro
    void setVolRampTarget(int ch, unsigned char target); // 18xx / Volume Ramp Target macro
    void applyFilterMacros(int ch);
    // global effect program (reverb/chorus) written from chip flags
    void writeEffectProgram();
    int fxTime, fxDamp, fxReverb, fxChorusRate, fxChorusDepth, fxChorusLevel;
    int fxReverbType, fxChorusType; // GS effect macros: 0=Custom (sliders), 1..8 = preset (SC-55 lists)
    // manual effect-register mode: when fxManual is set the words below go
    // to the chip verbatim (they take precedence over presets and sliders)
    bool fxManual;       // flag value (also set when the word lists are missing)
    bool fxManualActive; // word lists were present and parsed -> words below are live
    unsigned short fxWordA[12], fxWordB[12], fxWordC[12], fxWordL[12];
    unsigned int fxWordLine[3];
    // 19xx/1Axx pattern effects: the DSP effect program's registers can be
    // written from the pattern. dspRegSel is the register byte selected by
    // the last 19xx (chip-wide, like a chip manager's address latch) and
    // writeDspRegByte() pokes one byte of the register file below.
    int dspRegSel;
    void writeDspRegByte(int idx, unsigned char val);
    // which register bytes the pattern has poked through 1Axx since the
    // program was last written from the module's flags; onSongLoop() puts
    // exactly those back (see gp.cpp)
    bool dspDirty[105];
    void computeEffectProgram(unsigned short* wa, unsigned short* wb, unsigned short* wc, unsigned short* wl, unsigned int* wl3);
    void advanceVolChain(int ch);
    void advanceCutChain(int ch);
    // pin a settled ramp to the linear instant rate (see gp.cpp: this is what
    // keeps the chip's exponential TV branch from glitching on its target)
    void pinVolRamp(int ch);
    void pinCutRamp(int ch);
    void stepEnvelopes();

  public:
    void acquire(short** buf, size_t len);
    int dispatch(DivCommand c);
    SharedChannel* getChanState(int chan);
    DivMacroInt* getChanMacroInt(int ch);
    unsigned short getPan(int chan);
    DivDispatchOscBuffer* getOscBuffer(int chan);
    void reset();
    void onSongLoop();
    void forceIns();
    void tick(bool sysTick=true);
    void muteChannel(int ch, bool mute);
    float getPostAmp();
    int getOutputCount();
    bool hasSoftPan(int ch);
    bool keyOffAffectsArp(int ch);
    bool keyOffAffectsPorta(int ch);
    bool getLegacyAlwaysSetVolume();
    void notifyInsChange(int ins);
    void notifyInsDeletion(void* ins);
    void notifyPitchTable(int sample=-1);
    unsigned int getMaxFreq(int ch);
    int getPortaFloor(int ch);
    void poke(unsigned int addr, unsigned short val);
    void poke(std::vector<DivRegWrite>& wlist);
    const void* getSampleMem(int index = 0);
    size_t getSampleMemCapacity(int index = 0);
    size_t getSampleMemUsage(int index = 0);
    bool isSampleLoaded(int index, int sample);
    const DivMemoryComposition* getMemCompo(int index);
    void renderSamples(int chipID);
    // chop romImage into the chip selects the wave-ROM address decoder reads
    void installWaveRom();
    void setFlags(const DivConfig& flags);
    int init(DivEngine* parent, int channels, int sugRate, const DivConfig& flags);
    void quit();
    DivPlatformGP();
    ~DivPlatformGP();
};

#endif
