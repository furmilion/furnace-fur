/* Roland GP effect-program presets.
 *
 * Captured from real SC-55 units by running the emulator with the original
 * ROM set and monitoring the GP chip's effect registers (see
 * test/gp/nuked-sc55/: sc55mon boots the ROMs, switches the GS reverb and
 * chorus macros and snapshots Ram2[28..31]/Ram1[31]; sc55presets.py turns
 * the dump into gp_fx_presets.inc).
 *
 * Each entry holds the exact words DivPlatformGP::writeEffectProgram()
 * writes for one (reverb macro x chorus macro) combination.
 */
#pragma once
#include <stdint.h>

struct GpFxPreset {
  uint16_t fxa[16]; // Ram2[28] ERAM layout A
  uint16_t fxb[16]; // Ram2[29] ERAM layout B
  uint16_t dac[16]; // Ram2[30] effect coefficients
  uint16_t lfo[16]; // Ram2[31] chorus
  uint32_t line[3]; // Ram1[31] chorus line END/LOOP/CUR (24-bit)
};

#include "gp_fx_presets.inc"

// Returns the captured preset for GS reverb macro revType and chorus macro
// chType (0..7), or 0 when the dump has not been captured yet (the engine
// then falls back to the computed default program).
static inline const GpFxPreset* gpFxPreset(int revType, int chType) {
  if (!gpFxPresetsCaptured) return 0;
  if (revType < 0 || revType > 7 || chType < 0 || chType > 7) return 0;
  return &gpFxPresets[revType][chType];
}

// Computes the default ("Custom") effect program from the legacy chip-config
// sliders. Kept bit-exact to the original inline code in writeEffectProgram()
// so modules saved before the register editor render identically; the chip
// config UI calls this too, to show what the sliders produce.
//
// Word roles (derived from the effects microprogram in gp_effects.cpp; all
// ERAM addresses are 14-bit line bases, gains are hi-byte/64 with the low
// byte carrying secondary coefficients):
//   fxa[0..3]  diffuser 1..3 line bases (write base of the previous stage's
//              output doubles as the next stage's read base)
//   fxa[4]     comb 8 output line (write)
//   fxa[5]     comb 8 state line (read/write, looped)
//   fxa[6,7]   reverb out L/R tap 1 addresses
//   fxa[8]     comb-delay 10 state line (read/write)
//   fxa[9]     comb-delay 10 input line (read)
//   fxa[10,11] reverb out L/R tap 2 addresses
//   fxb[0]     damping A input line (write; comb 9 output)
//   fxb[1]     comb 9 state line (read/write)
//   fxb[2,3]   reverb out L/R tap 3 addresses
//   fxb[4]     comb-delay 11 state line (read/write)
//   fxb[5]     comb-delay 11 output line (read/write)
//   fxb[6,7]   reverb out L/R tap 4 addresses
//   fxb[8]     damping B input line (read)
//   fxb[9]     chorus input line (write; the filtered send sum 1)
//   fxb[10,11] chorus tap 1/2 read addresses (rewritten every iteration by
//              chorusLfo() from the line registers below)
//   dac[0]     effects envelope control ([7:0] rate/shape, [15:8] target)
//   dac[1]     reverb input filter ([15:8] pole, [7:0] input)
//   dac[2,3]   reverb out L/R ([15:8] mix gain, [7:0] send-return gain)
//   dac[4]     diffuser gains ([15:8] input gain, [7:0] allpass gain;
//              bits 4-5 enable the feedforward path)
//   dac[5]     allpass stage 4 gain (same bit layout)
//   dac[6]     comb ([15:8] feedback, [7:0] spread/low)
//   dac[7,8]   damping A/B ([15:8] leak pole, [7:0] gain)
//   dac[9]     effects envelope level / reverb branch gain ([15:8])
//   dac[10]    DAC noise-shaper LFSR word
//   lfo[0]     LFO pseudo-voice pitch (sub-phase increment = rate; the
//              pitch source channel is lfo[7]&31, normally 31 = itself)
//   lfo[1]     chorus input filter ([15:8] pole, [7:0] input)
//   lfo[2,3]   chorus tap 1 outputs A/B ([15:8] mix gain, [7:0] send return)
//   lfo[4,5]   chorus tap 2 outputs A/B ([15:8] mix gain, [7:0] send return)
//   lfo[6]     LFO pseudo-voice control word (b1 output tap, [14:8] damping)
//   lfo[7]     LFO address control ([4:0] pitch source channel, b5 key on -
//              must be set for the LFO to run, b6 alt loop, b7 reverse)
//   lfo[8]     LFO phase ([13:0] sub-phase, b15 direction; also seeds the
//              tv counter on the first iteration)
//   lfo[9,10]  derived chorus crossfade gains (rewritten every iteration)
//   lfo[11]    LFO pseudo-voice filter coefficient
//   line[0,1,2] chorus line END / LOOP / CUR pointers (20-bit ERAM addresses)
static inline void gpFxComputeWords(int fxTime, int fxDamp, int fxReverb,
                                    int fxChorusRate, int fxChorusDepth,
                                    int fxChorusLevel, uint16_t fxa[12],
                                    uint16_t fxb[12], uint16_t dac[12],
                                    uint16_t lfo[12], uint32_t line[3]) {
  for (int i=0; i<12; i++) {
    fxa[i]=0;
    fxb[i]=0;
    dac[i]=0;
    lfo[i]=0;
  }

  const int time=(fxTime<0)?0:((fxTime>255)?255:fxTime);
  const int damp=(fxDamp<0)?0:((fxDamp>127)?127:fxDamp);
  const int rev=(fxReverb<0)?0:((fxReverb>255)?255:fxReverb);
  const int cRate=(fxChorusRate<0)?0:((fxChorusRate>65535)?65535:fxChorusRate);
  const int cDepth=((fxChorusDepth<0)?0:((fxChorusDepth>255)?255:fxChorusDepth))*5; // words (0..1275 = 0..38ms)
  const int cLevel=(fxChorusLevel<0)?0:((fxChorusLevel>255)?255:fxChorusLevel);

  // ERAM delay layout (FxA=28): diffuser returns, comb8 lines and taps
  fxa[0]=0;      // v3_1 (diffuser 1 return)
  fxa[1]=512;    // v3_2   d1=512 (15.5ms)
  fxa[2]=896;    // v3_3   d2=384 (11.6ms)
  fxa[3]=1216;   // v3_4   d3=320 (9.7ms)
  fxa[4]=1472;   // comb8 out   d4=256 (7.7ms)
  fxa[5]=3100;   // comb8 state loop=1628 (49ms)
  fxa[8]=7000;   // cd10 state  input from comb9 state +1400
  fxa[9]=8620;   // cd10 out    loop=1620 (49ms)
  fxa[6]=3450;   // comb8 state tap +350
  fxa[7]=3700;   // comb8 state tap +600
  fxa[10]=2400;  // comb8 out tap +928
  fxa[11]=2700;  // comb8 out tap +1228
  // ERAM delay layout (FxB=29): comb9 lines, cd11 lines, chorus input
  fxb[0]=4000;   // comb9 out   (dampA reads state8 +900)
  fxb[1]=5600;   // comb9 state loop=1600 (48ms)
  fxb[4]=9600;   // cd11 state  input from cd10 out +980
  fxb[5]=11240;  // cd11 out    loop=1640 (50ms)
  fxb[9]=12000;  // chorus input line (bus 1)
  fxb[2]=5250;   // comb9 out tap +1250
  fxb[3]=5450;   // comb9 out tap +1450
  fxb[6]=6400;   // comb9 state tap +800
  fxb[7]=6700;   // comb9 state tap +1100
  fxb[8]=7500;   // damping B input (cd10 state +500)

  // coefficients (Dac=30)
  const int fb=16+(time*32)/255;        // comb feedback hi: 16..48
  const int f0=(damp*24)/127;           // damping pole 0..24
  const int fi=32+(damp*20)/127;        // input filter pole 32..52
  dac[0]=(uint16_t)((64<<8)|0xBA);      // effects env: snap to 64 (mix 0.5)
  dac[1]=(uint16_t)((fi<<8)|(64-fi));   // reverb input filter (DC gain 1)
  const int rv=(rev*127)/255;
  dac[2]=(uint16_t)(rv<<8);             // reverb out L gain + send return
  dac[3]=(uint16_t)(rv<<8);             // reverb out R
  dac[4]=(uint16_t)((64<<8)|48);        // diffuser input gain + allpass g
  dac[5]=48;                            // allpass 4 g (bits 4-5 = fb gate)
  dac[6]=(uint16_t)((fb<<8)|2);         // comb: feedback hi, spread lo
  dac[7]=(uint16_t)((f0<<8)|1);         // damping A (hi: leak, lo: gain)
  dac[8]=(uint16_t)((f0<<8)|1);         // damping B
  dac[9]=(uint16_t)(64<<7);             // effects env level (mix gain 0.5)

  // chorus (Lfo=31): walk around a 36ms centre delay
  lfo[0]=(uint16_t)cRate;               // LFO rate (steps/s = rate*fs/16384)
  lfo[1]=(uint16_t)((48<<8)|16);        // chorus input filter
  const int cv=(cLevel*127)/255;
  lfo[2]=(uint16_t)(cv<<8);             // chorus out L
  lfo[3]=(uint16_t)(cv<<8);
  lfo[4]=(uint16_t)(cv<<8);
  lfo[5]=(uint16_t)(cv<<8);             // chorus out R
  lfo[7]=31|0x20|0x40;                  // rate source = itself, okey, ping-pong
  lfo[8]=0;                             // Phase
  lfo[9]=0;
  lfo[10]=0;
  const int centre=12000+1200;
  line[1]=(uint32_t)(centre-cDepth);    // walk low end
  line[0]=(uint32_t)(centre+cDepth);    // walk high end
  line[2]=(uint32_t)centre;             // start in the middle
}
