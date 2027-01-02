// Roland GP FCE-DPCM: the sample the encoder produces, measured on the real
// DivSample (not a re-implementation).
//
// Reported by the user (2026-12-24): "он в начале цикла добавляет лишний сэмпл,
// хотя не должен" - the encoder inserts one extra sample at the start of the
// loop and should not. This probe drives DivSample::convert() and reads the
// result back, which is exactly what the sample editor shows, so every part of
// the complaint is answered by measurement:
//
//   * does the sample get LONGER than the one that was given?
//   * does the waveform drawn at the loop start show an inserted sample?
//   * do the loop points move?
//   * does the stored loop still close (the Task-8 requirement)?
//
// build & run:
//   cd test/gp && ./build_probe_fcesample.sh && ./probe_fcesample
#include <cstdio>
#include <cstring>
#include <cmath>
#include <vector>
#include "sample.h"

static int fails=0;
static void check(bool ok,const char* what) {
  printf("  [%s] %s\n",ok?"ok":"FAIL",what);
  if (!ok) fails++;
}

static std::vector<short> saw(int n) {
  std::vector<short> v(n);
  for (int i=0;i<n;i++) v[i]=(short)(-32768+1028*i);
  return v;
}
static std::vector<short> sineN(int n,double periods,double amp) {
  std::vector<short> v(n);
  for (int i=0;i<n;i++) v[i]=(short)(amp*sin(2.0*M_PI*periods*i/n));
  return v;
}
static std::vector<short> constN(int n,short val) {
  std::vector<short> v(n,val);
  return v;
}

struct Out {
  unsigned int samples,deltaCount;
  int loopStart,loopEnd,layout;
  std::vector<short> decoded;
  std::vector<short> input;
};

static Out encode(const std::vector<short>& pcm,int L,int E) {
  DivSample s;
  int n=(int)pcm.size();
  s.initInternal(DIV_SAMPLE_DEPTH_16BIT,n);
  for (int i=0;i<n;i++) s.data16[i]=pcm[i];
  s.samples=n;
  s.loop=(L>=0);
  s.loopStart=L;
  s.loopEnd=E;
  s.centerRate=16744;
  Out o;
  o.input=pcm;
  s.convert(DIV_SAMPLE_DEPTH_FCE_DPCM,0xffffffff);
  o.samples=s.samples;
  o.loopStart=s.loopStart;
  o.loopEnd=s.loopEnd;
  o.layout=s.fceLayout;
  o.deltaCount=s.dataFCE?((unsigned)s.dataFCE[0]|((unsigned)s.dataFCE[1]<<8)|
                          ((unsigned)s.dataFCE[2]<<16)|((unsigned)s.dataFCE[3]<<24)):0;
  o.decoded.assign(s.samples,0);
  if (s.data16!=NULL) for (unsigned int i=0;i<s.samples;i++) o.decoded[i]=s.data16[i];
  return o;
}

const char* layoutName(int l) {
  if (l==2) return "SEAM";
  return "PLAIN";
}

// worst |decoded-input| over the whole sample, and at the loop start
static void waveErr(const Out& o,int& worst,int& worstAt,int& atLoopStart) {
  worst=0; worstAt=-1; atLoopStart=0;
  for (unsigned int i=0;i<o.samples && i<o.input.size();i++) {
    int e=(int)o.decoded[i]-(int)o.input[i];
    if (e<0) e=-e;
    if (e>worst) { worst=e; worstAt=(int)i; }
    if ((int)i==o.loopStart) atLoopStart=e;
  }
}

// the loop the CHIP actually plays, in stream coordinates, and its delta sums.
// PLAIN/LEAD: the sample's loop is [loopStart, loopEnd) shifted by `lead`.
// SEAM:       the loop proper is [loopStart+1, loopEnd] (the seam sits at
//             loopStart and the loop starts one position later).
static void loopSums(const Out& o,long long& plain,long long& folded,
                     int& sL,int& sE) {
  plain=0; folded=0;
  int lead=(o.layout==1)?1:0;
  if (o.layout==2) { sL=o.loopStart+1; sE=o.loopEnd+1; }
  else { sL=o.loopStart+lead; sE=o.loopEnd+lead; }
  if (o.loopStart<0) { sL=sE=0; return; }
  // stored stream: [u32 n][n deltas][nibbles]
  DivSample s;
  // re-encode is not available here, so read the deltas straight from the
  // sample we encoded - kept in o via a second encode is wasteful, so the
  // caller passes the sample in instead.
  (void)o;
}

int main() {
  printf("FCE-DPCM encoding, measured on the real DivSample.\n");
  printf("  samples    = what the sample editor shows\n");
  printf("  deltaCount = stored deltas\n");
  printf("  decoded    = the waveform the editor draws\n");
  printf("  layout     = PLAIN (nothing inserted at all) / SEAM (one sample\n");
  printf("               inserted at the loop start, used only when the loop\n");
  printf("               cannot close any other way - and even then the drawn\n");
  printf("               waveform skips it, so it is never visible)\n\n");

  struct Case { const char* name; std::vector<short> pcm; int L,E; };
  std::vector<Case> cs;
  // corr is computed per case: when it is 0 the loop already closes on its own
  // and nothing at all may be inserted.
  cs.push_back({"saw 64, loop 16..64",            saw(64),16,64});
  cs.push_back({"saw 64, loop 0..64",             saw(64),0,64});
  cs.push_back({"saw 64, loop 16..48",            saw(64),16,48});
  cs.push_back({"saw 64, no loop",                saw(64),-1,-1});
  cs.push_back({"saw 50, no loop",                saw(50),-1,-1});
  // loops that DO close on their own - the normal musical case
  cs.push_back({"sine 256 (4 periods), loop 0..256",   sineN(256,4,30000),0,256});
  cs.push_back({"sine 256 (4 periods), loop 64..192", sineN(256,4,30000),64,192});
  cs.push_back({"sine 256 (2 periods), loop 16..144", sineN(256,2,30000),16,144});
  cs.push_back({"sine 256 (4 periods), loop 32..224", sineN(256,4,30000),32,224});
  cs.push_back({"sine 64 (1 period),   loop 0..64",   sineN(64,1,30000),0,64});
  cs.push_back({"DC 12000, loop 16..64",              constN(64,12000),16,64});
  cs.push_back({"DC 12000, loop 0..64",               constN(64,12000),0,64});

  for (size_t c=0;c<cs.size();c++) {
    Case& q=cs[c];
    printf("== %s ==\n",q.name);
    Out o=encode(q.pcm,q.L,q.E);
    int worst,worstAt,atLS;
    waveErr(o,worst,worstAt,atLS);
    // how far the source is from closing the loop on its own (the same
    // quantity the encoder computes): corr == 0 means nothing has to be
    // inserted at all.
    int corr=0;
    if (q.L>=0 && q.E>=1 && q.E<=(int)q.pcm.size()) {
      int tE=(int)q.pcm[q.E-1];
      int tL=(q.L>=1)?(int)q.pcm[q.L-1]:0;
      corr=tE-tL;
    }
    printf("  input  : %d samples, loop %d..%d\n",(int)q.pcm.size(),q.L,q.E);
    printf("  encoded: samples=%u deltaCount=%u loop=%d..%d layout=%s\n",
           o.samples,o.deltaCount,o.loopStart,o.loopEnd,layoutName(o.layout));
    printf("  corr=%d  worst waveform error=%d at %d, at loopStart=%d\n",corr,worst,worstAt,atLS);
    check(o.samples==(unsigned int)q.pcm.size(),"the sample keeps its length");
    if (q.L>=0) {
      check(o.loopStart==q.L && o.loopEnd==q.E,"the loop points are unchanged");
      // the drawn waveform must be the one that was given - in particular there
      // must be no inserted sample and no spike at the loop start
      check(atLS<=512,"the waveform at the loop start is the input sample, not an inserted one");
      check(worst<=1024,"the whole drawn waveform is the input (DPCM noise only)");
      if (corr==0) {
        // this loop closes on its own: NOTHING may be inserted anywhere, and
        // the stream is exactly one delta per sample
        check(o.layout==0,"the loop closes on its own, so no seam sample is inserted");
        // one delta per sample; the only extras allowed are up to four
        // TRAILING padding deltas, which are never played (they only make sure
        // the chip's exponent-nibble lookup just past the loop's last position
        // lands inside our own stream) and never shown in the editor
        check(o.deltaCount>=(unsigned int)q.pcm.size() &&
              o.deltaCount<=(unsigned int)q.pcm.size()+4,
              "the stored stream is one delta per sample (+ at most 4 never-played padding)");
      }
    }
    printf("\n");
  }

  // ---- the loop must still close: the stored loop sums must be exactly 0 ----
  printf("== loop closure: the stored loop sums must be exactly 0 ==\n");
  {
    struct { const char* what; std::vector<short> pcm; int L,E; } lc[]={
      {"saw 64, loop 16..64",              saw(64),16,64},
      {"saw 64, loop 0..64",               saw(64),0,64},
      {"saw 64, loop 16..48",              saw(64),16,48},
      {"sine 256 (4 per), loop 0..256",    sineN(256,4,30000),0,256},
      {"sine 256 (4 per), loop 64..192",   sineN(256,4,30000),64,192},
      {"sine 256 (2 per), loop 16..144",   sineN(256,2,30000),16,144},
      {"sine 64 (1 per), loop 0..64",      sineN(64,1,30000),0,64},
      {"DC 12000, loop 16..64",            constN(64,12000),16,64},
      {"DC 12000, loop 0..64",             constN(64,12000),0,64},
    };
    for (int k=0;k<9;k++) {
      DivSample s;
      int n=(int)lc[k].pcm.size();
      s.initInternal(DIV_SAMPLE_DEPTH_16BIT,n);
      for (int i=0;i<n;i++) s.data16[i]=lc[k].pcm[i];
      s.samples=n; s.loop=true; s.loopStart=lc[k].L; s.loopEnd=lc[k].E; s.centerRate=16744;
      s.convert(DIV_SAMPLE_DEPTH_FCE_DPCM,0xffffffff);
      unsigned int dn=s.dataFCE?((unsigned)s.dataFCE[0]|((unsigned)s.dataFCE[1]<<8)|
                                ((unsigned)s.dataFCE[2]<<16)|((unsigned)s.dataFCE[3]<<24)):0;
      const signed char* d=(const signed char*)(s.dataFCE+4);
      const unsigned char* nib=s.dataFCE+4+dn;
      // the loop region in STREAM coordinates, per the layout the sample kept
      int lead=(s.fceLayout==1)?1:0;
      int sL,sE;
      if (s.fceLayout==2) { sL=s.loopStart+1; sE=s.loopEnd+1; }
      else { sL=s.loopStart+lead; sE=s.loopEnd+lead; }
      long long sum=0,csum=0;
      for (int i=sL;i<sE && i<(int)dn;i++) {
        int nb=nib[i>>4]&15;
        int sc=(nb==15)?1:((nb>10)?(1<<11):(1<<(nb+1)));
        long long dd=(long long)d[i]*sc;
        sum+=dd; csum+=((dd>>1)+(dd&1));
      }
      printf("  %-30s layout=%-5s stream loop [%d..%d) sums plain=%lld chipfolded=%lld\n",
             lc[k].what,layoutName(s.fceLayout),sL,sE,sum,csum);
      check(sum==0,"the stored loop delta sum is exactly 0");
      check(csum==0,"the chip's folded loop sum is exactly 0");
    }
  }

  printf("\n%s\n",fails?"FAILURES ABOVE":"PASS: the FCE-DPCM encoder keeps the sample intact and closes the loop");
  return fails?1:0;
}
