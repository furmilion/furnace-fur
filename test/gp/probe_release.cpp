// Roland GP: why does the RELEASE envelope click?  Measured on the REAL shipped
// chip (gpLib::GP), driving it exactly the way DivPlatformGP does.
//
// The user reported (2026-12-21): «я заметил, что иногда огибающая релиза
// может издавать щелчки, но точные причины появления я пока не нашёл».
// A rate sweep through the engine (test/gp/chkrelease.py) found clicks for
// 150 of the 256 possible release rate bytes - so "sometimes" is real.
//
// This probe reproduces the click at register level. It keys a voice on,
// then runs the release exactly as DivPlatformGP::keyOffChip() +
// advanceVolChain() + stepEnvelopes() do, and prints, per chip frame:
//
//   Vol1Level  - the level the chip is actually applying (target<<7 units)
//   |dx|       - the jump in the rendered output between consecutive frames
//
// A click is a frame where |dx| explodes. Correlating it with Vol1Level shows
// whether the level register itself jumped (an envelope bug) or the jump came
// from somewhere else (filter, DPCM).
//
//   cd test/gp && ./build_probe_release.sh && ./probe_release
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include "gp.h"
using namespace gpLib;

enum { R2_PITCH=0,R2_PAN=1,R2_SENDS=2,R2_VOL1=3,R2_VOL2=4,R2_CUTOFF=5,
       R2_CTRL=6,R2_ADDRCTL=7,R2_PHASE=8,R2_VOL1LEVEL=9,R2_VOL2LEVEL=10,R2_CUTOFFLEVEL=11 };
// wr1() and the whole voice recipe below are taken VERBATIM from
// test/gp/probe_svfhold.cpp setupVoice(), which is measured to produce audio
// on the real chip.
static const unsigned char GP_ENV_RATE_INSTANT=0xBA;

static void wr2(GP& gp,int ch,int slot,unsigned short val) {
  gp.write8(0x3e,ch&0x1f);
  int base=((slot&8)?0x30:0x10)+((slot&7)<<1);
  gp.write8(base,(val>>8)&0xff);
  gp.write8(base+1,val&0xff);
}
static unsigned short rd2(GP& gp,int ch,int slot) {
  return (unsigned short)gp.regs().ram2[ch][slot];
}
static void wr1(GP& gp,int ch,int slot,unsigned int val) {
  int base=((slot&4)?0x24:0x04)+((slot&3)<<2);
  gp.write8(0x3e,ch&0x1f);
  gp.write8(base+1,(val>>16)&0xf); gp.write8(base+2,(val>>8)&0xff); gp.write8(base+3,val&0xff);
}

// gpSettleBand() verbatim from src/engine/platform/gp.cpp
static int gpSettleBand(unsigned char rate) {
  bool w1=(rate&0xf0)==0;
  bool w2=w1||(rate&0x10)!=0;
  bool w3=((rate&0x80)==0)||(((rate&0x40)==0)&&(!w2||(rate&0x20)==0));
  if (w3) return 1;
  int shift=(10-(rate&15))&15;
  return (shift>4)?((1<<(shift-4))-1):1;
}

struct Run {
  std::vector<double> out;      // rendered sample per frame
  std::vector<int>    level;    // Vol1Level per frame
  std::vector<int>    volmul;   // the volume multiplier word
};

// Set up a one-shot voice playing a constant-delta ROM (a DC source, so the
// only thing that can move the output is the volume envelope), key it on,
// let it settle, then run the release to `relTarget` at `relRate` the way
// gp.cpp does. `pinAtEnd` selects the behaviour under test:
//   false = what advanceVolChain() does today (chain finished -> just stop
//           watching, never touch the register again)
//   true  = pin Vol1 to (target<<8)|INSTANT when the chain finishes, the way
//           the pattern-driven ramp path in stepEnvelopes() already does
static Run runRelease(unsigned char relRate, unsigned char relTarget,
                      unsigned char volInit, int pinAtEnd, int frames) {
  GP gp; gp.reset();
  Run r;
  const int ch=0;

  // --- ROM: broadband noise, exactly like probe_svfhold
  std::vector<uint8_t> rom(0x8000);
  unsigned seed=1234;
  for (size_t i=0;i<rom.size();i++) { seed=seed*1103515245+12345; rom[i]=(seed>>16)&0xff; }
  gp.setWaveRom(0,rom);

  // --- voice setup, verbatim from probe_svfhold.cpp setupVoice()
  const int damp=127;
  unsigned short v1lvl=(unsigned short)(volInit<<7);
  wr2(gp,ch,R2_PITCH,16384); wr2(gp,ch,R2_PAN,0x8080); wr2(gp,ch,R2_SENDS,0);
  wr2(gp,ch,R2_CTRL,(unsigned short)((damp<<8)|0));
  wr2(gp,ch,R2_ADDRCTL,(unsigned short)(ch&31));
  wr2(gp,ch,R2_PHASE,0);
  wr2(gp,ch,R2_VOL1LEVEL,v1lvl);
  wr2(gp,ch,R2_VOL2LEVEL,(unsigned short)4096);
  wr2(gp,ch,R2_VOL1,(unsigned short)((((v1lvl>>7)&255)<<8)|0xba));
  wr2(gp,ch,R2_VOL2,(unsigned short)((128<<8)|0xba));
  wr1(gp,ch,0,0); wr1(gp,ch,2,0); wr1(gp,ch,4,0x3f00);
  gp.write8(0x00,0); gp.write8(0x01,0); gp.write8(0x02,0); gp.write8(0x03,1<<ch);
  gp.read8(0x00);
  gp.renderFrame();                               // the key-on iteration
  wr2(gp,ch,R2_VOL1LEVEL,v1lvl);                 // re-assert like the platform does
  wr2(gp,ch,R2_VOL2LEVEL,(unsigned short)4096);
  gp.renderFrame();                               // let the key latch land
  // open the filter wide (lowpass tap at the top of its range)
  wr2(gp,ch,R2_CUTOFFLEVEL,(unsigned short)(255<<7));
  wr2(gp,ch,R2_CUTOFF,(unsigned short)((255<<8)|0xba));
  // let it settle so the release starts from a steady level
  for (int f=0;f<2000;f++) gp.renderFrame();

  // --- release, exactly as DivPlatformGP::keyOffChip() starts it
  wr2(gp,ch,R2_VOL1,(unsigned short)((relTarget<<8)|relRate));
  int target=(relTarget<<7);
  int band=gpSettleBand(relRate);
  bool chainDone=false;

  for (int f=0;f<frames;f++) {
    auto s=gp.renderFrame();
    r.out.push_back((double)s.first);
    int level=rd2(gp,ch,R2_VOL1LEVEL)&0x7fff;
    r.level.push_back(level);
    r.volmul.push_back(rd2(gp,ch,R2_VOL1));
    // stepEnvelopes(): advance the chain once the target is inside the band
    if (!chainDone && abs(level-target)<=band) {
      chainDone=true;
      if (pinAtEnd) {
        // the same pin the pattern-driven ramp path in stepEnvelopes() does
        wr2(gp,ch,R2_VOL1,(unsigned short)(((target>>7)&255)<<8|GP_ENV_RATE_INSTANT));
      }
      // today's code does NOTHING here: advanceVolChain() says
      // "chain finished: hold at the last target" but never writes again
    }
  }
  return r;
}

static int clickCount(const Run& r, double* worstDx, int* worstAt) {
  // a click = one frame whose jump dwarfs the jumps around it
  int n=(int)r.out.size(); int cnt=0; double worst=0; int at=-1;
  for (int i=1;i<n;i++) {
    double d=fabs(r.out[i]-r.out[i-1]);
    // local scale: the largest jump in a +-64 frame window excluding i
    double loc=0;
    for (int k=i-64;k<i+64;k++) {
      if (k<1||k>=n||k==i) continue;
      double e=fabs(r.out[k]-r.out[k-1]);
      if (e>loc) loc=e;
    }
    if (d>loc*3.0+256.0) { cnt++; }
    if (d>worst) { worst=d; at=i; }
  }
  if (worstDx) *worstDx=worst;
  if (worstAt) *worstAt=at;
  return cnt;
}

int main(int argc,char** argv) {
  int pinAtEnd=0;
  if (argc>1 && !strcmp(argv[1],"pin")) pinAtEnd=1;
  const unsigned char volInit=200, relTarget=0;
  const int frames=20000;

  printf("GP release envelope click probe (real gpLib::GP)\n");
  printf("volInit=%d, release target=%d, mode: %s\n\n",
    volInit,relTarget, pinAtEnd?"PIN Vol1 to INSTANT when the chain finishes":"TODAY's behaviour (chain finish writes nothing)");

  int totalClicks=0, ratesWithClicks=0;
  for (int rate=0;rate<256;rate++) {
    Run r=runRelease((unsigned char)rate,relTarget,volInit,pinAtEnd,frames);
    double worst; int at;
    int c=clickCount(r,&worst,&at);
    if (c>0) { ratesWithClicks++; totalClicks+=c; }
    if (c>0 && ratesWithClicks<=12) {
      printf("  rate 0x%02X: %d click(s), worst |dx|=%9.1f at frame %d (t=%.4f s)\n",
        rate,c,worst,at,at/(24000000.0/725.0));
      int a=at-4,b=at+5;
      if (a<1) a=1; if (b>(int)r.out.size()) b=(int)r.out.size();
      printf("      level: ");
      for (int k=a;k<b;k++) printf("%6d ",r.level[k]);
      printf("\n      out  : ");
      for (int k=a;k<b;k++) printf("%7.0f ",r.out[k]);
      printf("\n");
    }
  }
  printf("\nrates with at least one click: %d of 256   (total clicks: %d)\n",
    ratesWithClicks,totalClicks);

  // A close look at one rate: print the level trajectory around the finish
  printf("\n--- detailed level trajectory, rate 0x16 ---\n");
  Run r=runRelease(0x16,relTarget,volInit,pinAtEnd,frames);
  int prev=-1; int shown=0;
  for (int f=0;f<(int)r.level.size() && shown<40;f++) {
    if (r.level[f]!=prev) {
      printf("  frame %6d (t=%.4f s): Vol1Level=%6d  Vol1=%04X  out=%8.0f%s\n",
        f,f/(24000000.0/725.0),r.level[f],r.volmul[f],(double)r.out[f],
        (prev>=0 && abs(r.level[f]-prev)>2000)?"   <== LEVEL JUMP":"");
      prev=r.level[f]; shown++;
    }
  }
  return 0;
}
