// Speed remap unit test for the Roland GP envelope editor.
// Extracts the shipped GUI speed machinery verbatim (speed.inc via
// extract_speed.py) and verifies: sorted slow->fast exponential table, rank
// round-trips, dynamic slider limits (0..175 linear / 0..79 exponential) and
// shape-toggle settle-time matching.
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

  // -- 1. every exponential byte appears exactly once, slowest -> fastest
  int seen[256];
  memset(seen,0,sizeof(seen));
  for (int i=0;i<80;i++) {
    unsigned char b=gpExpSort[i];
    CHECK(b>=0xb0 && b<=0xff,"gpExpSort[%d]=%02X out of range",i,b);
    seen[b]++;
  }
  for (int b=0xb0;b<=0xff;b++) CHECK(seen[b]==1,"byte %02X appears %d times",b,seen[b]);

  // -- 2. sorted order is non-increasing in measured time (slowest first),
  //       ties broken by descending raw byte (canonical 0xBA lands at the
  //       fastest end)
  for (int i=0;i<79;i++) {
    int a=gpSpeedAll[gpExpSort[i]], c=gpSpeedAll[gpExpSort[i+1]];
    CHECK(a>=c,"rank %d: %02X (%d iters) faster than %02X (%d iters)",i,gpExpSort[i],a,gpExpSort[i+1],c);
    if (a==c) CHECK(gpExpSort[i]>gpExpSort[i+1],"tie not raw-descending at %d",i);
  }

  // -- 3. known chip facts pin the table ends: 0xBA fastest (1 iter),
  //       0xFB slowest exponential; only 0x00 freezes
  CHECK(gpSpeedAll[0xba]==1,"0xBA fastest = %d iters",gpSpeedAll[0xba]);
  CHECK(gpExpSort[0]==0xfb,"slowest exp is %02X not 0xFB",gpExpSort[0]);
  CHECK(gpExpSort[79]==0xba,"fastest exp is %02X not 0xBA",gpExpSort[79]);
  CHECK(gpRampIters(0,255,0x00)==-1,"rate 0x00 must freeze");

  // -- 4. slider round-trips over the full raw range
  for (int r=0;r<256;r++) {
    unsigned char raw=(unsigned char)r;
    bool exp=(r>=0xb0);
    int disp=gpSpeedDisp(raw);
    CHECK(disp>=0 && disp<=(exp?79:175),"disp %d out of %s range for %02X",disp,exp?"exp":"lin",raw);
    CHECK(gpSpeedByte(disp,exp)==raw,"round-trip %02X -> %d -> %02X",raw,disp,gpSpeedByte(disp,exp));
  }

  // -- 5. dynamic limits: 0..175 linear, 0..79 exponential (+clamping)
  CHECK(gpSpeedByte(0,false)==0x00 && gpSpeedByte(175,false)==0xaf,"linear limits");
  CHECK(gpSpeedByte(0,true)==0xfb && gpSpeedByte(79,true)==0xba,"exp limits");
  CHECK(gpSpeedByte(-5,true)==0xfb && gpSpeedByte(200,false)==0xaf,"clamp");

  // -- 6. monotonicity of the EXPOSED sliders: moving right = faster
  for (int i=0;i<79;i++) {
    int slow=gpSpeedAll[gpSpeedByte(i,true)], fast=gpSpeedAll[gpSpeedByte(i+1,true)];
    CHECK(slow>=fast,"exp slider not monotonic at %d (%d < %d)",i,slow,fast);
  }
  for (int i=0;i<175;i++) {
    int slow=gpSpeedAll[gpSpeedByte(i,false)], fast=gpSpeedAll[gpSpeedByte(i+1,false)];
    CHECK(slow>=fast,"lin slider not monotonic at %d (%d < %d)",i,slow,fast);
  }

  // -- 7. shape toggle: lands in the other branch, close in log-time to the
  //       best possible match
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

  // -- report
  printf("\nexponential slider order (0=slowest .. 79=fastest):\n");
  for (int i=0;i<80;i++) {
    char cap[32];
    gpFormatMs(cap,sizeof(cap),gpRampMs(0,255,gpExpSort[i]));
    printf("%2d:%02X=%-10s",i,gpExpSort[i],cap);
    if ((i%6)==5) printf("\n");
  }
  printf("\n\nPASS (%d failures)\n",fail);
  return fail?1:0;
}
