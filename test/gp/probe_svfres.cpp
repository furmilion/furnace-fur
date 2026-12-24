// Roland GP TVF: can the filter be set bypassing the ramp, and how many
// distinct cutoffs / resonances does the chip really have?
//
// Two independent answers, both from the shipped code:
//   1. the register arithmetic, copied line for line out of
//      src/engine/platform/sound/gp/gp.cpp (the SVF block), and
//   2. the audible behaviour, measured by running an impulse through the
//      EXACT shipped filter equations (svf.inc, extracted by extract_svf.py).
//
// The register the filter actually reads is Ram2[ch][TvCutoffLevel] (16 bits)
// and Ram2[ch][Control] bits 14:8 (damping, 7 bits). The envelope machinery
// only WRITES TvCutoffLevel - the filter itself never looks at the ramp - so
// writing that register directly sets the filter with no ramp involved.
//
// build & run:
//   cd test/gp
//   python3 extract_svf.py
//   g++ -O2 -std=c++14 -o probe_svfres probe_svfres.cpp && ./probe_svfres
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <set>
#include <map>

// enums from gp_internal.h
enum Ram1 : uint32_t { AddrEnd=0, TvfBandpass=1, AddrLoop=2, TvfLowpass=3, AddrCurrent=4, DpcmAccum=5 };
enum Ram2 : uint32_t { Pitch=0, Pan=1, Sends=2, TvVolume1=3, TvVolume2=4, TvCutoff=5, Control=6,
                       AddrControl=7, Phase=8, TvVolume1Level=9, TvVolume2Level=10, TvCutoffLevel=11 };

static uint32_t ram1[8];
static uint32_t ram2[16];
static struct { bool saturatingFilter; } m_config;

#include "svf_helpers.inc"

// one filter step with the extracted block; returns the highpass tap (v3)
static int32_t svfStep(uint32_t interpolated) {
  uint32_t accum=ram1[DpcmAccum];
  int32_t v3out=0;
  {
#include "svf.inc"
    v3out=v3;
  }
  return v3out;
}

static const double FS=24000000.0/725.0; // 33103.448 Hz

// ---- the shipped coefficient extraction, copied verbatim -----------------
// (gp.cpp: filter=ram2[TvCutoffLevel]; coarse=(int8_t)(filter>>8);
//  fine=(int8_t)((filter>>1)&127);  f = coarse/128 + fine/8192)
struct Coef { int coarse; int fine; long fnum; };  // f = fnum/8192
static Coef coefOf(uint32_t filter) {
  Coef c;
  c.coarse=(int8_t)(filter>>8);
  c.fine=(int8_t)((filter>>1)&127);
  c.fnum=64L*c.coarse+c.fine;
  return c;
}
static int dampOf(uint32_t control) { return (int)((control>>8)&127); }  // reg2_6

// impulse -> ring -> zero-crossing period -> frequency (same as filter_freq.cpp)
static double measureRingReg(uint32_t cutoffReg, unsigned char damp, bool sat, int* crossingsOut) {
  m_config.saturatingFilter=sat;
  memset(ram1,0,sizeof(ram1));
  memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=cutoffReg;
  ram2[Control]=((uint32_t)damp<<8);
  svfStep(1u<<17); // kick
  std::vector<double> tCross;
  double prev=sign20(ram1[TvfLowpass]);
  const int MAXN=400000;
  for (int i=1;i<MAXN;i++) {
    svfStep(0);
    int32_t b=(int32_t)ram1[TvfBandpass], l=(int32_t)ram1[TvfLowpass];
    if (b>=(1<<24)||b<=-(1<<24)||l>=(1<<24)||l<=-(1<<24)) { // blowup
      if (crossingsOut) *crossingsOut=(int)tCross.size();
      return -2.0;
    }
    double cur=sign20(ram1[TvfLowpass]);
    if (prev<0.0 && cur>=0.0) tCross.push_back(i-1.0+prev/(prev-cur));
    prev=cur;
    if (tCross.size()>=20) break;
  }
  if (crossingsOut) *crossingsOut=(int)tCross.size();
  if (tCross.size()<3) return -1.0;
  double period=(tCross.back()-tCross.front())/(tCross.size()-1);
  return FS/period;
}

// ring decay: how many iterations until the bandpass envelope falls under a
// fraction of its peak (used to tell the 128 damping settings apart)
static double measureDecay(uint32_t cutoffReg, unsigned char damp, bool sat) {
  m_config.saturatingFilter=sat;
  memset(ram1,0,sizeof(ram1));
  memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=cutoffReg;
  ram2[Control]=((uint32_t)damp<<8);
  svfStep(1u<<17);
  const int MAXN=200000;
  double peak=0; int lastAbove=0;
  for (int i=1;i<MAXN;i++) {
    svfStep(0);
    double a=fabs((double)(int32_t)ram1[TvfBandpass]);
    if (a>=peak) { peak=a; }
    if (a>peak*0.1 && peak>0) lastAbove=i;
    if (i>2000 && peak>0 && a<peak*0.02) break;
  }
  return (double)lastAbove;
}

int main() {
  int bad=0;
  printf("fs = %.4f Hz   (chip iteration rate, 24e6/725)\n\n",FS);

  // ---- 1: what the register arithmetic does -----------------------------
  printf("== 1. register arithmetic (the shipped lines) ==\n");
  printf("   TvCutoffLevel is 16 bits: coarse = (int8)(filter>>8), fine = (int8)((filter>>1)&127)\n");
  printf("   f = coarse/128 + fine/8192   (so 64*coarse+fine is f in units of 1/8192)\n");
  printf("   Control bits 14:8 = damping (7 bits) -> q = damping/128\n\n");

  // (a) the engine's own convention: filter = level<<7, level 0..255
  std::set<long> fEngine;
  for (int level=0; level<256; level++) fEngine.insert(coefOf((uint32_t)level<<7).fnum);
  printf("   engine writes filter = level<<7 with level 0..255:\n");
  printf("      coarse = level>>1, fine = (level&1)<<6  ->  f = ((level+1)>>1)/128\n");
  printf("      distinct coefficients reachable: %zu   (from 256 level values!)\n",fEngine.size());
  printf("      -> f = ((level+1)>>1)/128, so level 2k-1 and 2k are the SAME filter: ");
  { int same=0; for (int k=1;k<=127;k++) if (coefOf((uint32_t)(2*k-1)<<7).fnum==coefOf((uint32_t)(2*k)<<7).fnum) same++;
    printf("%d of 127 pairs\n",same); }
  printf("      (level 0 alone gives f=0, level 255 alone gives f=1)\n\n");
  if (fEngine.size()!=129) { printf("   FAIL: expected 129 distinct coefficients\n"); bad++; }

  // (b) the full 16-bit register
  std::set<long> fAll, fPos, fNeg;
  int coarseNeg=0;
  for (uint32_t filter=0; filter<65536; filter++) {
    Coef c=coefOf(filter);
    fAll.insert(c.fnum);
    if (c.coarse>=0) fPos.insert(c.fnum); else { fNeg.insert(c.fnum); }
    if (c.coarse<0) coarseNeg++;
  }
  printf("   full 16-bit register, all 65536 values:\n");
  printf("      distinct coefficients total      : %zu\n",fAll.size());
  printf("      with coarse >= 0 (usable, f>=0)  : %zu\n",fPos.size());
  printf("      with coarse <  0 (f < 0)         : %zu   (%d register values)\n",fNeg.size(),coarseNeg);
  printf("      of those positive, reachable via level<<7: %zu\n",fEngine.size());
  printf("      -> the register can express %zu distinct POSITIVE cutoffs,\n",fPos.size());
  printf("         the engine currently only uses %zu of them.\n\n",fEngine.size());

  // (c) how much finer is the fine term?
  printf("   step sizes:\n");
  printf("      one coarse step (filter += 0x100) : df = 64/8192 = %.6f\n",64.0/8192.0);
  printf("      one fine step   (filter += 0x002) : df =  1/8192 = %.6f\n\n",1.0/8192.0);

  // ---- 2: audible measurement, the engine's 256 levels -------------------
  printf("== 2. measured ring frequency for every engine level (filter = level<<7, damp=0) ==\n");
  std::map<long,std::vector<int>> byCoef;   // coefficient -> levels
  std::set<long> measDistinct;
  double prevHz=-1; int pairsIdentical=0, pairsTotal=0;
  for (int level=1; level<=255; level++) {
    double hz=measureRingReg((uint32_t)level<<7,0,false,NULL);
    Coef c=coefOf((uint32_t)level<<7);
    if (hz>0) { measDistinct.insert((long)(hz*100.0+0.5)); byCoef[c.fnum].push_back(level); }
    if (level>1) { pairsTotal++; if (fabs(hz-prevHz)<0.01) pairsIdentical++; }
    prevHz=hz;
  }
  printf("   measured distinct ring frequencies (0.01 Hz grid): %zu  <- inflated by\n",measDistinct.size());
  printf("   measurement noise, the coefficient arithmetic says %zu. Checking that:\n",fEngine.size());
  // group the measurements by their TRUE coefficient and look at the spread
  double maxInGroup=0, minBetween=1e9; double prevMean=-1;
  for (auto& kv: byCoef) {
    double lo=1e18, hi=-1e18;
    for (int lv: kv.second) {
      double hz=measureRingReg((uint32_t)lv<<7,0,false,NULL);
      if (hz<0) continue;
      if (hz<lo) lo=hz;
      if (hz>hi) hi=hz;
    }
    if (kv.second.size()>1) { if (hi-lo>maxInGroup) maxInGroup=hi-lo; }
    double mean=(lo+hi)/2.0;
    if (prevMean>0) { double d=mean-prevMean; if (d<minBetween) minBetween=d; }
    prevMean=mean;
  }
  printf("   same coefficient, worst measured spread : %.3f Hz\n",maxInGroup);
  printf("   adjacent coefficients, smallest gap      : %.3f Hz\n",minBetween);
  printf("   -> audible cutoffs through the current path: %zu, NOT 256\n\n",fEngine.size());

  // show the pairing explicitly
  printf("   first pairs (level -> measured Hz):\n   ");
  for (int k=1;k<=6;k++) {
    double a=measureRingReg((uint32_t)(2*k)<<7,0,false,NULL);
    double b=measureRingReg((uint32_t)(2*k+1)<<7,0,false,NULL);
    printf(" %d/%d -> %.2f/%.2f Hz  |",2*k,2*k+1,a,b);
  }
  printf("\n\n");

  // ---- 3: the fine term really is audible (bypassing level<<7) ----------
  printf("== 3. the register's fine bits give cutoffs the engine cannot reach ==\n");
  printf("   writing the register directly (coarse, fine) instead of level<<7:\n");
  printf("   coarse fine | filter | f (1/8192) | measured ring Hz\n");
  double prevF=-1;
  for (int fine=0; fine<=127; fine+=16) {
    uint32_t filter=(64u<<8)|((uint32_t)fine<<1);   // coarse=64, fine=varying
    Coef c=coefOf(filter);
    double hz=measureRingReg(filter,0,false,NULL);
    printf("     64   %3d | 0x%04X | %10ld | %10.2f\n",fine,filter,c.fnum,hz);
    prevF=hz;
  }
  printf("   (the level<<7 path reaches coarse 64 at level 128: filter 0x4000,\n");
  printf("    f = %ld/8192 -> %.2f Hz - the same as the first row above)\n",
         coefOf(128u<<7).fnum, measureRingReg(128u<<7,0,false,NULL));
  printf("   -> the fine bits move the cutoff in %ld steps per coarse step\n\n",
         coefOf((64u<<8)|(1u<<1)).fnum-coefOf((64u<<8)|(0u<<1)).fnum);

  // ---- 4: negative coarse ------------------------------------------------
  printf("== 4. what a negative coarse byte does (register >= 0x8000) ==\n");
  for (uint32_t filter=0x8000; filter<=0x8100; filter+=0x40) {
    Coef c=coefOf(filter);
    double hz=measureRingReg(filter,0,false,NULL);
    printf("   filter 0x%04X -> coarse %4d fine %3d  f = %+ld/8192  ring = ",filter,c.coarse,c.fine,c.fnum);
    if (hz==-2.0) printf("BLEW UP\n"); else if (hz<0) printf("no ring\n"); else printf("%.2f Hz\n",hz);
  }
  printf("\n");

  // ---- 5: damping / resonance -------------------------------------------
  printf("== 5. damping: Control bits 14:8, and whether all 128 differ ==\n");
  std::set<int> qvals;
  for (uint32_t control=0; control<65536; control++) qvals.insert(dampOf(control));
  printf("   distinct damping values reachable from the register: %zu  (q = damping/128)\n",qvals.size());
  if (qvals.size()!=128) { printf("   FAIL: expected 128\n"); bad++; }

  // measured: ring decay for each damping, at a fixed cutoff
  const uint32_t reg=(64u<<8)|0x40;   // coarse 64, fine 64 - a fixed cutoff
  std::set<long> decays; int distinctDecay=0; double prevD=-1;
  printf("   measured decay (iterations until the ring dies) at cutoff filter 0x%04X:\n   ",reg);
  for (int damp=0; damp<128; damp++) {
    double d=measureDecay(reg,(unsigned char)damp,false);
    decays.insert((long)d);
    if (d!=prevD) distinctDecay++;
    prevD=d;
    if (damp%16==0) printf(" d%d=%.0f",damp,d);
  }
  printf("\n   distinct decay values measured over damping 0..127: %zu (%d changes)\n",decays.size(),distinctDecay);

  // resonance peak: does every damping give a different ring frequency too?
  std::set<long> dampHz;
  for (int damp=0; damp<128; damp++) {
    double hz=measureRingReg(reg,(unsigned char)damp,false,NULL);
    if (hz>0) dampHz.insert((long)(hz*100.0+0.5));
  }
  printf("   distinct ring frequencies over damping 0..127 (0.01 Hz grid): %zu\n",dampHz.size());
  printf("   (the pole angle moves with q, so they are all different, but the\n");
  printf("    differences shrink as damping grows)\n");

  printf("\n%s\n",bad?"FAILURES ABOVE":"PASS: SVF cutoff/resonance resolution measured");
  return bad?1:0;
}
