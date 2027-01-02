// Roland GP TVF (state-variable filter) range measurement.
//
// Uses the exact shipped filter equations (svf.inc, extracted from
// src/engine/platform/sound/gp/) to measure the cutoff/resonance frequency
// the editor should display for a given envelope level:
//   - impulse excitation, ring period from zero crossings (parabolic fit),
//   - compared against fc = fs*asin(g/2)/pi (g = ((level+1)>>1)/128, fs = 24e6/725)
//     and the exact pole angle including damping q = damp/128.
//
// build & run:
//   cd test/gp
//   python3 extract_svf.py
//   g++ -O2 -std=c++14 -o filter_freq filter_freq.cpp && ./filter_freq
#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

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

// impulse -> ring -> zero-crossing period -> frequency; -1 = did not ring,
// -2 = states blew up
static double measureRing(unsigned char level, unsigned char damp, bool sat, int* crossingsOut) {
  m_config.saturatingFilter=sat;
  memset(ram1,0,sizeof(ram1));
  memset(ram2,0,sizeof(ram2));
  ram2[TvCutoffLevel]=(uint32_t)level<<7;
  ram2[Control]=((uint32_t)damp<<8);

  svfStep(1u<<17); // kick
  std::vector<double> tCross;
  double prev=sign20(ram1[TvfLowpass]);
  const int MAXN=200000;
  for (int i=1;i<MAXN;i++) {
    svfStep(0);
    int32_t b=(int32_t)ram1[TvfBandpass], l=(int32_t)ram1[TvfLowpass];
    if (b>=(1<<24)||b<=-(1<<24)||l>=(1<<24)||l<=-(1<<24)) { // blowup
      if (crossingsOut) *crossingsOut=(int)tCross.size();
      return -2.0;
    }
    double cur=sign20(ram1[TvfLowpass]);
    if (prev<0.0 && cur>=0.0) { // upward crossing at sub-sample i
      tCross.push_back(i-1.0+prev/(prev-cur));
    }
    prev=cur;
    if (tCross.size()>=20) break;
  }
  if (crossingsOut) *crossingsOut=(int)tCross.size();
  if (tCross.size()<3) return -1.0;
  // period from first/last crossing (average over the observed cycles)
  double period=(tCross.back()-tCross.front())/(tCross.size()-1);
  return FS/period;
}

static double fcQ0(unsigned char level) {
  double g=((level+1)>>1)/128.0; // SVF coefficient f
  if (g>2.0) g=2.0;
  return FS*asin(g/2.0)/M_PI;
}

static double fcPole(unsigned char level, unsigned char damp) {
  double g=level/256.0, q=damp/128.0;
  double r2=1.0-g*q;
  if (r2<=0) return -1;
  double c=(2.0-g*g-g*q)/(2.0*sqrt(r2));
  if (c<-1.0||c>1.0) return -1;
  return FS*acos(c)/(2.0*M_PI);
}

static const char* fmtHz(double hz, char* buf) {
  if (hz<0) return "n/a";
  if (hz<1000) snprintf(buf,32,"%.0f Hz",hz);
  else if (hz<10000) snprintf(buf,32,"%.2f kHz",hz/1000);
  else snprintf(buf,32,"%.1f kHz",hz/1000);
  return buf;
}

int main() {
  printf("fs = %.4f Hz\n",FS);

  FILE* f=fopen("filter_freq.csv","w");
  fprintf(f,"level,damp,sat,ring_hz,crossings,f_q0_hz,f_pole_hz\n");

  // ---- full level sweep at damp=0, both silicon variants ------------------
  printf("\ndamp=0 sweep (ring frequency vs fc = fs*asin(g/2)/pi, g = ((level+1)>>1)/128):\n");
  printf("  lvl |  ring_mkI  ring_mkII   formula   err%%\n");
  double worst=0; int worstLv=0;
  for (int level=1;level<=255;level++) {
    int c0=0,c1=0;
    double r0=measureRing((unsigned char)level,0,false,&c0);
    double r1=measureRing((unsigned char)level,0,true,&c1);
    double q0=fcQ0((unsigned char)level);
    fprintf(f,"%d,0,0,%.1f,%d,%.1f,%.1f\n",level,r0,c0,q0,q0);
    fprintf(f,"%d,0,1,%.1f,%d,%.1f,%.1f\n",level,r1,c1,q0,q0);
    double ref=(r0>0)?r0:r1;
    if (ref>0&&level<=200) {
      double err=fabs(ref-q0)/q0*100.0;
      if (err>worst) { worst=err; worstLv=level; }
    }
    if (level%16==0||level==1||level==255) {
      char b0[32],b1[32],b2[32];
      printf("  %3d | %9s %9s %9s   %.2f\n",level,fmtHz(r0,b0),fmtHz(r1,b1),fmtHz(q0,b2),
             ref>0?fabs(ref-q0)/q0*100.0:-1.0);
    }
  }
  printf("worst ring-vs-formula error (levels 1..200) = %.2f%% at level %d\n",worst,worstLv);

  // ---- damping grid ------------------------------------------------------
  printf("\ndamping sweep (ring Hz vs pole-angle formula with q = damp/128):\n");
  printf("  lvl damp |   ring_mkI   ring_mkII   pole(q)  q0_formula\n");
  const int levels[]={8,16,32,64,96,128,192};
  const int damps[]={0,32,64,77,96,127};
  double worstPole=0;
  for (int lv: levels) {
    for (int dp: damps) {
      int c=0;
      double r=measureRing((unsigned char)lv,(unsigned char)dp,false,&c);
      double rs=measureRing((unsigned char)lv,(unsigned char)dp,true,NULL);
      double fp=fcPole((unsigned char)lv,(unsigned char)dp);
      double q0=fcQ0((unsigned char)lv);
      fprintf(f,"%d,%d,0,%.1f,%d,%.1f,%.1f\n",lv,dp,r,c,q0,fp);
      if (r>0&&fp>0) {
        double err=fabs(r-fp)/fp*100.0;
        if (err>worstPole) worstPole=err;
      }
      char b0[32],b1[32],b2[32],b3[32];
      printf("  %3d  %3d | %10s %10s %9s %9s\n",lv,dp,fmtHz(r,b0),fmtHz(rs,b1),fmtHz(fp,b2),fmtHz(q0,b3));
    }
  }
  printf("worst ring-vs-pole(q) error = %.2f%%\n",worstPole);
  fclose(f);
  printf("\nwrote filter_freq.csv\n");
  return 0;
}
