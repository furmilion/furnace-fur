// Roland GP TVF: can the filter be set bypassing the ramp?
//
// The audio path itself has no ramp: the state-variable filter reads
// Ram2[ch][TvCutoffLevel] directly, every sample (see the SVF block in
// gp.cpp). But that register is OWNED by the envelope machinery - calcTv()
// rewrites it from the control word (target<<8 | rate) on every chip
// iteration where its envelope clock allows. So "setting the filter directly"
// means one of two things, and both are measured here against the verbatim
// shipped code (tv.inc = g_tvShapes + calcTv, svf.inc = the filter block):
//
//   * poking TvCutoffLevel alone -> the envelope overwrites it. How long a
//     poke survives depends on the rate byte (the envelope clock only writes
//     on certain phases), so the window is measured per rate.
//   * setting the control word to the instant rate 0xBA with the target you
//     want -> calcTv() itself writes exactly target<<7 and keeps it there.
//     That is the "no sweep" path, and it is what the 13xx tracker effect
//     does (it writes BOTH registers).
//
// build & run:
//   cd test/gp
//   python3 extract_svf.py && python3 extract_tv.py
//   g++ -O2 -std=c++14 -o probe_svfset probe_svfset.cpp && ./probe_svfset
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "svf_helpers.inc" // the chip's arithmetic (sar, multi, addclip20)

static struct { bool nfs; } m_regs;
static int m_tvAddLow[5];
static int m_tvWrite[5];
static uint32_t m_tvCounter;

#include "tv.inc" // g_tvShapes + calcTv (verbatim)

// prepareEnvelopeClock(), copied verbatim from gp.cpp
static uint32_t bitReverse4(uint32_t v) { return ((v&1)<<3)|((v&2)<<1)|((v&4)>>1)|((v&8)>>3); }
static void prepareEnvelopeClock() {
  const uint32_t tv=m_tvCounter;
  m_tvAddLow[4]=bitReverse4(tv&15);
  m_tvWrite[4]=1;
  static constexpr uint32_t writeMask[4]={3,15,63,127};
  for (uint32_t t=0;t<4;++t) {
    m_tvAddLow[t]=bitReverse4((tv>>(2+2*t))&15);
    m_tvWrite[t]=(tv&writeMask[t])==0?1:0;
  }
}
// one chip iteration of the cutoff envelope (e==2 path of calcTv)
static void stepCut(uint16_t control, uint16_t* levelcur, int active) {
  prepareEnvelopeClock();
  int vm=0;
  calcTv(2,control,levelcur,active,&vm);
  m_tvCounter++;
}

// ---- the shipped SVF block, for the audible half ------------------------
enum Ram1 : uint32_t { AddrEnd=0, TvfBandpass=1, AddrLoop=2, TvfLowpass=3, AddrCurrent=4, DpcmAccum=5 };
enum Ram2 : uint32_t { Pitch=0, Pan=1, Sends=2, TvVolume1=3, TvVolume2=4, TvCutoff=5, Control=6,
                       AddrControl=7, Phase=8, TvVolume1Level=9, TvVolume2Level=10, TvCutoffLevel=11 };
static uint32_t ram1[8];
static uint32_t ram2[16];
static struct { bool saturatingFilter; } m_config;
static int32_t svfStep(uint32_t interpolated) {
  uint32_t accum=ram1[DpcmAccum];
  int32_t v3out=0;
  {
#include "svf.inc"
    v3out=v3;
  }
  return v3out;
}
static const double FS=24000000.0/725.0;
static double ringHz(uint32_t cutoffReg, unsigned char damp) {
  m_config.saturatingFilter=false;
  memset(ram1,0,sizeof(ram1));
  memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=cutoffReg;
  ram2[Control]=((uint32_t)damp<<8);
  svfStep(1u<<17);
  std::vector<double> tCross;
  double prev=sign20(ram1[TvfLowpass]);
  for (int i=1;i<400000;i++) {
    svfStep(0);
    double cur=sign20(ram1[TvfLowpass]);
    if (prev<0.0 && cur>=0.0) tCross.push_back(i-1.0+prev/(prev-cur));
    prev=cur;
    if (tCross.size()>=20) break;
  }
  if (tCross.size()<3) return -1.0;
  double period=(tCross.back()-tCross.front())/(tCross.size()-1);
  return FS/period;
}

int main() {
  int bad=0;
  m_regs.nfs=true; m_tvCounter=0;
  const unsigned char rateInstant=0xba;
  const unsigned char rateSlow=0xf5;   // proportional family F, slow
  const unsigned char level=100;       // a level to aim at

  printf("== 1. poke TvCutoffLevel alone, ramp running (control = target 200, rate 0x%02X) ==\n",rateSlow);
  {
    m_tvCounter=0;
    uint16_t control=(uint16_t)((200<<8)|rateSlow);
    uint16_t levelcur=(uint16_t)(level<<7);   // we poke it here
    printf("   poked levelcur = %u (%.1f), then run the envelope:\n",levelcur,levelcur/128.0);
    for (int i=0;i<6;i++) {
      stepCut(control,&levelcur,1);
      printf("      iteration %d -> levelcur = %5u (%.1f)\n",i+1,levelcur&0x7fff,(levelcur&0x7fff)/128.0);
    }
    if ((levelcur&0x7fff)==(level<<7)) { printf("   FAIL: the poke survived\n"); bad++; }
    else printf("   -> the envelope owns the register: the poke is gone\n");
  }

  printf("\n== 2. the window a poke survives, per rate byte ==\n");
  printf("   (control word = target 200, voice active; we poke level 100 each time)\n");
  unsigned char rates[]={0x00,0x20,0x40,0x60,0x80,0xa0,0xba,0xc0,0xe0,0xf5,0xff};
  for (unsigned char r: rates) {
    m_tvCounter=0;
    uint16_t control=(uint16_t)((200<<8)|r);
    uint16_t levelcur=(uint16_t)(level<<7);
    int survived=0;
    for (int i=0;i<100000;i++) {
      uint16_t before=levelcur;
      stepCut(control,&levelcur,1);
      if ((levelcur&0x7fff)!=(before&0x7fff) && (before&0x7fff)==(level<<7)) break;
      if ((levelcur&0x7fff)==(level<<7)) survived++;
      else break;
    }
    printf("   rate 0x%02X: a poked level survives %6d iteration(s)%s\n",r,survived,
           r==rateInstant?"   <- instant":"");
  }

  printf("\n== 3. set the filter with no sweep: control word = (level<<8)|0xBA ==\n");
  {
    m_tvCounter=0;
    uint16_t control=(uint16_t)((level<<8)|rateInstant);
    uint16_t levelcur=0;      // start from anywhere
    printf("   control = 0x%04X (target %u, rate 0xBA), starting levelcur = 0\n",control,level);
    for (int i=0;i<5;i++) {
      stepCut(control,&levelcur,1);
      printf("      iteration %d -> levelcur = %5u (%.1f)   expected %u\n",
             i+1,levelcur&0x7fff,(levelcur&0x7fff)/128.0,(unsigned)(level<<7));
    }
    if ((levelcur&0x7fff)==(uint16_t)(level<<7)) printf("   -> lands exactly on target<<7 and stays: no ramp involved\n");
    else { printf("   FAIL: instant rate does not settle at target<<7\n"); bad++; }
  }

  printf("\n== 4. the same, but the poke is done the way 13xx does it ==\n");
  printf("   (13xx writes BOTH: TvCutoffLevel = level<<7 and TvCutoff = (level<<8)|0xBA)\n");
  {
    m_tvCounter=0;
    uint16_t levelcur=(uint16_t)(level<<7);
    uint16_t control=(uint16_t)((level<<8)|rateInstant);
    stepCut(control,&levelcur,1);
    printf("   after one envelope step: levelcur = %u (%.1f) -> the filter is set immediately\n",
           levelcur&0x7fff,(levelcur&0x7fff)/128.0);
    double hz=ringHz(levelcur&0x7fff,0);
    printf("   the shipped SVF rings at %.2f Hz right away (no ramp in the audio path)\n",hz);
  }

  printf("\n== 5. the voice being inactive does not free the register either ==\n");
  {
    m_tvCounter=0;
    uint16_t control=(uint16_t)((200<<8)|rateSlow);
    uint16_t levelcur=(uint16_t)(level<<7);
    printf("   key off (active=0): poked level %u, control = target 200 rate 0x%02X\n",level,rateSlow);
    for (int i=0;i<3;i++) {
      stepCut(control,&levelcur,0);
      printf("      inactive iteration %d -> levelcur = %5u (%.1f)\n",i+1,levelcur&0x7fff,(levelcur&0x7fff)/128.0);
    }
    printf("   -> an inactive voice rewrites it EVERY iteration (write is forced when !active)\n");
  }

  printf("\n== 6. so what does the filter actually read? ==\n");
  printf("   The SVF reads ram2[TvCutoffLevel] directly, every sample - the ramp\n");
  printf("   is only the thing that WRITES that register. Measured ring frequency\n");
  printf("   right after an instant-rate set, for several levels:\n");
  for (int lv: {1,64,128,192,255}) {
    m_tvCounter=0;
    uint16_t levelcur=0;
    uint16_t control=(uint16_t)((lv<<8)|rateInstant);
    stepCut(control,&levelcur,1);
    double hz=ringHz(levelcur&0x7fff,0);
    printf("      level %3d -> register %5u -> rings at %8.2f Hz\n",lv,levelcur&0x7fff,hz);
  }

  printf("\n%s\n",bad?"FAILURES ABOVE":"PASS: how the filter is set, measured");
  return bad?1:0;
}
