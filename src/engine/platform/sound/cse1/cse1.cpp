//
// Created by Administrator on 2026/9/12.
//

#include "cse1.hpp"

#include <algorithm>
#include <cmath>
#include <bit>

namespace CSE1_PACKED {
    constexpr double_t PI = 3.1415926535897932384626433832795028841971L; // 背出的PI

    const char *CSE1::about() noexcept {
        return
        "CSE1\n"
        "Version: 3.2.1\n"
        "更改 (Only Chinese):\n"
        "- 修改了DAC、滤波器、滤波器的音量的行为\n"
        "- 修改了LFSR噪声部分，行为保证不会改变。\n"
        "- 本更新属于部分破坏性更新，需要滤波器的曲子要修改音量曲线。\n"
        "- 现在内核内置About\n"
        "- 本更新信息以此为主\n"
        "END"
        ;
    }

    void CSE1::hard_reset() {
        this->CHANNELS = CSE1_CHANNELS();
    }

    void CSE1::clock(const CSE1_CONFIG_AND_TABLE& wave_table) noexcept {
        this->CHANNELS.clock(wave_table);
    }

    CSE1_DOUBLE_SIG_REG CSE1::CSE1_GET_SAMPLE(uint8_t ch) const noexcept { // Only Oscilloscope!
        int64_t ret = (static_cast<int64_t>(this->CHANNELS.OUTS_L[ch]) + static_cast<int64_t>(this->CHANNELS.OUTS_R[ch]))>>3;
        if (ret < INT16_MIN) ret = INT16_MIN;
        if (ret > INT16_MAX) ret = INT16_MAX;
        return static_cast<int32_t>(ret);
    }

    void CSE1_CHANNELS::clock(const CSE1_CONFIG_AND_TABLE& wave_table) noexcept {
        for (size_t i = 0; i < CSE1_CHANNEL_NUMBER; i++) {
            auto& channel = CHANNEL[i];
            auto& filterState = FILTER_PRIVATE[i];
            OUTS_R[i]=OUTS_L[i]=0;
            channel.clock(wave_table, this->VFBS.VFB[i], filterState, OUTS_L[i], OUTS_R[i]);
        }
    }

    void CSE1_CHANNEL_REGISTERS::clock(const CSE1_CONFIG_AND_TABLE& wave_table, VFB_OPER_STRUCT& VFBS, CSE1_FILTER_PRIVATE<3>& value, CSE1_DOUBLE_SIG_REG& LeftBuf, CSE1_DOUBLE_SIG_REG& RightBuf) noexcept {
        CSE1_DOUBLE_SIG_REG LeftBuf2 = 0;
        CSE1_DOUBLE_SIG_REG RightBuf2 = 0;
        OPS.clock(wave_table, VFBS, this, LeftBuf2, RightBuf2);
        SPEC.LFO1.PHASE+=SPEC.LFO_CONFIG.GET_FREQ();
        SPEC.LFO2.PHASE+=SPEC.LFO_CONFIG.GET_FREQ2();
        CSE1_DOUBLE_SIG_REG LeftBuf3 = 0;
        CSE1_DOUBLE_SIG_REG RightBuf3 = 0;

        switch (wave_table.chipType) {
            case CSE1_0:
            case CSE1_1: {
                for (size_t f = 0; f < SPEC.FILTERS.size(); f++) {
                    // Chamberlin SVF (Digital)
                    SPEC.FILTERS[f].clock_1(value, f, LeftBuf2, RightBuf2);
                    LeftBuf3 += value.VFB_L[f]*SPEC.FILTERS[f].OUT_L>>16;
                    RightBuf3 += value.VFB_R[f]*SPEC.FILTERS[f].OUT_R>>16;
                }
                break;
            }
            case CSE1_2:
            case CSE1_3: {
                for (size_t f = 0; f < SPEC.FILTERS.size(); f++) {
                    // TPT-ZDF SVF (Analog)
                    SPEC.FILTERS[f].clock_1_2(wave_table, f, value, LeftBuf2, RightBuf2);
                    LeftBuf3 += value.VFB_OUT_L[f];
                    RightBuf3 += value.VFB_OUT_R[f];
                }
                break;
            }
        }


        LeftBuf = (static_cast<int64_t>(LeftBuf2) * wave_table.volume_line[OUT.OUT_L] >> 16) + LeftBuf3;
        RightBuf = (static_cast<int64_t>(RightBuf2) * wave_table.volume_line[OUT.OUT_R] >> 16) + RightBuf3;
    }

    void CSE1_FILTER::clock_1_2(
        const CSE1_CONFIG_AND_TABLE &table,
        const size_t index,
        CSE1_FILTER_PRIVATE<3> &value,
        const CSE1_DOUBLE_SIG_REG in1,
        const CSE1_DOUBLE_SIG_REG in2) const {
        double_t inL = 0.0;
        double_t inR = 0.0;
        if (this->GET_INPUTS() & 1) {
            inL += static_cast<double_t>(in1) * (1.0 / 32768.0);
            inR += static_cast<double_t>(in2) * (1.0 / 32768.0);
        }
        if (this->GET_INPUTS() & 2) {
            inL += bit_cast<double_t>(value.VFB_L[0]);
            inR += bit_cast<double_t>(value.VFB_R[0]);
        }
        if (this->GET_INPUTS() & 4) {
            inL += bit_cast<double_t>(value.VFB_L[1]);
            inR += bit_cast<double_t>(value.VFB_R[1]);
        }
        if (this->GET_INPUTS() & 8) {
            inL += bit_cast<double_t>(value.VFB_L[2]);
            inR += bit_cast<double_t>(value.VFB_R[2]);
        }

        const double_t g = table.cutoffTable[this->CUTOFF];

        const double_t q = static_cast<double_t>(this->GET_RES()) * (1.0 / 16.0) + 1e-8;
        const double_t R = 1.0f / (2.0f * q);

        const auto s1L = bit_cast<double_t>(value.BUF_BAND_L[index]);
        const auto s2L = bit_cast<double_t>(value.BUF_LOW_L[index]);
        const auto s1R = bit_cast<double_t>(value.BUF_BAND_R[index]);
        const auto s2R = bit_cast<double_t>(value.BUF_LOW_R[index]);
        const double_t denom = 1.0 + 2.0 * R * g + g * g;

        const double_t hpL = (inL - (2.0 * R + g) * s1L - s2L) / denom;
        const double_t bpL = g * hpL + s1L;
        const double_t lpL = g * bpL + s2L;

        const double_t hpR = (inR - (2.0 * R + g) * s1R - s2R) / denom;
        const double_t bpR = g * hpR + s1R;
        const double_t lpR = g * bpR + s2R;

        value.BUF_BAND_L[index] = bit_cast<uint64_t>(g * hpL + bpL);
        value.BUF_LOW_L[index] = bit_cast<uint64_t>(g * bpL + lpL);
        value.BUF_BAND_R[index] = bit_cast<uint64_t>(g * hpR + bpR);
        value.BUF_LOW_R[index] = bit_cast<uint64_t>(g * bpR + lpR);

        double_t outL = 0.0f;
        double_t outR = 0.0f;
        if (this->GET_TYPES() & 1) {
            outL += lpL;
            outR += lpR;
        }
        if (this->GET_TYPES() & 2) {
            outL += hpL;
            outR += hpR;
        }
        if (this->GET_TYPES() & 4) {
            outL += bpL;
            outR += bpR;
        }
        if (this->GET_TYPES() == 0) {
            outL += inL;
            outR += inR;
        }

        value.VFB_L[index] = bit_cast<uint64_t>(outL);
        value.VFB_R[index] = bit_cast<uint64_t>(outR);
        value.VFB_OUT_L[index] = static_cast<int32_t>(outL*table.volume_line[OUT_L]*0.5);
        value.VFB_OUT_R[index] = static_cast<int32_t>(outR*table.volume_line[OUT_R]*0.5);
    }

    void CSE1_FILTER::clock_1(
        CSE1_FILTER_PRIVATE<3>& value,
        const size_t index,
        const CSE1_DOUBLE_SIG_REG in1,
        const CSE1_DOUBLE_SIG_REG in2) const {
        int64_t inL = 0;
        int64_t inR = 0;
        if (this->GET_INPUTS() & 1) {
            inL += in1;
            inR += in2;
        }
        if (this->GET_INPUTS() & 2) {
            inL += value.VFB_L[0];
            inR += value.VFB_R[0];
        }
        if (this->GET_INPUTS() & 4) {
            inL += value.VFB_L[1];
            inR += value.VFB_R[1];
        }
        if (this->GET_INPUTS() & 8) {
            inL += value.VFB_L[2];
            inR += value.VFB_R[2];
        }

        const CSE1_REG f = this->CUTOFF;
        const CSE1_REG q = 0x100 - this->GET_RES();

        const int64_t lowL = value.BUF_LOW_L[index];
        const int64_t bandL = value.BUF_BAND_L[index];
        const int64_t highL = inL - lowL - ((q * bandL) >> 8);
        const int64_t newLowL = lowL + ((f * bandL) >> 16);
        const int64_t newBandL = bandL + ((f * highL) >> 16);


        const int64_t lowR = value.BUF_LOW_R[index];
        const int64_t bandR = value.BUF_BAND_R[index];
        const int64_t highR = inR - lowR - ((q * bandR) >> 8);
        const int64_t newLowR = lowR + ((f * bandR) >> 16);
        const int64_t newBandR = bandR + ((f * highR) >> 16);


        value.BUF_LOW_L[index] = newLowL;
        value.BUF_BAND_L[index] = newBandL;
        value.BUF_LOW_R[index] = newLowR;
        value.BUF_BAND_R[index] = newBandR;


        int64_t outL = 0;
        int64_t outR = 0;
        if (this->GET_TYPES() & 1) outL += newLowL;
        if (this->GET_TYPES() & 2) outL += highL;
        if (this->GET_TYPES() & 4) outL += newBandL;
        if (this->GET_TYPES() & 1) outR += newLowR;
        if (this->GET_TYPES() & 2) outR += highR;
        if (this->GET_TYPES() & 4) outR += newBandR;
        if (this->GET_TYPES() == 0) {
            outL += inL;
            outR += inR;
        }

        value.VFB_L[index] = outL;
        value.VFB_R[index] = outR;
    }

    void CSE1_OPS::clock(const CSE1_CONFIG_AND_TABLE &wave_table, VFB_OPER_STRUCT& VFBS, const CSE1_CHANNEL_REGISTERS* State, CSE1_DOUBLE_SIG_REG &LeftBuf, CSE1_DOUBLE_SIG_REG &RightBuf) noexcept {

        const auto fm1pitch = static_cast<uint64_t>(static_cast<CSE1_SIG_REG>(CSE1_LFO_CONFIG::option_wavetable(State->SPEC.LFO_CONFIG.GET_SHAPE(), wave_table, State->SPEC.LFO1.PHASE)-0x8000)
                    *State->SPEC.LFO_CONFIG.GET_DEPTH());
        const auto fm2pitch = static_cast<uint64_t>(static_cast<CSE1_SIG_REG>(CSE1_LFO_CONFIG::option_wavetable(State->SPEC.LFO_CONFIG.GET_SHAPE2(), wave_table, State->SPEC.LFO2.PHASE)-0x8000)
                    *State->SPEC.LFO_CONFIG.GET_DEPTH2());

        for (size_t opi = 0; opi < CSE1_OPER_NUMBER; opi++) {
            CSE1_OPER_STATE& op = OP[opi];
            op.clock(wave_table, VFBS.VFB[opi], VFBS, State, fm1pitch, fm2pitch);
            const CSE1_REG ov = !op.FLAGS_A.GET_NOT_DEFAULT_OUT_AND_WAVE_TABLE_TABLE() ? VFBS.VFB[opi] : wave_table.memPCM[op.OUT_TABLE+VFBS.VFB[opi]];
            const CSE1_DOUBLE_SIG_REG LB = bit_cast<int16_t>(ov)*State->OUT.IN_L.MI[opi]>>16;
            const CSE1_DOUBLE_SIG_REG RB = bit_cast<int16_t>(ov)*State->OUT.IN_R.MI[opi]>>16;

            LeftBuf += (State->OUT.FLAGS_A.GET_NEG_LEFT() >> opi)&1 ? -LB : LB;
            RightBuf += (State->OUT.FLAGS_A.GET_NEG_RIGHT() >> opi)&1 ? -RB : RB;
        }
    }

    CSE1_DOUBLE_REG MULT_CALC(const CSE1_DOUBLE_REG left, const uint8_t right) noexcept {
        return right == 0 ? left >> 1 : left * right;
    }

    CSE1_REG BIT_EX(const bool v) noexcept {
        return ~(static_cast<CSE1_REG>(v)-1u);
    }

    CSE1_DOUBLE_REG BIT_EX_32(const bool v) noexcept {
        return  ~(static_cast<CSE1_DOUBLE_REG>(v)-1u);
    }

    void CSE1_OPER_STATE::clock(const CSE1_CONFIG_AND_TABLE &wave_table, CSE1_REG& VFB, const VFB_OPER_STRUCT& VFBS, const CSE1_CHANNEL_REGISTERS *state, const uint64_t ExtFM1AddPitch, const uint64_t ExtFM2AddPitch) noexcept {
        const auto o_pitch = this->FLAGS_A.GET_FIXED() ? this->PITCH : state->OUT.PITCH+this->PITCH;
        const auto pitch = MULT_CALC(
                o_pitch +
                (this->FLAGS_A.GET_OPN2_DETUNE()-4) * (o_pitch >> 10) +
                (FLAGS_A.GET_FM1() ? ExtFM1AddPitch * o_pitch >> 24: 0) +
                (FLAGS_A.GET_FM2() ? ExtFM2AddPitch * o_pitch >> 24: 0),
                this->FLAGS_A.GET_ML()
                );
        if (FLAGS_A.GET_WAVE() < OPER_ONESHOT_SAMPLE) {
            PHASE += this->FLAGS_A.GET_REV() ? -pitch : pitch;
        } else {
            const auto in_pitch = pitch;
            const auto next_phase = static_cast<uint64_t>(PHASE)+
                static_cast<uint64_t>(in_pitch>>16)+
                ((static_cast<uint64_t>(DUTY)+static_cast<uint64_t>(in_pitch&0xffff))>>16);

            if (next_phase < static_cast<uint64_t>(END_PHASE)+1) {
                PHASE = next_phase;
                DUTY += in_pitch & 0xffff;
            } else if (this->FLAGS_A.GET_WAVE() == OPER_LOOP_SAMPLE) {
                PHASE = next_phase - static_cast<uint64_t>(END_PHASE) + static_cast<uint64_t>(START_PHASE) - 1;
                if (PHASE >= static_cast<uint64_t>(END_PHASE)+1) PHASE = static_cast<uint64_t>(START_PHASE);
                DUTY += in_pitch & 0xffff;
            } else {
                PHASE = END_PHASE;
                DUTY = 0;
            }
        }

        switch (wave_table.chipType) {
            case CSE1_0: {
                this->ENV_STATE.clock_1(this, this->ADSR);
                break;
            }
            case CSE1_1:
            case CSE1_2:
            case CSE1_3: {
                this->ENV_STATE.clock_1_1(this, this->ADSR);
                break;
            }
            default: break;
        }

        const CSE1_REG result_volume = !FLAGS_A.GET_NOT_DEFAULT_ADSR_TABLE() ? wave_table.volume_line[ENV_STATE.ENV_VP] : wave_table.memPCM[ADSR_WAVE_TABLE+ENV_STATE.ENV_VP];
        const CSE1_REG flag = !FLAGS_A.GET_NOT_DEFAULT_OUT_AND_WAVE_TABLE_TABLE();

        for (int iter = 0; iter < wave_table.fm_iter; ++iter) {
            CSE1_REG add_phase = 0;
            for (size_t i = 0; i < CSE1_OPER_NUMBER; i++) {
                add_phase += static_cast<int32_t>(static_cast<int16_t>(VFBS.VFB[i])) * this->MIS.MI[i] >> 13;
            }
            add_phase += PHASE>>16;
            const CSE1_REG wv = option_wavetable(wave_table, add_phase&0xffff);
            VFB = flag ? wv : wave_table.memPCM[WAVE_TABLE_TABLE+wv]^0x8000;
            VFB = bit_cast<int16_t>(VFB) * result_volume >> 16;
        }

        if (wave_table.fm_iter == 0) {
            const CSE1_REG wv = option_wavetable(wave_table, (PHASE>>16)&0xffff);
            VFB = flag ? wv : wave_table.memPCM[WAVE_TABLE_TABLE+wv]^0x8000;
            VFB = bit_cast<int16_t>(VFB) * result_volume >> 16;
        }
    }

    static uint16_t sat_add_u16(const uint16_t a, const uint16_t b) noexcept {
        const uint32_t sum = static_cast<uint32_t>(a) + static_cast<uint32_t>(b);
        return sum > 0xFFFF ? 0xFFFF : static_cast<uint16_t>(sum);
    }

    static uint16_t sat_sub_u16(const uint16_t a, const uint16_t b) noexcept {
        return a < b ? 0 : a - b;
    }

    void CSE1_OPER_ENV_STATE::clock_1(CSE1_OPER_STATE *state, const CSE1_ADSR &adsr) noexcept {
        if (state->ENV_DIVIDER_COUNT == 0) {
            state->ENV_DIVIDER_COUNT = this->GET_ENV_DIVIDER();
            switch(this->GET_ENV_ENUM()) {
                case 0: {
                    ENV_VP = sat_add_u16(ENV_VP, adsr.AR);
                    if (ENV_VP == 0xffff) { SET_ENV_ENUM(1); }
                    break;
                }
                case 1: {
                    ENV_VP = sat_sub_u16(ENV_VP, adsr.DR);
                    if (ENV_VP <= adsr.SL) { ENV_VP = adsr.SL, SET_ENV_ENUM(2); }
                    break;
                }
                case 2: {
                    ENV_VP = sat_sub_u16(ENV_VP, adsr.SR);
                    break;
                }
                case 3: {
                    ENV_VP = sat_sub_u16(ENV_VP, adsr.RR);
                    break;
                }
                default: ;
            }
        }
        if (state->ENV_DIVIDER_COUNT != 0) {
            state->ENV_DIVIDER_COUNT = state->ENV_DIVIDER_COUNT-1;
        } else {
            state->ENV_DIVIDER_COUNT = 4095;
        }
    }

    void CSE1_OPER_ENV_STATE::clock_1_1(CSE1_OPER_STATE *state, const CSE1_ADSR &adsr) noexcept {
        CSE1_REG div;
        switch (this->GET_ENV_ENUM()) {
            case 0:  div = ~adsr.AR; break;
            case 1:  div = ~adsr.DR; break;
            case 2:  div = ~adsr.SR; break;
            default: div = ~adsr.RR; break;
        }

        if (div == 0) {
            state->ENV_DIVIDER_COUNT = 1;
            switch (this->GET_ENV_ENUM()) {
                case 0: {
                    ENV_VP = 0xffff;
                    SET_ENV_ENUM(1);
                    return;
                }
                case 1: {
                    ENV_VP = adsr.SL;
                    SET_ENV_ENUM(2);
                    return;
                }
                case 2:
                case 3: {
                    ENV_VP = 0;
                    return;
                }
                default: return;
            }
        }

        if (div == 0xffff) return;

        if (div < state->ENV_DIVIDER_COUNT) { state->ENV_DIVIDER_COUNT = div; }

        if (--state->ENV_DIVIDER_COUNT == 0) {
            state->ENV_DIVIDER_COUNT = div;
            switch (this->GET_ENV_ENUM()) {
                case 0: {
                    ENV_VP = sat_add_u16(ENV_VP, this->GET_ENV_DIVIDER());
                    if (ENV_VP == 0xffff) { SET_ENV_ENUM(1); state->ENV_DIVIDER_COUNT = ~adsr.DR; }
                    break;
                }
                case 1: {
                    ENV_VP = sat_sub_u16(ENV_VP, this->GET_ENV_DIVIDER());
                    if (ENV_VP <= adsr.SL) { ENV_VP = adsr.SL, SET_ENV_ENUM(2); state->ENV_DIVIDER_COUNT = ~adsr.SR; }
                    break;
                }
                case 2:
                case 3: { ENV_VP = sat_sub_u16(ENV_VP, this->GET_ENV_DIVIDER()); break; }
                default: ;
            }
        }
    }


    constexpr CSE1_REG CSE1_LFO_CONFIG::option_wavetable(const uint8_t shape, const CSE1_CONFIG_AND_TABLE &wave_table,
        const CSE1_REG index) noexcept {
        switch (shape) {
            case SINE: {
                return wave_table.sine[index]^0x8000;
            }
            case TRIANGLE: {
                return wave_table.triangle[index]^0x8000;
            }
            case SQUARE: {
                return BIT_EX(index&0x8000);
            }
            case SAW: {
                return index;
            }
            default: return 0;
        }
    }

    CSE1_REG CSE1_OPER_STATE::option_wavetable(const CSE1_CONFIG_AND_TABLE &wave_table, const CSE1_REG index) noexcept {
        switch (this->FLAGS_A.GET_WAVE()) {
            case SINE: {
                return wave_table.sine[index] ;
            }
            case TRIANGLE: {
                return wave_table.triangle[index];
            }
            case SQUARE: {
                return BIT_EX(index>this->DUTY)^0x8000;
            }
            case SAW: {
                return index^0x8000;
            }
            case OPER_NOISE: {
                switch (wave_table.chipType) {
                    case CSE1_0:
                    case CSE1_1:
                    case CSE1_2: {
                        if (this->PHASE & 0x10000000) {
                            this->PHASE &= 0x0fffffff;
                            this->DUTY = (this->DUTY >> 1) | (((this->DUTY ^ (this->DUTY >> 2) ^ (this->DUTY >> 3) ^ (this->DUTY >> 5)) & 1) << 15);
                        }
                        break;
                    }
                    case CSE1_3: {
                        if (this->PHASE & 0x10000000) {
                            this->PHASE &= 0x0fffffff;
                            this->DUTY = (this->DUTY >> 1) | (reg_parity(this->DUTY & this->LFSR_TAPS)<<15);
                        }
                        break;
                    }
                }
                return BIT_EX(this->DUTY & 1)^0x8000;
            }
            case OPER_WAVETABLE_SAMPLE: {
                return wave_table.memPCM[index+START_PHASE];
            }
            case OPER_ONESHOT_SAMPLE: {
                return wave_table.enable_linear ?
                (((wave_table.memPCM[PHASE]^0x8000)*static_cast<CSE1_REG>(~DUTY)>>16)
                + ((wave_table.memPCM[PHASE+1 <= END_PHASE ? PHASE+1 : END_PHASE]^0x8000)*DUTY>>16))
                ^ 0x8000
                : wave_table.memPCM[PHASE];
            }
            case OPER_LOOP_SAMPLE: {
                return wave_table.enable_linear ?
                (((wave_table.memPCM[PHASE]^0x8000)*static_cast<CSE1_REG>(~DUTY)>>16)
                + ((wave_table.memPCM[PHASE+1 <= END_PHASE ? PHASE+1 : PHASE-END_PHASE+START_PHASE]^0x8000)*DUTY>>16))
                ^ 0x8000
                : wave_table.memPCM[PHASE];
            }
            default: return 0;
        }
    }

    constexpr unsigned reg_parity(const uint16_t v) noexcept {
#if defined(__cpp_lib_bitops)
        return static_cast<unsigned>(std::popcount(v) & 1);
#elif defined(__GNUC__) || defined(__clang__)
        return static_cast<unsigned>(__builtin_popcount(v) & 1);
#else
        unsigned x = v;
        x ^= x >> 8;  x ^= x >> 4;
        x ^= x >> 2;  x ^= x >> 1;
        return x & 1;
#endif
    }


    CSE1_CONFIG_AND_TABLE::CSE1_CONFIG_AND_TABLE(): memPCM(nullptr), default_volume_line(1), fastSpeed(0x4000), chipType(CSE1_2), fm_iter(1), enable_linear(true) {
        for (size_t i = 0; i < sine.size(); i++) {
            sine[i] = static_cast<CSE1_REG>(std::sin(static_cast<long double>(i)*2*PI/65536.0L)*32767.0)&0xffff;
        }
        for (size_t i = 0; i < triangle.size(); i++) {
            triangle[i] = static_cast<CSE1_REG>(std::asin(std::sin(static_cast<long double>(i)*2*PI/65536.0L))/PI*2*32767.0)&0xffff;
        }
        for (size_t i = 0; i < cutoffTable.size(); i++) {
            cutoffTable[i] = std::tan(static_cast<float>(PI) * static_cast<float>(i) * (0.5f / 65536.0f));
        }
    }

    void CSE1_CONFIG_AND_TABLE::reset() noexcept {
        switch (default_volume_line) {
            case 0: {
                for (size_t i = 0; i < volume_line.size(); i++) {
                    volume_line[i] = fastSpeed != 0 ? static_cast<CSE1_REG>(
                        (std::exp(i/65535.0L * std::log(static_cast<long double>(fastSpeed)+1.0L)) - 1.0L) * 65535.0L / static_cast<long double>(fastSpeed)
                    ) & 0xffff : i;
                }
                break;
            }

            case 1: {
                for (size_t i = 0; i < volume_line.size(); i++) {
                    const long double tl = (65535.0L-i) / 16383.0L*fastSpeed/16384.0L;
                    const long double volume = std::pow(10.0L, -tl);
                    volume_line[i] = static_cast<CSE1_REG>(volume * 65535.0L) & 0xffff;
                }
                break;
            }

            case 3: {
                for (size_t i = 0; i < volume_line.size(); i++) {
                    const long double tl = (65535.0L-i) / 8191.0L*fastSpeed/16384.0L;
                    const long double volume = std::exp(-tl);
                    volume_line[i] = static_cast<CSE1_REG>(volume * 65535.0L) & 0xffff;
                }
                break;
            }

            case 2:
            default: {
                for (size_t i = 0; i < volume_line.size(); i++) {
                    volume_line[i] = static_cast<CSE1_REG>(std::max(std::min(static_cast<long double>(fastSpeed)*(static_cast<long double>(i)-65535.0l)/256.0l+65535.0l, 65535.0l), .0l));
                }
                break;
            }
        }
    }
}
