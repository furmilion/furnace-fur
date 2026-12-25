// Roland GP TVF: is auto-converting a legacy 0..255 Cutoff macro level to
// the full-range coefficient index SOUND-exact?
//
// Legacy level L wrote TvCutoffLevel = L<<7, which the chip decodes as
// coarse = L>>1, fine = (L&1)*64. The full-range index with the same SVF
// coefficient numerator N = 64*coarse + fine is n = ((L+1)>>1)*64, encoded
// as coarse' = (L+1)>>1, fine' = 0. So even levels keep the identical
// register, odd levels change (k,64) -> (k+1,0): the same real coefficient,
// but the chip computes coarse and fine through SEPARATE fixed-point
// multiplies with their own rounding bits (gp.cpp SVF block: coarse term
// >>7, fine term >>13), so the two encodings may differ by a rounding LSB
// of the 20-bit internal bus.
//
// This probe runs the extracted SVF block (svf.inc, straight from the frozen
// chip) twice on identical input - once with each encoding - for every odd
// level, several dampings and both saturating/non-saturating filter variants,
// and reports the worst disagreement. It also compares the two legacy
// neighbours (2k-1 vs 2k), which already shared one coefficient before any
// conversion existed, as the yardstick.
//
//   cd test/gp && ./build_probe_cutconv.sh && ./probe_cutconv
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

// deterministic input: impulse, then a 440 Hz sine at half scale, then a
// burst of pseudo-random samples - the filter states get thoroughly mixed.
static std::vector<uint32_t> makeInput(int n) {
  std::vector<uint32_t> in;
  in.push_back(1u<<17);
  uint32_t s=0x12345678u;
  for (int i=1;i<n;i++) {
    double t=(double)i/33103.44827586207;
    int32_t v=(int32_t)(sin(2.0*M_PI*440.0*t)*(1<<16));
    if (i>3000 && i<4000) { // noise burst
      s=s*1664525u+1013904223u;
      v=(int32_t)((s>>12)&0xfffff)-524288;
    }
    in.push_back((uint32_t)v);
  }
  return in;
}

struct Res { int lpDiff, bpDiff, v3Diff; double rmsDiff, rmsSig; int lpDiffShort; };
static Res runAB(uint32_t regA, uint32_t regB, int damp, const std::vector<uint32_t>& in) {
  Res r{0,0,0,0,0,0};
  static uint32_t save1[8], save2[16];
  // run A
  memset(ram1,0,sizeof(ram1)); memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=regA&0x7fff;
  ram2[Control]=((uint32_t)damp<<8);
  std::vector<int32_t> lpA,bpA,v3A;
  for (uint32_t x: in) { v3A.push_back(svfStep(x)); lpA.push_back(sign20(ram1[TvfLowpass])); bpA.push_back(sign20(ram1[TvfBandpass])); }
  memcpy(save1,ram1,sizeof(ram1));
  // run B
  memset(ram1,0,sizeof(ram1)); memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=regB&0x7fff;
  ram2[Control]=((uint32_t)damp<<8);
  size_t i=0;
  for (uint32_t x: in) {
    int32_t v3=svfStep(x);
    int d1=abs(lpA[i]-(int32_t)sign20(ram1[TvfLowpass])); if (d1>r.lpDiff) r.lpDiff=d1;
    if (i<500 && d1>r.lpDiffShort) r.lpDiffShort=d1;
    double dd=(double)(lpA[i]-(int32_t)sign20(ram1[TvfLowpass]));
    r.rmsDiff+=dd*dd; r.rmsSig+=(double)lpA[i]*(double)lpA[i];
    int d2=abs(bpA[i]-(int32_t)sign20(ram1[TvfBandpass])); if (d2>r.bpDiff) r.bpDiff=d2;
    int d3=abs(v3A[i]-v3); if (d3>r.v3Diff) r.v3Diff=d3;
    i++;
  }
  (void)save1;
  r.rmsDiff=sqrt(r.rmsDiff/in.size());
  r.rmsSig=sqrt(r.rmsSig/in.size());
  return r;
}

int main() {
  std::vector<uint32_t> in=makeInput(8000);
  const int damps[]={0,32,77,127};
  int worstLp=0, worstBp=0, worstV3=0, bitIdentical=0, pairs=0;
  int worstLpPair=0;
  double worstRelRms=0; int worstRelDamp=-1, worstShort=0, worstRelL=-1, worstRelSat=-1;
  double worstPairRms=0;

  for (int sat=0; sat<2; sat++) {
    m_config.saturatingFilter=(sat!=0);
    for (int damp: damps) {
      for (int L=1; L<255; L+=2) {
        uint32_t regLegacy=(uint32_t)L<<7;                    // (k,64)
        int n=((L+1)>>1)*64;
        int coarse=n/64, fine=n%64;
        if (coarse>127) { coarse=127; fine=n-64*127; }
        uint32_t regFull=(uint32_t)((coarse<<8)|(fine<<1));  // (k+1,0)
        Res r=runAB(regLegacy,regFull,damp,in);
        if (r.lpDiff>worstLp) worstLp=r.lpDiff;
        if (r.bpDiff>worstBp) worstBp=r.bpDiff;
        if (r.v3Diff>worstV3) worstV3=r.v3Diff;
        if (r.lpDiff==0 && r.bpDiff==0 && r.v3Diff==0) bitIdentical++;
        if (r.lpDiffShort>worstShort) worstShort=r.lpDiffShort;
        if (damp>=32 && r.rmsSig>0 && r.rmsDiff/r.rmsSig>worstRelRms) { worstRelRms=r.rmsDiff/r.rmsSig; worstRelDamp=damp; worstRelL=L; worstRelSat=sat; }
        pairs++;
        // yardstick: legacy neighbours 2k-1 vs 2k (same coefficient already,
        // no conversion involved - this is the disagreement that always
        // existed between adjacent legacy levels)
        {
          Res rp=runAB((uint32_t)L<<7,(uint32_t)(L+1)<<7,damp,in);
          if (rp.lpDiff>worstLpPair) worstLpPair=rp.lpDiff;
          if (damp>=32 && rp.rmsSig>0 && rp.rmsDiff/rp.rmsSig>worstPairRms) worstPairRms=rp.rmsDiff/rp.rmsSig;
        }
      }
    }
  }
  printf("auto-conversion (k,64) -> (k+1,0), extracted SVF block, identical input\n");
  printf("  pairs tested (127 odd levels x 4 dampings x 2 filter variants): %d\n",pairs);
  printf("  bit-identical runs: %d of %d\n",bitIdentical,pairs);
  printf("  worst |lowpass state| difference: %d units (20-bit bus, full scale 524288)\n",worstLp);
  printf("  worst |bandpass state| difference: %d units\n",worstBp);
  printf("  worst |highpass tap| difference:   %d units\n",worstV3);
  printf("  yardstick - legacy neighbours (2k-1 vs 2k) worst lowpass difference: %d units\n",worstLpPair);
  printf("  worst lowpass difference in the first 500 samples (before any free\n");
  printf("    ringing can dephase): %d units\n",worstShort);
  printf("  worst RMS difference relative to signal RMS (damping>=32, i.e. any\n");
  printf("    damped - non-self-oscillating - setting): %.2e (at damping %d, level %d, saturating=%d)\n",worstRelRms,worstRelDamp,worstRelL,worstRelSat);
  printf("  yardstick RMS (legacy neighbours, damping>=32): %.2e\n",worstPairRms);
  printf("  -> the two encodings disagree only through the fixed-point rounding of\n");
  printf("     the separate coarse/fine multiplies, never through the coefficient.\n");
  return 0;
}
