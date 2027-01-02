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
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#ifndef _LP_PLATFORM_H
#define _LP_PLATFORM_H

#include "../dispatch.h"
#include "sound/lp/lp.h"

// Roland LP (Fujitsu MB87419 + MB87420) PCM playback platform.
//
// The chip (gearmulator core in sound/lp/, GPL-3.0) is a 32-voice DPCM
// sample engine at a 32 kHz sample rate: one rendered chip sample is
// one output sample. Each Furnace channel here is one LP voice. Samples
// are DPCM-encoded into a 4 MiB ROM image (16 banks of 256 KiB) at song
// load; a sample that does not fit simply is not loaded and its voice
// points at a reserved silent byte (silence, never a fallback sound).
//
// Each voice has the chip's single volume envelope (rate + target byte,
// exponential level curve). The instrument's stage chain (DivInstrumentLP)
// is sequenced by the chip's completion IRQ queue (snap stages, which
// never queue, are caught by an equality poll): a stage completes when
// the volume reaches the stage target (rate 0xff snaps, rate 0 holds).
// OFF cuts the voice dead; === runs the release chain (same rule as the
// GP/LA32 platforms).
class DivPlatformLP: public DivDispatch {
  protected:
    struct Channel: public SharedChannel {
      int macroVolMul;
      int sample;         // resolved song sample, -1 = none
      bool voiceOn;       // voice enabled in the chip, sequencer owns it
                          // (SharedChannel::active is the note state)
      bool inRelease;
      bool relNote;
      int volPos, relPos; // envelope chain positions
      int curLevel;       // unscaled level byte of the running stage, -1
      int curRate;        // rate byte of the running stage, -1 = none yet
      int curTargetByte;  // programmed target byte (volume-scaled)
      int32_t curTarget26; // envelopeLevel(curTargetByte), arrival test
      bool stageActive;   // a stage with rate != 0 is in flight
      int lastOutVol;     // outVol at the last stage programming
      // envelope effects/macros (2Exx/2Fxx + Ex1/Ex2), LA32-style
      int effRate;        // Ex1 macro rate override, -1 = chain rates
      bool levelByMacro;  // Ex2 macro owns the envelope level
      int macroLevel;     // current Ex2 macro value
      int fxRate;         // 2Exx armed rate, -1 = none
      int fxRateNote;     // 2Exx rate captured for the current note, -1
      bool fxRatePending; // 2Exx seen in the current row batch
      bool rampFirstDone; // first chain stage of the note programmed
      bool manualRamp;    // a 2Fxx manual ramp owns the envelope
      Channel(bool linear=true):
        SharedChannel(127,linear),
        macroVolMul(255),
        sample(-1),
        voiceOn(false),
        inRelease(false),
        relNote(false),
        volPos(0),
        relPos(0),
        curLevel(-1),
        curRate(-1),
        curTargetByte(0),
        curTarget26(0),
        stageActive(false),
        lastOutVol(-1),
        effRate(-1),
        levelByMacro(false),
        macroLevel(0),
        fxRate(-1),
        fxRateNote(-1),
        fxRatePending(false),
        rampFirstDone(false),
        manualRamp(false) {}
    };
    Channel chan[32];
    DivDispatchOscBuffer* oscBuf[32];
    bool isMuted[32];
    DivPitchTable pitchTable;

    lpLib::LP* lp;

    // PCM ROM (1 MiB) built from the song's samples in the chip's DPCM
    // format; the core holds a reference to this vector.
    std::vector<uint8_t> pcmRom;
    DivMemoryComposition memCompo;
    std::vector<int> sampleBank;     // 0..15
    std::vector<int> samplePlayMode; // 0=forward, 1=reverse bit, 2=alternate bit
    std::vector<int> sampleStart;    // bank-relative byte position
    std::vector<int> sampleLoopWord; // word7 (loopAddress >> 2)
    std::vector<int> sampleEndWord;  // word6 (endAddress >> 2)
    std::vector<char> sampleLoaded;
    size_t romUsed;

    // shadow of the byte-wide chip register file (register pool viewer);
    // offsets 0x00..0x1f of the most recently selected voice window,
    // plus the four enable-mask bytes at 0x11/0x13/0x15/0x17.
    unsigned char regPool[0x20];
    uint8_t enableMask[4];
    int regSelected;

    friend void putDispatchChip(void*,int);
    friend void putDispatchChan(void*,int,int);

    void selectVoice(int v);
    // one 16-bit parameter word: the chip commits on the low-byte write,
    // so the high byte goes first (see sound/lp/lp.cpp write())
    void writeParamWord(int v, int word, uint16_t val);
    void setVoiceEnabled(int v, bool en);
    // map a chain level (0..255) onto the chip envelope target byte for
    // the channel volume: the level curve is baked in, the volume is
    // applied as a scaling of the 26-bit target (inverse level lookup)
    static int levelToByte(int level, int outVol);
    void programEnv(int ch, int rawLevel, int rate);
    void programStage(int ch);
    void holdStage(int ch);
    void advanceStage(int ch);
    void stepEnvelopes();
    void rescaleStage(int ch);
    void keyOnChip(int ch);
    void cutChip(int ch);
    void releaseChip(int ch);
    void writeStep(int ch);
    // (re)program bank/address/volume words 0,1,4,5,6,7 for the channel's
    // currently resolved sample (key-on and live instrument change)
    void writeSampleRegs(int ch, bool keepVolume);
    // resolve the song sample for the channel from the instrument and
    // the pattern note (sample map aware)
    void refreshSample(int ch);
    // resolve the effective envelope rate/level overrides from the
    // Ex1/Ex2 macros (key-on and instrument change)
    void refreshFx(int ch);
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
    DivPlatformLP();
    ~DivPlatformLP();
};

#endif
