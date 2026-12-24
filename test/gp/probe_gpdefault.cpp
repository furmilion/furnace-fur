// Roland GP: default filter settings of a freshly created instrument.
//
// The default tap is HIGHPASS, and for a highpass the cutoff direction is
// inverted: 0 Hz passes everything (DC included), while cutoff 1 is ~45 Hz
// and removes the DC component. A new instrument must therefore default to
// cutoff 0, so that the DC stays audible - which is what you need when
// inspecting the FCE-DPCM loop-DC behaviour (test/gp/chkloop.py).
//
// This probe prints the defaults straight out of the shipped struct, so the
// claim "a fresh GP instrument has cutoff 0, highpass" is verified against the
// actual source rather than assumed.
//
// build & run:
//   cd test/gp
//   g++ -O2 -std=c++14 -o probe_gpdefault probe_gpdefault.cpp && ./probe_gpdefault
#include <cstdio>

#include "../../src/engine/instrument.h"

int main() {
  DivInstrumentGP gp; // exactly what a newly created instrument gets

  printf("fresh DivInstrumentGP defaults:\n");
  printf("  volInit      = %u\n", (unsigned)gp.volInit);
  printf("  cutInit      = %u\n", (unsigned)gp.cutInit);
  printf("  cutDamp      = %u\n", (unsigned)gp.cutDamp);
  printf("  cutHighpass  = %s\n", gp.cutHighpass ? "true (highpass tap)" : "false (lowpass tap)");
  printf("  sendA,sendB  = %u,%u\n", (unsigned)gp.sendA, (unsigned)gp.sendB);
  printf("  vol chain    =");
  for (const DivInstrumentGPPoint& p: gp.vol.point) printf(" (%u,0x%02x)", (unsigned)p.level, (unsigned)p.rate);
  printf("\n  rel chain    =");
  for (const DivInstrumentGPPoint& p: gp.rel.point) printf(" (%u,0x%02x)", (unsigned)p.level, (unsigned)p.rate);
  printf("\n  cut chain    =");
  for (const DivInstrumentGPPoint& p: gp.cut.point) printf(" (%u,0x%02x)", (unsigned)p.level, (unsigned)p.rate);
  printf("\n");

  int bad = 0;
  if (gp.cutInit != 0) { printf("FAIL: cutInit default is %u, expected 0\n", (unsigned)gp.cutInit); bad++; }
  if (gp.cutHighpass != true) { printf("FAIL: cutHighpass default changed, expected true (type is kept as-is)\n"); bad++; }
  if (gp.cut.point.empty() || gp.cut.point[0].level != 0) {
    printf("FAIL: cut chain first point is not level 0 - the chain overrides cutInit instantly (rate 0xBA)\n"); bad++;
  }
  if (gp.cut.point.empty() || gp.cut.point[0].rate != 0xba) { printf("FAIL: cut chain first point rate is not 0xBA\n"); bad++; }
  if (gp.vol.point.empty() || gp.vol.point[0].level != 127) { printf("FAIL: vol chain default changed\n"); bad++; }
  if (gp.cutDamp != 77) { printf("FAIL: cutDamp default changed, expected 77\n"); bad++; }

  // The cutoff chain's first point is what actually sets the level at key-on:
  // it is written with rate 0xBA (instant), so the level snaps to that value
  // and would override cutInit if it were not 0 too. Both must agree.
  if (!gp.cut.point.empty() && gp.cut.point[0].level != gp.cutInit) {
    printf("FAIL: cutInit (%u) and cut chain first level (%u) disagree - the effective default cutoff is the chain's\n",
           (unsigned)gp.cutInit, (unsigned)gp.cut.point[0].level);
    bad++;
  }

  printf("%s: default GP filter is cutoff %u, %s\n", bad ? "FAILED" : "PASS",
         (unsigned)gp.cutInit, gp.cutHighpass ? "highpass (DC passes)" : "lowpass");
  return bad ? 1 : 0;
}
