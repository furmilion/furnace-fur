#ifndef CSE1_H_PLATFORM_CSE1
#define CSE1_H_PLATFORM_CSE1

#include "../dispatch.h"
#include "sound/cse1/cmsu1.h"
#include "sound/cse1/cse1.hpp"

class DivPlatformCSE1 : public DivDispatch {
    struct Channel: SharedChannel {
        struct {
            DivInstrumentCSE1 instrument;
        } state{};
        int sample{};
        CSE1_PACKED::CSE1_DOUBLE_REG outL { 65535 };
        CSE1_PACKED::CSE1_DOUBLE_REG outR { 65535 };
        CSE1_PACKED::CSE1_DOUBLE_REG outL2 { 65535 };
        CSE1_PACKED::CSE1_DOUBLE_REG outR2 { 65535 };
        CSE1_PACKED::CSE1_DOUBLE_REG m_outL { 65535 };
        CSE1_PACKED::CSE1_DOUBLE_REG m_outR { 65535 };
        CSE1_PACKED::CSE1_DOUBLE_REG m_outA { 65535 };

        explicit Channel(bool linear=true):
          SharedChannel(0,linear) {}
    };
    Channel chan[CSE1_CHANNEL_NUMBER];
    DivDispatchOscBuffer* oscBuf[CSE1_CHANNEL_NUMBER];
    DivPitchTable pitchTable;
    DivPitchTableManager samplePitchTable;
    bool isMuted[CSE1_CHANNEL_NUMBER];
    unsigned char chans;
    CSE1_PACKED::CSE1 chip;
    CMSU1_PACKED::CMSU1_MIXER mixer_left;
    CMSU1_PACKED::CMSU1_MIXER mixer_right;
    CSE1_PACKED::CSE1_CONFIG_AND_TABLE waveTable;
    DivMemoryComposition memCompo;
    CSE1_PACKED::CSE1_REG* pcmMem;
    unsigned int* sampleOff;
    bool* sampleLoaded;
    size_t sampleMemLen;
    int sysIDCache;
    int oldVolume[2];
    int newVolume[2];

    bool amigaVolumeLike;

    friend void putDispatchChip(void*,int);
    friend void putDispatchChan(void*,int,int);
public:
    float getGain(int ch, int vol) override;
    void acquireDirect(blip_buffer_t **bb, size_t len) override;
    bool hasAcquireDirect() override;
    bool hasSoftPan(int ch) override;
    int getOutputCount() override;
    void muteChannel(int ch, bool mute) override;
    int dispatch(DivCommand c) override;
    void notifyInsDeletion(void* ins) override;

    void forceIns() override;

    void notifyInsChange(int ins) override;

    void renderSamples(int sysID) override;

    void notifyPitchTable(int sample=-1) override;
    unsigned int getMaxFreq(int ch) override;
    SharedChannel* getChanState(int chan) override;
    DivDispatchOscBuffer* getOscBuffer(int chan) override;
    void setFlags(const DivConfig& flags) override;

    unsigned char *getRegisterPool() override;

    int getRegisterPoolSize() override;

    int getRegisterPoolDepth() override;

    const void* getSampleMem(int index) override;

    size_t getSampleMemCapacity(int index) override;

    size_t getSampleMemUsage(int index) override;

    bool isSampleLoaded(int index, int sample) override;

    const DivMemoryComposition *getMemCompo(int index) override;

    DivMacroInt* getChanMacroInt(int ch) override;

    void reset() override;
    void tick(bool sysTick=true) override;

    template<class T>
    constexpr T cse1_vsl_16(T i, T i2);

    template<class T>
    constexpr T cse1_vol_scale_linear(T i, T i2, T range);

    int init(DivEngine* parent, int channels, int sugRate, const DivConfig& flags) override;
    void quit() override;

    DivPlatformCSE1();
    ~DivPlatformCSE1() override;
};
#endif // CSE1_H_PLATFORM_CSE1
