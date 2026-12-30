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

#ifndef _LA32_PLATFORM_H
#define _LA32_PLATFORM_H

#include "../dispatch.h"
#include "../waveSynth.h"
#include "sound/la32/la32.h"

// Roland LA32 (Fujitsu MB87136A) partial synthesizer platform.
//
// One Furnace channel is one LA32 partial slot (32 channels). v1 implements
// SYNTH partials only (square/sawtooth); PCM partials with a wave ROM built
// from the song's samples are a later step (the core already supports them).
//
// Each partial has two chip envelope ramps, driven here by stage chains:
//   ramp A (register file 0) offsets the synth cutoff,
//   ramp B (register file 2) is the amplitude envelope.
// Stage completion is polled from the chip ramp counters every rendered
// frame (the ramps step at the 32 kHz chip frame rate). OFF cuts the
// partial dead (pitch octave F = inactive, which also zeroes the ramp
// counters and resets the phase on the next frame); === runs the
// instrument's release chain on ramp B - the same rule as the GP platform.
class DivPlatformLA32: public DivDispatch {
  protected:
    struct Channel: public SharedChannel {
      int macroVolMul;
      int macroPanMul;
      int panL, panR;
      // effective partial state, resolved at key-on (and on instrument
      // change / Type macro) from the instrument + macros
      int type;           // 0 square, 1 sawtooth, 2 PCM sample
      int sample;         // selected song sample for PCM, -1 = none
      int chipPan;        // 0..7 chip pan position
      int effCutoff, effPulseWidth, effResonance, effResDecay;
      int effOutputPair;
      bool effRing;
      // pattern-effect (20xx-29xx) persistent per-channel overrides;
      // -1/0-off = unset, re-applied over the instrument+macro values
      // at key-on (refreshInsParams) and cleared on instrument change
      int fxType;         // 20xx mode: 0 square, 1 sawtooth, 2 sample, 3 wavetable
      int fxPulseWidth;   // 21xx
      int fxCutoff;       // 26xx
      int fxPwSlide;      // 2Axx/2Bxx pulse width slide per tick, signed
      int fxCutoffSlide;  // 2Cxx/2Dxx cutoff slide per tick, signed
      DivWaveSynth ws;    // wavetable synth (type 3 partials only)
      int wave;           // current wavetable index, -1 = none selected yet
      bool wavePageDirty; // ws output changed: rewrite the reserved page
      int fxResonance;    // 27xx bits 0-4
      int fxResDecay;     // 27xx bits 5-7
      int fxOutputPair;   // 28xx
      int fxRing;         // 29xx
      int fxRampRate[2];  // 22xx/24xx manual ramp rate, -1 = none
      int fxRampRateNote[2]; // rate captured for the current note: overrides
                              // every chain stage after the first until the
                              // note ends, -1 = instrument stage rates
      bool fxRampRatePending[2]; // 22xx/24xx seen in the current row batch;
                              // captured by an imminent key-on (same-row note)
      bool rampFirstDone[2]; // first chain stage of the current note programmed
      bool manualRamp[2]; // ramp is owned by a 22xx/23xx (24xx/25xx) manual ramp
      bool rampAByMacro;  // ramp A level is owned by the Ex5 macro
      int effRampARate;   // Ex8 override of the ramp A rate, -1 = chain rates
      int effRampBRate;   // Ex9 override of the ramp B rate, -1 = chain rates
      unsigned char rampAPos, rampBPos, relPos;
      int rampATarget, rampBTarget; // byte level being ramped to, -1 = idle
      int rampADir, rampBDir;       // +1 up, -1 down (valid while target >= 0)
      bool rampAZero, rampBZero;    // rate-0 stage programmed: advance next frame
      int rampBStageLevel;          // unscaled level of the current ramp B stage
      int rampBStageRate;           // rate of the current ramp B stage, -1 = none yet
      bool rampBProgrammed;
      int lastOutVol;               // outVol at the last ramp B programming
      bool inRelease;
      bool relNote;
      // set at key-on: the partial is kept inactive (octave F) for the first
      // rendered frame so the chip zeroes the ramp counters and the phase,
      // then stepEnvelopes() programs the real pitch. This is also how the
      // MT-32 firmware retriggers a partial.
      bool pendingPitch;
      bool activePitch;
      unsigned short regR4;   // shadow of register file 4 (for pan rewrites)
      unsigned short regPitch;
      Channel(bool linear=true):
        SharedChannel(127,linear),
        macroVolMul(255),
        macroPanMul(255),
        panL(128),
        panR(128),
        type(0),
        sample(-1),
        chipPan(4),
        effCutoff(255),
        effPulseWidth(0),
        effResonance(0),
        effResDecay(0),
        effOutputPair(0),
        effRing(false),
        fxType(-1),
        fxPulseWidth(-1),
        fxCutoff(-1),
        fxPwSlide(0),
        fxCutoffSlide(0),
        wave(-1),
        wavePageDirty(false),
        fxResonance(-1),
        fxResDecay(-1),
        fxOutputPair(-1),
        fxRing(-1),
        fxRampRate{-1,-1},
        fxRampRateNote{-1,-1},
        fxRampRatePending{false,false},
        rampFirstDone{false,false},
        manualRamp{false,false},
        rampAByMacro(false),
        effRampARate(-1),
        effRampBRate(-1),
        rampAPos(0),
        rampBPos(0),
        relPos(0),
        rampATarget(-1),
        rampBTarget(-1),
        rampADir(1),
        rampBDir(1),
        rampAZero(false),
        rampBZero(false),
        rampBStageLevel(0),
        rampBStageRate(-1),
        rampBProgrammed(false),
        lastOutVol(-1),
        inRelease(false),
        relNote(false),
        pendingPitch(false),
        activePitch(false),
        regR4(0),
        regPitch(0xf000) {}
    };
    Channel chan[32];
    DivDispatchOscBuffer* oscBuf[32];
    bool isMuted[32];
    DivPitchTable pitchTable;

    la32Lib::LA32 la32;

    // PCM wave ROM (1 MiB) built from the song's samples, encoded in
    // the chip's 14-bit log format; per-sample placement into pages.
    std::vector<uint8_t> pcmRom;

    // shadow of every byte written to the chip (register pool viewer);
    // covers the voice register files (0x000-0x13f), the group block
    // (0x140-) and the control block (0x1c0-0x1c3)
    unsigned char regPool[0x200];
  DivMemoryComposition memCompo;
    std::vector<int> samplePage;
    std::vector<int> sampleWindowLog2;
    std::vector<char> sampleLoop;
    std::vector<char> sampleLoaded;
    size_t romUsed;

    friend void putDispatchChip(void*,int);
    friend void putDispatchChan(void*,int,int);

    void writeWord(int ch, int file, unsigned short word);
    int rampLevel(int ch, int which);
    // program one ramp register (which: 0 = A, 1 = B). ramp B targets are
    // scaled by the channel volume (outVol); the chip has no separate
    // volume stage, and the group modulation amplitude word is shared
    // between 8 partials, so the envelope levels carry the tracker volume.
    void programRamp(int ch, int which, int level, int rate);
    void programStage(int ch, int which);
    void advanceChain(int ch, int which);
    // a ramp stage finished: manual (23xx/25xx) ramps hold their level,
    // chain ramps advance
    void completeRamp(int ch, int which);
    void holdRamp(int ch, int which);
    void stepEnvelopes();
    void keyOnChip(int ch);
    void cutChip(int ch);
    void releaseChip(int ch);
    void writePitch(int ch);
    void writePan(int ch);
    void writePartialRegs(int ch);
    void writeWavePage(int ch);
    // resolve effective type/sample/synth params from the instrument and
    // the current macro values (key-on and instrument change)
    void refreshInsParams(int ch);
    bool sampleUsable(int s);
    // live partial-type switch (Type macro): park/resume ramp A and
    // reprogram registers + pitch without retriggering envelopes
    void applyTypeSwitch(int ch);
    void writeRampAMacro(int ch);
    static int chipPanFromPanLR(int panL, int panR);

  public:
    void acquire(short** buf, size_t len);
    int dispatch(DivCommand c);
    SharedChannel* getChanState(int chan);
    DivMacroInt* getChanMacroInt(int ch);
    unsigned short getPan(int chan);
    void getPaired(int ch, std::vector<DivChannelPair>& ret);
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
    void regWrite(uint32_t addr, uint8_t val);
    void poke(unsigned int addr, unsigned short val);
    void poke(std::vector<DivRegWrite>& wlist);
    unsigned char* getRegisterPool();
    int getRegisterPoolSize();
    const void* getSampleMem(int index = 0);
    size_t getSampleMemCapacity(int index = 0);
    size_t getSampleMemUsage(int index = 0);
    bool isSampleLoaded(int index, int sample);
    const DivMemoryComposition* getMemCompo(int index);
    void renderSamples(int chipID);
    void setFlags(const DivConfig& flags);
    int init(DivEngine* parent, int channels, int sugRate, const DivConfig& flags);
    void quit();
    DivPlatformLA32();
    ~DivPlatformLA32();
};

#endif
