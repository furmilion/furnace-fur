// Roland GP: key-on vs. the TV envelope's initial levels.
//
// gpLib runs the key-on iteration as an INACTIVE voice pass: the volume
// level registers are zeroed at the end of it (voicePass) and the cutoff
// envelope's inactive step rewrites the cutoff level register from the
// control word alone (calcTv with active=0 drops the level term), so any
// initial level written before key-on is lost. The platform re-asserts the
// instrument's initial levels right after that iteration (stepEnvelopes,
// detected via the AddrControl key latch) - this test documents the quirk
// and validates that restore against the exact shipped math (tv.inc,
// extracted from src/engine/platform/sound/gp/).
//
// build & run:
//   cd test/gp
//   python3 extract_svf.py && python3 extract_tv.py
//   g++ -O2 -std=c++14 -o keyon_init keyon_init.cpp && ./keyon_init
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "svf_helpers.inc" // the chip's arithmetic (sar used by calcTv)

static struct { bool nfs; } m_regs;
static int m_tvAddLow[5];
static int m_tvWrite[5];

#include "tv.inc" // g_tvShapes + calcTv (verbatim)

static int fails=0;
static void check(bool ok, const char* what) {
  printf("  [%s] %s\n",ok?"ok":"FAIL",what);
  if (!ok) fails++;
}

int main() {
  m_regs.nfs=true;
  for (int i=0;i<5;i++) { m_tvAddLow[i]=(i==4)?15:1; m_tvWrite[i]=1; }

  const unsigned char rateSlow=0xf5;     // proportional family F, slow
  const unsigned char rateInstant=0xba;  // 1-iteration instant
  const unsigned char init=200;

  printf("key-on quirk (calcTv active=0 rewrites the cut level):\n");
  {
    uint16_t level=(uint16_t)(init<<7);
    int vm=0;
    unsigned short control=(unsigned short)((init<<8)|rateSlow);
    calcTv(2,control,&level,0,&vm); // the key-on iteration
    int l=level&0x7fff;
    printf("    init %d, one inactive step -> level %d (%.1f)\n",init,l,l/128.0);
    check(abs(l-(init<<7))>(init<<7)/2,"slow stage: initial level destroyed by the key-on iteration");
    check(l<1024,"slow stage: the clobbered level is near 0");
  }
  {
    uint16_t level=(uint16_t)(init<<7);
    int vm=0;
    unsigned short control=(unsigned short)((50<<8)|rateInstant);
    calcTv(2,control,&level,0,&vm);
    int l=level&0x7fff;
    printf("    init %d, instant stage -> level %d (%.1f)\n",init,l,l/128.0);
    check(l==(50<<7),"instant stage: the key-on step lands on the target (clobber harmless)");
  }

  printf("platform restore (stepEnvelopes re-asserts the initial levels):\n");
  {
    // init == stage target: the level must sit at the init value forever
    uint16_t level=(uint16_t)(init<<7);
    int vm=0;
    unsigned short control=(unsigned short)((init<<8)|rateSlow);
    calcTv(2,control,&level,0,&vm); // key-on iteration (clobbers)
    level=(uint16_t)(init<<7);      // the restore
    bool held=true;
    for (int i=0;i<5000;i++) {
      calcTv(2,control,&level,1,&vm);
      if ((level&0x7fff)!=(init<<7)) held=false;
    }
    printf("    init %d == target: level after 5000 active steps = %d\n",init,level&0x7fff);
    check(held,"restored level stays at init when the stage target equals it");
  }
  {
    // slow fall from init: one active step must barely move the level
    uint16_t level=(uint16_t)(init<<7);
    int vm=0;
    unsigned short control=(unsigned short)((0<<8)|rateSlow);
    calcTv(2,control,&level,0,&vm); // key-on iteration (clobbers)
    level=(uint16_t)(init<<7);      // the restore
    calcTv(2,control,&level,1,&vm); // first active ramp step
    int l=level&0x7fff;
    printf("    init %d -> target 0: level after 1 active step = %d (%.1f)\n",init,l,l/128.0);
    check(l>=24500,"falling ramp starts at the initial level (one slow step only)");
    int prev=l;
    bool down=true;
    for (int i=0;i<200;i++) {
      calcTv(2,control,&level,1,&vm);
      int c=level&0x7fff;
      if (c>prev) down=false;
      prev=c;
    }
    check(down,"and descends monotonically toward the target");
    printf("    after 200 more steps: %d (%.1f)\n",prev,prev/128.0);
  }
  {
    // volume side: the key-on iteration zeroes the volume level registers
    // (voicePass) - the restore must bring back volInit the same way
    uint16_t level=(uint16_t)(init<<7);
    int vm=0;
    unsigned short control=(unsigned short)((255<<8)|rateSlow);
    calcTv(0,control,&level,1,&vm); // an active step from the init level
    int l=level&0x7fff;
    printf("    vol: active step from init %d -> %d (%.1f)\n",init,l,l/128.0);
    check(l>=(init<<7),"volume ramp from volInit moves up toward its target");
  }

  printf("%s (%d failures)\n",fails?"FAIL":"PASS",fails);
  return fails?1:0;
}
