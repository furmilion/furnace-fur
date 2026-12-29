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

#ifndef _XP_PLATFORM_H
#define _XP_PLATFORM_H

#include "../dispatch.h"
#include "sound/xp/xp.h"

// Roland XP PCM playback platform.
//
// The chip (gearmulator core in sound/xp/, GPL-3.0) is the 64-voice
// wave engine of the SC-88/XV/JV-x080 family: per voice it has a
// pitch register, a TVF (filter) envelope and an amp envelope, all
// serviced by hardware ramp units, plus a register-programmable
// effects DSP. One rendered chip frame is one output sample at
// 44100 Hz; each Furnace channel is one XP voice.
//
// Samples are packed into a 128 MiB wave ROM: in the chip's LDPCM
// byte format (the LP DPCM law) by default, or in the native
// FCE-DPCM format (signed mantissa bytes plus per-16-cell exponent
// nibbles in ROM-strided slots) for samples stored as FCE-DPCM
// (depth 17). A sample that does not fit simply is
// not loaded and its voice points at a silent zero region (silence,
// never a fallback sound).
//
// The instrument's stage chain (DivInstrumentXP) drives the chip amp
// ramp registers (destination + rate): a stage completes when the
// amp current reaches its target, polled once per rendered sample
// (the same sequencer shape as the LP platform). Rate 0xff snaps,
// rate 0 holds. The pitch register is written directly per note
// (held ramp); the TVF filter is parked open. The effects DSP runs
// a two-word passthrough program (ioCtrl=1 emits the mixer words on
// serial bus A), so the audible path is voices -> mixer -> bus.
//
// OFF cuts the voice dead (release mask); === runs the release
// chain, then parks the voice (same rule as GP/LA32/LP).
class DivPlatformXP: public DivDispatch {
  protected:
    struct Channel: public SharedChannel {
      int macroVolMul;
      int sample;         // resolved song sample, -1 = none
      bool voiceOn;       // voice launched in the chip, sequencer owns it
                          // (SharedChannel::active is the note state)
      bool inRelease;
      bool relNote;
      bool oneShot;       // current sample has no loop
      bool gated;         // channel muted (output gate, see programEnv)
      int volPos, relPos; // envelope chain positions
      int curLevel;       // unscaled level byte of the running stage, -1
      int curRate;        // rate byte of the running stage, -1 = none yet
      int curTargetAmp;   // programmed amp target (18-bit), arrival test
      int rampDir;        // +1/-1/0 ramp direction of the running stage
      bool stageActive;   // a stage with rate != 0 is in flight
      int lastOutVol;     // outVol at the last stage programming
      int noteAge;        // rendered samples since key-on
      int endCell;        // end cell of the currently sounding sample
      Channel(bool linear=true):
        SharedChannel(127,linear),
        macroVolMul(255),
        sample(-1),
        voiceOn(false),
        inRelease(false),
        relNote(false),
        oneShot(false),
        gated(false),
        volPos(0),
        relPos(0),
        curLevel(-1),
        curRate(-1),
        curTargetAmp(0),
        rampDir(0),
        stageActive(false),
        lastOutVol(-1),
        noteAge(0),
        endCell(0) {}
    };
    Channel chan[64];
    DivDispatchOscBuffer* oscBuf[64];
    bool isMuted[64];
    DivPitchTable pitchTable;

    xpLib::XP* xp;

    // PCM wave ROM (128 MiB) built from the song's samples in the
    // chip's LDPCM/FCE byte formats; the core holds a pointer to it.
    std::vector<uint8_t> pcmRom;
    DivMemoryComposition memCompo;
    std::vector<int> sampleStart;    // byte position in the ROM
    std::vector<int> sampleLoopCell; // loop start cell (byte)
    std::vector<int> sampleEndCell;  // last played cell (byte)
    std::vector<int> sampleRomBank;  // global 1 MiB bank: CS = bank>>4, in-CS bank = bank&15
    std::vector<char> sampleLoaded;
    std::vector<char> sampleLooped;
    std::vector<char> sampleFormat;  // 0 = LDPCM, 1 = native FCE-DPCM
    std::vector<char> samplePlayMode; // 0 = forward, 1 = reverse bit, 2 = alternate-loop bit
    size_t romUsed;

    // release-mask shadow (4 words of 16 voices at 0x3900)
    uint16_t relMask[4];

    // shadow of host-register writes for the register pool viewer
    std::vector<unsigned char> regPool;

    friend void putDispatchChip(void*,int);
    friend void putDispatchChan(void*,int,int);

    // load the DSP passthrough program + dspControl (after XP reset)
    void initChipStatics();
    // release-mask write for one voice (launch=true also commits)
    void releaseMaskWrite(int ch, bool launch);
    void parkVoice(int ch);
    // linear level byte -> chip amp target (volume-scaled)
    static int ampForLevel(int level, int outVol);
    void programEnv(int ch, int rawLevel, int rate);
    void programStage(int ch);
    void holdStage(int ch);
    void advanceStage(int ch);
    void stepEnvelopes();
    void rescaleStage(int ch);
    void keyOnChip(int ch);
    void cutChip(int ch);
    void releaseChip(int ch);
    // write the pitch current/destination registers from chan.freq
    void writePitch(int ch);
    // (re)program sample address/format words for the channel's
    // currently resolved sample (key-on and live instrument change)
    void writeSampleRegs(int ch, bool keepVolume);
    // resolve the song sample for the channel from the instrument and
    // the pattern note (sample map aware)
    void refreshSample(int ch);
    bool sampleUsable(int s);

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
    DivPlatformXP();
    ~DivPlatformXP();
};

#endif
