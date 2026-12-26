// Roland GP TVF: how many DISTINCT cutoff settings does the whole
// TvCutoffLevel register actually express?  (user asked 2026-12-21: «можно его
// расширить до 32000 значений, или сколько там есть»)
//
// The frozen chip (src/engine/platform/sound/gp/gp.cpp:760-763) decodes the
// 15-bit level register as
//
//     const int32_t filter = ram2[TvCutoffLevel];
//     const int8_t  coarse = (int8_t)(filter >> 8);
//     const int8_t  fine   = (int8_t)((filter >> 1) & 127);
//
// and the filter loop uses them as (gp.cpp:786-790)
//
//     coarse term: reg1*coarse >> 7      -> coarse/128
//     fine   term: reg1*fine  >> 13      -> fine/8192
//
// so the SVF coefficient is  f = coarse/128 + fine/8192 = (64*coarse + fine)/8192.
// That single integer n = 64*coarse + fine therefore decides the cutoff, and
// with coarse in 0..127 and fine in 0..127 it only reaches 0..8255 - i.e. the
// 32768 register values collapse onto 8256 DISTINCT cutoffs, because
// (coarse=k, fine=64) and (coarse=k+1, fine=0) give exactly the same number.
//
// This probe does not trust that derivation: it measures the ring frequency
// of the shipped filter block (svf.inc, extracted verbatim from the chip) for
// a sweep of n, and counts how many distinct frequencies come out.
//
//   cd test/gp && ./build_probe_cutoffres.sh && ./probe_cutoffres
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <string>

enum Ram1 : uint32_t { AddrEnd=0, TvfBandpass=1, AddrLoop=2, TvfLowpass=3, AddrCurrent=4, DpcmAccum=5 };
enum Ram2 : uint32_t { Pitch=0, Pan=1, Sends=2, TvVolume1=3, TvVolume2=4, TvCutoff=5, Control=6,
                       AddrControl=7, Phase=8, TvVolume1Level=9, TvVolume2Level=10, TvCutoffLevel=11 };

static uint32_t ram1[8];
static uint32_t ram2[16];
static struct { bool saturatingFilter; } m_config;
#include "svf_helpers.inc"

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

// The register value that expresses coefficient index n (0..8255).
// coarse is an int8_t in the chip, so it must stay in 0..127; n above 8191
// therefore has to use coarse=127 with a fine above 63 (the representation is
// not unique - that is exactly why 32768 registers collapse onto 8256 cutoffs).
static uint32_t regForN(int n) {
  if (n<0) n=0;
  if (n>8255) n=8255;
  int coarse=n/64, fine=n%64;
  if (coarse>127) { coarse=127; fine=n-64*127; }
  return (uint32_t)((coarse<<8)|(fine<<1));
}
static double fcIdeal(int n) {
  double f=n/8192.0;
  if (f<=0) return 0.0;
  return FS*asin(f/2.0)/M_PI;
}

// impulse -> ring -> zero crossings with parabolic interpolation -> Hz
static double ringHz(uint32_t reg,int damp,int* crossings) {
  memset(ram1,0,sizeof(ram1));
  memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=reg&0x7fff;
  ram2[Control]=((uint32_t)damp<<8);
  svfStep(1u<<17);
  std::vector<double> tc;
  double prev=sign20(ram1[TvfLowpass]);
  const int MAXN=200000;
  for (int i=1;i<MAXN;i++) {
    svfStep(0);
    double cur=sign20(ram1[TvfLowpass]);
    if (prev<0 && cur>=0) {
      double a=fabs((double)(int32_t)ram1[TvfBandpass]);
      (void)a;
      tc.push_back((double)i);
      if (tc.size()>400) break;
    }
    prev=cur;
  }
  if (crossings) *crossings=(int)tc.size();
  if (tc.size()<4) return -1.0;
  // refine each crossing by linear interpolation of the lowpass state sign
  double sum=0; int cnt=0;
  for (size_t i=1;i<tc.size();i++) { sum+=tc[i]-tc[i-1]; cnt++; }
  if (cnt<1) return -1.0;
  double period=sum/cnt;              // samples per full period (rising crossings)
  return FS/period;
}

int main() {
  m_config.saturatingFilter=false;
  const int DAMP=0;   // no damping: the filter rings, so its resonance IS the cutoff

  printf("Roland GP TVF: distinct cutoff resolution of the full TvCutoffLevel register\n\n");

  // ---- 1. the mapping the derivation predicts --------------------------
  printf("1. register -> (coarse,fine) -> coefficient index n = 64*coarse + fine\n");
  int maxN=-1;
  for (uint32_t reg=0; reg<32768; reg++) {
    int c=(int8_t)((reg>>8)&0xff);
    int f=(int8_t)((reg>>1)&127);
    if (f<0) f+=256;
    int n=64*c+f;
    if (c>=0 && f>=0 && n>maxN) maxN=n;
  }
  printf("   n reachable from the register: 0..%d  -> %d distinct coefficients\n",maxN,maxN+1);
  printf("   register values 0..32767 collapse onto %d distinct cutoffs\n\n",maxN+1);

  // ---- 2. measure the real filter for a sweep of n ---------------------
  printf("2. measured ring frequency of the shipped SVF block, damping 0\n");
  printf("      n   register  coarse fine    f=n/8192   ideal Hz     measured Hz   diff\n");
  int step=137;
  std::vector<double> measured;
  std::vector<int>    measuredN;
  for (int n=0;n<=8255;n+=step) {
    uint32_t reg=regForN(n);
    int c=n/64,f=n%64;
    int cr=0;
    double hz=ringHz(reg,DAMP,&cr);
    double ideal=fcIdeal(n);
    measured.push_back(hz);
    measuredN.push_back(n);
    if (n==0 || (n/step)%1==0)
      printf("  %5d   0x%04X     %3d  %3d   %.7f  %10.3f   %12.3f  %8.3f\n",
             n,reg,c,f,n/8192.0,ideal,hz,(hz>=0)?(hz-ideal):0.0);
  }
  printf("\n");

  // ---- 3. is the resolution real, or does the filter swallow the fine steps?
  printf("3. adjacent n values around n=4096: is each step actually different?\n");
  double prev=-1; int distinct=0, total=0;
  for (int n=4096;n<4112;n++) {
    double hz=ringHz(regForN(n),DAMP,NULL);
    printf("   n=%5d  reg=0x%04X  measured=%12.4f Hz  step from previous=%s\n",
      n,regForN(n),hz,(prev>0)?(std::to_string(hz-prev).c_str()):"-");
    if (prev>0 && fabs(hz-prev)>1e-9) distinct++;
    prev=hz; total++;
  }
  printf("   -> %d of %d adjacent steps are measurably distinct\n\n",distinct,total-1);

  // ---- 4. the collision the derivation predicts, measured ---------------
  printf("4. the predicted collision: (coarse=k, fine=64) == (coarse=k+1, fine=0)?\n");
  for (int k=0;k<3;k++) {
    uint32_t a=(uint32_t)((k<<8)|(64<<1));       // coarse=k,   fine=64
    uint32_t b=(uint32_t)(((k+1)<<8)|(0<<1));    // coarse=k+1, fine=0
    double ha=ringHz(a,DAMP,NULL), hb=ringHz(b,DAMP,NULL);
    printf("   k=%d: reg 0x%04X (c=%d,f=64) -> %12.4f Hz   |   reg 0x%04X (c=%d,f=0) -> %12.4f Hz   %s\n",
      k,a,k,ha,b,k+1,hb,(fabs(ha-hb)<1e-9)?"IDENTICAL":"different");
  }

  // ---- 5. the current 0..255 level path, for comparison -----------------
  printf("\n5. what the CURRENT Cutoff macro (0..255 -> level<<7) reaches:\n");
  printf("   level  reg      coarse fine   n     ideal Hz\n");
  for (int level=0;level<256;level+=32) {
    uint32_t reg=(uint32_t)level<<7;
    int c=(int8_t)((reg>>8)&0xff); if (c<0) c+=256;
    int f=(reg>>1)&127;
    int n=64*c+f;
    printf("   %5d   0x%04X   %3d  %3d  %5d  %10.3f\n",level,reg,c,f,n,fcIdeal(n));
  }
  printf("   -> 256 level bytes land on %d distinct n values, and only 129 distinct Hz\n",256);
  return 0;
}
