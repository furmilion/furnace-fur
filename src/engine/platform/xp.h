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
// The instrument's stage chains (DivInstrumentXP) drive the chip
// ramp registers (destination + control word): a stage completes
// when the ramp current reaches its target, polled once per rendered
// sample (the same sequencer shape as the LP platform). Rate 0xff
// snaps, rate 0 holds; stages pick the ramp curve (exponential /
// linear / amp trunk). The amp chain uses the fast amp ramp; the
// pitch / TVF-F / TVF-Q chains (empty by default) use the slow-
// counter ramp families. With no pitch chain the pitch register is
// written directly per note (held ramp); with no TVF chains the
// filter stays parked open. The effects DSP runs a two-word
// passthrough program (ioCtrl=1 emits the mixer words on serial bus
// A), so the audible path is voices -> mixer -> bus.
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
      int curCurve;       // curve of the running amp stage (0 log, 1 linear, 2 trunk)
      int curTargetAmp;   // programmed amp target (18-bit), arrival test
      int rampDir;        // +1/-1/0 ramp direction of the running stage
      bool stageActive;   // a stage with rate != 0 is in flight
      int lastOutVol;     // outVol at the last stage programming
      int noteAge;        // rendered samples since key-on
      int endCell;        // end cell of the currently sounding sample
      int pitchPos;       // pitch chain position
      int pitchBase;      // packed base pitch (from writePitch)
      int curPitchLevel;  // level byte of the running pitch stage, -1 = none yet
      int curPitchRate;   // rate byte of the running pitch stage
      int curPitchCurve;  // curve of the running pitch stage (0 log, 1 linear)
      int curPitchTarget; // programmed pitch target (packed), arrival test
      int pitchDir;       // +1/-1/0 pitch ramp direction of the running stage
      bool pitchActive;   // a pitch stage with rate != 0 is in flight
      int tvfFPos;        // TVF-F chain position
      int curTvfFTarget;  // programmed TVF-F target (encoded), arrival test
      int tvfFDir;
      bool tvfFActive;
      int tvfFSlide;        // 1Bxx/1Cxx signed per-tick TVF-F level delta, 0 = stopped
      int curTvfFLevel;     // last programmed TVF-F level byte (slide/macro base)
      unsigned int audPos;  // sample position offset in cells (9xxx)
      bool setPos;          // audPos pending (applies in tick, like GP)
      int tvfQPos;        // TVF-Q chain position
      int curTvfQTarget;  // programmed TVF-Q target (internal units), arrival test
      int tvfQDir;
      bool tvfQActive;
      int ampModPos;        // amp-mod chain position
      int curAmpModTarget;  // programmed amp-mod target (internal units), arrival test
      int ampModDir;
      bool ampModActive;
      bool ampModSum;       // running stage's combine law (sum bit)
      int sendC;            // DSP send C level 0..255 (instrument default, 11xx overrides)
      int sendD;            // DSP send D level 0..255 (instrument default, 12xx overrides)
      bool sendsSet;        // sends were taken from an instrument/pattern effect (note-on leaves them alone)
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
        curCurve(0),
        curTargetAmp(0),
        rampDir(0),
        stageActive(false),
        lastOutVol(-1),
        noteAge(0),
        endCell(0),
        pitchPos(0),
        pitchBase(0),
        curPitchLevel(-1),
        curPitchRate(-1),
        curPitchCurve(0),
        curPitchTarget(0),
        pitchDir(0),
        pitchActive(false),
        tvfFPos(0),
        curTvfFTarget(0),
        tvfFDir(0),
        tvfFActive(false),
        tvfFSlide(0),
        curTvfFLevel(255),
        audPos(0),
        setPos(false),
        tvfQPos(0),
        curTvfQTarget(0),
        tvfQDir(0),
        tvfQActive(false),
        ampModPos(0),
        curAmpModTarget(0),
        ampModDir(0),
        ampModActive(false),
        ampModSum(false),
        sendC(0),
        sendD(0),
        sendsSet(false) {}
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
    std::vector<float> samplePitchRatio; // played loop cells / source loop cells (wrap-chain cells play every iteration, so writePitch scales the cell rate by this to keep looped samples in tune)
    size_t romUsed;

    // effects DSP program state (pattern-driven, defaults in reset())
    int dspType;          // 0 = bypass/nothing, 1 = built-in echo, 2..255 = custom program (value - 2)
    int dspTimeByte;      // echo delay time byte (law in loadDspProgram)
    int dspFeedbackByte;  // echo feedback byte
    int dspMixByte;       // echo wet mix byte
    // assembled custom program + last assembly diagnostics. the buffer
    // holds the assembly of dspCustomSlot (-1 = none assembled yet).
    int dspCustomSlot;
    uint32_t dspCustomPram[288];
    uint16_t dspCustomCram[288];
    int dspCustomSteps;
    bool dspCustomOk;
    std::vector<std::string> dspLastErrors;
    std::vector<std::string> dspLastWarnings;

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
    void programEnv(int ch, int rawLevel, int rate, int curve);
    void programStage(int ch);
    void holdStage(int ch);
    void advanceStage(int ch);
    void stepEnvelopes();
    void rescaleStage(int ch);
    // pitch/TVF chains (slow ramp families, same stage shape as the
    // amp chain but without a release variant). level->target laws:
    // pitch = base + (level-128)*256 packed units (1/64 octave per
    // step); TVF-F = exponential cutoff byte (255 = parked-open
    // coefficient); TVF-Q = damping byte << 12 (72 = parked default).
    // curve: 0 = exponential, 1 = linear (TVF-Q has no step register
    // in hardware, so its curve bits are inert - always exponential).
    void programPitchEnv(int ch, int level, int rate, int curve);
    void programPitchStage(int ch);
    void advancePitchStage(int ch);
    void programTvfFEnv(int ch, int level, int rate, int curve);
    void programTvfFStage(int ch);
    void advanceTvfFStage(int ch);
    void programTvfQEnv(int ch, int level, int rate);
    void programTvfQStage(int ch);
    void advanceTvfQStage(int ch);
    static uint32_t ampModForLevel(int level);
    void programAmpModEnv(int ch, int level, int rate, int sumMode);
    void programAmpModStage(int ch);
    void advanceAmpModStage(int ch);
    void loadDspProgram();
    void applySends(int ch);
    static uint32_t tvfFForLevel(int level);
    static uint32_t filterConfigFor(const DivInstrumentXP& xpi, int partnerMode);
    int partnerFilterMode(int ch);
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
    // (re)assemble one XP DSP custom program slot (slot 0..253, the
    // song's xpDspSources[slot]); loads it into the chip when the
    // running program is that slot. Populates the diagnostics the
    // GUI editor shows. Returns false on assembly errors.
    bool reloadDSP(int slot);
    const std::vector<std::string>& getDSPErrors() { return dspLastErrors; }
    const std::vector<std::string>& getDSPWarnings() { return dspLastWarnings; }
    int getDSPStepsLoaded() { return dspCustomSteps; }
    // envelope rate byte -> chip (interval, rate) fields (the public
    // lookup behind the rate tables; also used by the GUI captions
    // and envelope graph). slow = pitch/TVF families (services every
    // 8/64/256/1024 frames); linear = constant-velocity curve law.
    static void rateForByte(int byte, bool slow, bool linear, unsigned char& interval, unsigned short& rate);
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
