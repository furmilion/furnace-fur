// Speed remap unit test for the Roland GP envelope editor.
// Extracts the shipped GUI speed machinery verbatim (speed.inc via
// extract_speed.py) and verifies the (Type x Speed) decomposition of the
// exponential branch: family = clock tap (F..B), speed = xB..xF,x0..xA
// (slowest..fastest), 0..175 linear limit, and shape-toggle settle-time
// matching.
//
// build & run:
//   cd test/gp
//   python3 extract_speed.py
//   g++ -O2 -std=c++14 -Wall -o test_speed test_speed.cpp && ./test_speed
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "speed.inc"

static int fail=0;
#define CHECK(cond,msg,...) do { \
  if (!(cond)) { fail++; printf("FAIL: " msg "\n",##__VA_ARGS__); } \
} while (0)

int main() {
  gpBuildSpeedTables();

  // -- 1. nibble order within a family: xB..xF, x0..xA (slowest -> fastest)
  static const int wantNib[16]={0xb,0xc,0xd,0xe,0xf,0,1,2,3,4,5,6,7,8,9,0xa};
  for (int s=0;s<16;s++) {
    unsigned char b=gpExpByte(0,s); // family F
    CHECK((b&15)==wantNib[s],"speed %d -> nibble %X, want %X",s,b&15,wantNib[s]);
  }

  // -- 2. family map: 0=F (128 frames) .. 4=B (every frame)
  CHECK(gpExpFamilyIdx(0xf0)==0 && gpExpFamilyIdx(0xe0)==1 &&
        gpExpFamilyIdx(0xd0)==2 && gpExpFamilyIdx(0xc0)==3 &&
        gpExpFamilyIdx(0xb0)==4,"family idx F..B");
  CHECK(gpExpSpeedIdx(0xbb)==0 && gpExpSpeedIdx(0xbf)==4 &&
        gpExpSpeedIdx(0xb5)==10 && gpExpSpeedIdx(0xba)==15,"speed idx xB..xA");

  // -- 3. round-trips over the whole exponential grid
  for (int fam=0;fam<5;fam++) {
    for (int spd=0;spd<16;spd++) {
      unsigned char b=gpExpByte(fam,spd);
      CHECK(b>=0xb0 && b<=0xff,"byte %02X out of range",b);
      CHECK(gpExpFamilyIdx(b)==fam,"family round-trip %02X -> %d",b,gpExpFamilyIdx(b));
      CHECK(gpExpSpeedIdx(b)==spd,"speed round-trip %02X -> %d",b,gpExpSpeedIdx(b));
    }
  }
  // clamping
  CHECK(gpExpByte(-2,-2)==0xfb && gpExpByte(9,99)==0xba,"clamp");

  // -- 4. within a family the slider runs slowest -> fastest
  for (int fam=0;fam<5;fam++) {
    for (int s=0;s<15;s++) {
      int slow=gpSpeedAll[gpExpByte(fam,s)], fast=gpSpeedAll[gpExpByte(fam,s+1)];
      CHECK(slow>=fast,"family %d not monotonic at speed %d (%d < %d)",fam,s,slow,fast);
    }
  }

  // -- 5. across families at equal speed: F slowest .. B fastest, ratios
  //       1:4:16:64:128 (B:C:D:E:F) away from the quantized instant end
  for (int s=0;s<11;s++) {
    int b=gpSpeedAll[gpExpByte(4,s)], c=gpSpeedAll[gpExpByte(3,s)];
    int d=gpSpeedAll[gpExpByte(2,s)], e=gpSpeedAll[gpExpByte(1,s)];
    int f=gpSpeedAll[gpExpByte(0,s)];
    CHECK(f>=e && e>=d && d>=c && c>=b,"family order at speed %d",s);
    if (b>=64) {
      CHECK(fabs((double)c/b-4.0)<0.5,"C/B at %d = %.2f",s,(double)c/b);
      CHECK(fabs((double)d/b-16.0)<1.5,"D/B at %d = %.2f",s,(double)d/b);
      CHECK(fabs((double)e/b-64.0)<5.0,"E/B at %d = %.2f",s,(double)e/b);
      CHECK(fabs((double)f/b-128.0)<10.0,"F/B at %d = %.2f",s,(double)f/b);
    }
  }

  // -- 6. linear slider 0..175 = the raw byte; only 0x00 freezes
  for (int r=0;r<=175;r++) {
    CHECK(gpSpeedAll[r]==(gpRampIters(0,255,(unsigned char)r)<0?0x3fffffff:gpRampIters(0,255,(unsigned char)r)),
          "gpSpeedAll[%02X] mismatch",r);
  }
  CHECK(gpRampIters(0,255,0x00)==-1,"rate 0x00 must freeze");

  // -- 7. known chip facts
  CHECK(gpSpeedAll[0xba]==1,"0xBA fastest = %d iters",gpSpeedAll[0xba]);
  CHECK(gpSpeedAll[0xfb]>gpSpeedAll[0xff],"0xFB slower than 0xFF");

  // -- 8. shape toggle: lands in the other branch, log-time optimal
  const unsigned char probes[]={0x00,0x10,0x40,0x70,0xa0,0xaf,0xb5,0xba,0xd3,0xe8,0xfb,0xff};
  for (unsigned char r: probes) {
    for (int to=0;to<2;to++) {
      unsigned char m=gpSpeedMatch(r,to!=0);
      CHECK((m>=0xb0)==(to!=0),"match %02X -> %02X wrong branch",r,m);
      double want=log((double)gpSpeedAll[r]+1.0);
      double dm=fabs(log((double)gpSpeedAll[m]+1.0)-want);
      double best=1e300;
      for (int i=0;i<256;i++) {
        if ((i>=0xb0)==(to!=0)) {
          double d=fabs(log((double)gpSpeedAll[i]+1.0)-want);
          if (d<best) best=d;
        }
      }
      CHECK(dm<=best+1e-9,"match %02X -> %02X not optimal (%f > %f)",r,m,dm,best);
    }
  }

  // -- report: the family x speed table in slider coordinates
  printf("\nsettle times, family (rows F..B) x speed (0=xB .. 15=xA):\n    ");
  for (int s=0;s<16;s++) printf(" %5d",s);
  printf("\n");
  for (int fam=0;fam<5;fam++) {
    printf("  %c:","FEDCB"[fam]);
    for (int s=0;s<16;s++) {
      char cap[32];
      gpFormatMs(cap,sizeof(cap),gpRampMs(0,255,gpExpByte(fam,s)));
      printf(" %-5s",cap);
    }
    printf("\n");
  }
  printf("\nPASS (%d failures)\n",fail);
  return fail?1:0;
}
