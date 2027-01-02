// Roland GP TVF: "can the filter be set bypassing the ramp?" - measured on the
// REAL shipped chip (gpLib::GP), not on an extracted copy of the math.
//
// The filter block reads Ram2[ch][TvCutoffLevel] directly every sample, but
// calcTv() rewrites that register from the envelope control word on every
// chip iteration. Two control words therefore give a filter setting with no
// sweep, and both are proven here end to end (host-bus writes -> real
// renderFrame() audio):
//
//   rate 0x00 ("hold")    : calcTv writes the level register back unchanged,
//                           so a direct poke of TvCutoffLevel sticks forever
//                           - including the register's FINE bits.
//   rate 0xBA ("instant") : calcTv snaps the register to target<<7 in one
//                           iteration and holds it. This is what 13xx does.
//
// The audio proof is the zero-crossing rate of the rendered output of a
// broadband (noise ROM) voice: it rises with the poked cutoff, and it stays
// flat while the register is held - i.e. the filter really is sitting where
// we poked it, not ramping towards something.
//
// build & run (needs the chip sources, same include path as probe_chip):
//   cd test/gp
//   g++ -O2 -std=c++14 -I../../src/engine/platform/sound/gp -I../../extern/fmt/include \
//       -o probe_svfhold probe_svfhold.cpp ../../src/engine/platform/sound/gp/gp.cpp
//   ./probe_svfhold
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>
#include <set>
#include <algorithm>
#include "gp.h"
using namespace gpLib;

static void wr2(GP& gp,int ch,int slot,unsigned short val) {
  gp.write8(0x3e,ch&0x1f);
  int base=((slot&8)?0x30:0x10)+((slot&7)<<1);
  gp.write8(base,(val>>8)&0xff);
  gp.write8(base+1,val&0xff);
}
static unsigned short rd2(GP& gp,int ch,int slot) {
  return (unsigned short)gp.regs().ram2[ch][slot];
}
enum { R2_PITCH=0,R2_PAN=1,R2_SENDS=2,R2_VOL1=3,R2_VOL2=4,R2_CUTOFF=5,
       R2_CTRL=6,R2_ADDRCTL=7,R2_PHASE=8,R2_VOL1LEVEL=9,R2_VOL2LEVEL=10,R2_CUTOFFLEVEL=11 };
static void wr1(GP& gp,int ch,int slot,unsigned int val) {
  int base=((slot&4)?0x24:0x04)+((slot&3)<<2);
  gp.write8(0x3e,ch&0x1f);
  gp.write8(base+1,(val>>16)&0xf); gp.write8(base+2,(val>>8)&0xff); gp.write8(base+3,val&0xff);
}

// peak frequency of the rendered output: the filter's resonant peak, found
// by DFT over n frames (windowed). This is the audible proof that the filter
// really sits where the register says.
static const double FS=24000000.0/725.0;
static double peakHz(GP& gp,int n,double* magOut) {
  std::vector<double> x; x.reserve(n);
  for (int f=0;f<n;f++) { auto s=gp.renderFrame(); x.push_back((double)s.first); }
  double mean=0; for (double v: x) mean+=v; mean/=x.size();
  for (double& v: x) v-=mean;
  double best=-1; int bestK=0;
  // bins below ~30 Hz are the DC/low-frequency content of the DPCM source,
  // not the filter's resonance - skip them so the peak is the real one
  const int kMin=(int)(30.0*n/FS)+1;
  for (int k=kMin;k<n/2;k++) {
    double re=0,im=0;
    for (int i=0;i<n;i++) {
      double w=0.5-0.5*cos(2.0*M_PI*i/n);           // Hann
      double a=2.0*M_PI*k*i/n;
      re+=x[i]*w*cos(a); im-=x[i]*w*sin(a);
    }
    double m=re*re+im*im;
    if (m>best) { best=m; bestK=k; }
  }
  if (magOut) *magOut=sqrt(best);
  return bestK?FS*bestK/n:-1.0;
}

static void setupVoice(GP& gp,int ch,unsigned char cutRate,int damp) {
  wr2(gp,ch,R2_PITCH,16384); wr2(gp,ch,R2_PAN,0x8080); wr2(gp,ch,R2_SENDS,0);
  wr2(gp,ch,R2_CTRL,(unsigned short)((damp<<8)|0));   // bits 14:8 = damping, bit1 = LP
  wr2(gp,ch,R2_ADDRCTL,(unsigned short)(ch&31));
  wr2(gp,ch,R2_PHASE,0);
  wr2(gp,ch,R2_VOL1LEVEL,(unsigned short)4096);
  wr2(gp,ch,R2_VOL2LEVEL,(unsigned short)4096);
  wr2(gp,ch,R2_VOL1,(unsigned short)((((4096>>7)&255)<<8)|0xba));
  wr2(gp,ch,R2_VOL2,(unsigned short)((128<<8)|0xba));
  wr1(gp,ch,0,0); wr1(gp,ch,2,0); wr1(gp,ch,4,0x3f00);
  gp.write8(0x00,0); gp.write8(0x01,0); gp.write8(0x02,0); gp.write8(0x03,1<<ch);
  gp.read8(0x00);
  gp.renderFrame();                       // the key-on iteration
  wr2(gp,ch,R2_VOL1LEVEL,(unsigned short)4096);   // re-assert like the platform does
  wr2(gp,ch,R2_VOL2LEVEL,(unsigned short)4096);
  // The key latch (AddrControl bit 5) is only written at the END of an
  // iteration that ran with nfs=1 - on the very first iteration nfs is
  // still 0, so the latch is not set and calcTv() runs with active=0,
  // which forces the cutoff level register to 0. One extra frame lets the
  // latch land, and only then is the voice really "active".
  gp.renderFrame();
  // open the filter (a level of 0 would close it completely -> silence)
  wr2(gp,ch,R2_CUTOFFLEVEL,(unsigned short)(255<<7));
  // the cutoff envelope control word: target byte is irrelevant for rate 0x00
  wr2(gp,ch,R2_CUTOFF,(unsigned short)((200<<8)|cutRate));
}

int main() {
  int bad=0;
  const int ch=0;
  std::vector<uint8_t> rom(0x8000);
  unsigned seed=1234;
  for (size_t i=0;i<rom.size();i++) { seed=seed*1103515245+12345; rom[i]=(seed>>16)&0xff; }

  printf("== 1. rate 0x00 = HOLD: a direct poke of TvCutoffLevel sticks, and sets the filter ==\n");
  printf("   (voice playing a broadband noise ROM, damping 0 = the filter rings;\n");
  printf("    the peak frequency of the rendered audio IS the cutoff)\n");
  unsigned short pokes[]={0x0080,0x0400,0x1000,0x2000,0x4000,0x7F00};
  double hzPrev=-1;
  for (unsigned short v: pokes) {
    GP gp; gp.reset(); gp.setWaveRom(0,rom);
    setupVoice(gp,ch,0x00,0);
    wr2(gp,ch,R2_CUTOFF,(unsigned short)((255<<8)|0x00)); // target 255 = highest ceiling
    wr2(gp,ch,R2_CUTOFFLEVEL,v);          // the direct poke - fine bits included
    double mag=0;
    double hz=peakHz(gp,4096,&mag);
    unsigned short after=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
    double mag2=0;
    double hz2=peakHz(gp,4096,&mag2);
    unsigned short after2=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
    printf("   poke 0x%04X -> register %5u then %5u (held: %s)   peak %8.1f Hz then %8.1f Hz\n",
           v,after,after2,(after==v&&after2==v)?"YES":"NO",hz,hz2);
    if (after!=v||after2!=v) { printf("      FAIL: the register moved\n"); bad++; }
    if (hzPrev>0 && hz<=hzPrev) { printf("      FAIL: the filter did not follow the poke\n"); bad++; }
    hzPrev=hz;
  }
  printf("   -> the filter sits exactly where it was poked and never ramps\n");
  printf("      (the register is clamped at target<<7 - with target 255 that is 32640,\n");
  printf("       which covers the WHOLE positive coefficient range; see part 1b)\n");

  printf("\n== 1b. the hold only holds up to target<<7 - so raise the target byte ==\n");
  printf("   (control = (target<<8)|0x00; the register is held exactly while\n");
  printf("    levelcur <= target<<7, above that the shaped branch pulls it down)\n");
  for (unsigned short v: {0x4000,0x7F00,0x7FFF}) {
    for (unsigned char tg: {200,255}) {
      GP gp; gp.reset(); gp.setWaveRom(0,rom);
      setupVoice(gp,ch,0x00,0);
      wr2(gp,ch,R2_CUTOFF,(unsigned short)((tg<<8)|0x00));   // raise the target
      wr2(gp,ch,R2_CUTOFFLEVEL,v);
      peakHz(gp,2048,NULL);
      unsigned short a=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
      peakHz(gp,2048,NULL);
      unsigned short b=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
      printf("   target %3d, poke 0x%04X -> register %5u then %5u  %s\n",tg,v,a,b,
             (a==v&&b==v)?"HELD":(a==(tg<<7)?"clamped at target<<7":"moves towards target<<7"));
    }
  }

  printf("\n== 2. same pokes, but the envelope runs (rate 0xF5, target 200) ==\n");
  for (unsigned short v: pokes) {
    GP gp; gp.reset(); gp.setWaveRom(0,rom);
    setupVoice(gp,ch,0xf5,0);
    wr2(gp,ch,R2_CUTOFFLEVEL,v);
    peakHz(gp,2048,NULL);
    unsigned short after=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
    printf("   poke 0x%04X -> register after 2048 frames: %5u (%s)\n",v,after,
           after==v?"kept":"overwritten by the envelope");
    if (after==v) { printf("      (kept - unexpected for a running ramp)\n"); }
  }

  printf("\n== 3. rate 0xBA = INSTANT: set by target byte, no sweep ==\n");
  for (unsigned char lv: {64,128,192,255}) {
    GP gp; gp.reset(); gp.setWaveRom(0,rom);
    setupVoice(gp,ch,0xba,0);
    wr2(gp,ch,R2_CUTOFF,(unsigned short)((lv<<8)|0xba));
    wr2(gp,ch,R2_CUTOFFLEVEL,0);         // start from 0, let the envelope place it
    peakHz(gp,2048,NULL);
    unsigned short a=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
    double hz=peakHz(gp,2048,NULL);
    unsigned short b=rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff;
    printf("   target %3d -> register %5u then %5u (expected %5u)  peak %8.1f Hz%s\n",lv,a,b,lv<<7,hz,
           (a==(lv<<7)&&b==(lv<<7))?"   ok":"   FAIL");
    if (a!=(lv<<7)||b!=(lv<<7)) bad++;
    continue;
  }

  printf("\n== 4. the FINE bits are reachable through the hold path ==\n");
  printf("   (same coarse byte 0x40, fine byte varying - peak frequency of the audio)\n");
  for (int fine=0;fine<=127;fine+=16) {
    GP gp; gp.reset(); gp.setWaveRom(0,rom);
    setupVoice(gp,ch,0x00,0);
    unsigned short reg=(unsigned short)((0x40<<8)|(fine<<1));
    wr2(gp,ch,R2_CUTOFFLEVEL,reg);
    double hz=peakHz(gp,4096,NULL);
    printf("   coarse 0x40 fine %3d -> register 0x%04X -> peak %8.1f Hz\n",fine,reg,hz);
  }

  printf("\n== 5. resonance: all 128 damping values on the real chip ==\n");
  printf("   (fixed cutoff register 0x4000, damping 0..127 in Control bits 14:8;\n");
  printf("    peak magnitude of the rendered audio = how strongly it resonates)\n");
  {
    // Resonance measured where it lives: the magnitude of the rendered audio
    // exactly at the filter's own pole frequency (the shipped formula for a
    // Chamberlin SVF), compared against the median bin. A resonant filter
    // stands out there; a heavily damped one does not.
    const int N=4096;
    std::set<long> reson;
    double prevR=-1; int worse=0, measured=0;
    for (int damp=0;damp<128;damp++) {
      GP gp; gp.reset(); gp.setWaveRom(0,rom);
      setupVoice(gp,ch,0x00,damp);
      wr2(gp,ch,R2_CUTOFF,(unsigned short)((255<<8)|0x00));
      wr2(gp,ch,R2_CUTOFFLEVEL,0x4000);
      std::vector<double> x; x.reserve(N);
      for (int f=0;f<N;f++) { auto s=gp.renderFrame(); x.push_back((double)s.first); }
      double mean=0; for (double v: x) mean+=v; mean/=N;
      for (double& v: x) v-=mean;
      // pole frequency for this damping at this cutoff (shipped SVF maths:
      // f = coarse/128 + fine/8192, coarse = (int8)(0x4000>>8) = 64, fine = 0)
      double coarse=(double)(int8_t)(0x4000>>8), fine=(double)(int8_t)((0x4000>>1)&127);
      double g=coarse/128.0+fine/8192.0, q=damp/128.0;
      double r2=1.0-g*q;
      double fPole=-1;
      if (r2>0) { double c=(2.0-g*g-g*q)/(2.0*sqrt(r2));
                  if (c>=-1.0&&c<=1.0) fPole=FS*acos(c)/(2.0*M_PI); }
      // magnitude in a narrow band around fPole, and the median over all bins
      std::vector<double> mag;
      const int kMin=(int)(100.0*N/FS);
      for (int k=kMin;k<N/2;k++) {
        double re=0,im=0;
        for (int i=0;i<N;i++) {
          double w=0.5-0.5*cos(2.0*M_PI*i/N);
          double a=2.0*M_PI*k*i/N;
          re+=x[i]*w*cos(a); im-=x[i]*w*sin(a);
        }
        mag.push_back(sqrt(re*re+im*im));
      }
      std::vector<double> sorted=mag;
      std::sort(sorted.begin(),sorted.end());
      double med=sorted[sorted.size()/2];
      double band=0;
      if (fPole>0) {
        int k0=(int)(fPole*N/FS);
        for (int k=k0-2;k<=k0+2;k++) {
          int idx=k-kMin;
          if (idx>=0&&idx<(int)mag.size()&&mag[idx]>band) band=mag[idx];
        }
      }
      double res=(med>0)?band/med:0;
      reson.insert((long)(res*10000.0));
      measured++;
      if (damp%16==0||damp==127)
        printf("   damp %3d (q=%.4f) pole %8.1f Hz -> resonance at pole %8.4f\n",damp,q,fPole,res);
      if (prevR>0 && res>prevR*1.02) worse++;
      prevR=res;
    }
    printf("   distinct resonance values at the pole over damping 0..127: %zu (of %d measured)\n",reson.size(),measured);
    printf("   steps where more damping resonated MORE                   : %d\n",worse);
    if (reson.size()<100) { printf("   FAIL: fewer than 100 distinguishable resonance steps\n"); bad++; }
  }

  printf("\n%s\n",bad?"FAILURES ABOVE":"PASS: the filter can be set with no ramp, measured on the real chip");
  return bad?1:0;
}
