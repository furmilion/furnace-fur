// Roland GP: save/load round trip of the "Use envelope" flags.
//
// The instrument's volEnvEnable / cutEnvEnable flags decide whether the
// volume and cutoff envelopes run at all (and therefore whether the Cutoff /
// Resonance / Volume Ramp Speed / Volume Ramp Target macros are in charge).
// They have to survive a save/load cycle, and - more importantly for old
// modules - a .fur written before the flags existed must load with BOTH
// envelopes in use, or every existing module would suddenly ignore its
// envelopes and listen to macros instead.
//
// The save and load code under test is the shipped one: gpsave.inc holds the
// bodies of DivInstrument::writeFeatureGP() and DivInstrument::readFeatureGP()
// copied verbatim out of src/engine/instrument.cpp (see extract_gpsave.py),
// driven by the real SafeWriter / SafeReader.
//
// build & run:
//   cd test/gp
//   python3 extract_gpsave.py
//   g++ -O2 -std=c++14 -I../../src/engine -o probe_gpsave probe_gpsave.cpp \
//       ../../src/engine/safeWriter.cpp ../../src/engine/safeReader.cpp
//   ./probe_gpsave
#include <cstdio>
#include <cstring>
#include <vector>
#include "instrument.h"
#include "safeWriter.h"
#include "safeReader.h"

#include "gpsave.inc" // the shipped save/load bodies, verbatim

static int fails=0;
static void check(bool ok,const char* what) {
  printf("  [%s] %s\n",ok?"ok":"FAIL",what);
  if (!ok) fails++;
}

// the GP feature payload is: version, volInit, vol chain, relEnable, rel
// chain, cutInit, cut chain, cutDamp, cutHighpass, sendA, sendB, then (v5)
// volEnvEnable, cutEnvEnable. this builds one the way writeFeatureGP does,
// so the layout claim itself is checked against real bytes.
static std::vector<unsigned char> buildFeat(DivInstrumentGP& gp) {
  SafeWriter w;
  w.init();
  writeFeatureGP_body(&w,gp);
  return std::vector<unsigned char>(w.getFinalBuf(),w.getFinalBuf()+w.size());
}
// after trimming bytes off a payload the feature length field (the u16
// right after the "GP" tag) has to be corrected, or the reader walks off
// the end of the buffer
static void reheader(std::vector<unsigned char>& buf) {
  unsigned short len=(unsigned short)(buf.size()-4);
  buf[2]=(unsigned char)(len&0xff);
  buf[3]=(unsigned char)((len>>8)&0xff);
}
static void loadFeat(const std::vector<unsigned char>& buf,DivInstrumentGP& gp) {
  // the buffer starts with the feature tag ("GP", 2 bytes) that the caller
  // consumes before handing the reader to readFeatureGP
  SafeReader r(buf.data()+2,buf.size()-2);
  readFeatureGP_body(r,gp,0);
}

int main() {
  printf("== 1. a fresh instrument has both envelopes in use ==\n");
  {
    DivInstrumentGP gp;
    printf("  defaults: volEnvEnable=%d cutEnvEnable=%d\n",(int)gp.volEnvEnable,(int)gp.cutEnvEnable);
    check(gp.volEnvEnable&&gp.cutEnvEnable,"both flags default to true");
  }

  printf("\n== 2. the shipped writer emits version 5 with the two flag bytes ==\n");
  {
    DivInstrumentGP gp;
    gp.volEnvEnable=false;
    gp.cutEnvEnable=true;
    std::vector<unsigned char> b=buildFeat(gp);
    printf("  payload: ");
    for (size_t i=0;i<b.size();i++) printf("%02X ",b[i]);
    printf("\n");
    check(b.size()>=2,"payload is not empty");
    check(b[4]==5,"first payload byte is the feature version 5");
    check(b[b.size()-2]==0,"second-to-last byte is volEnvEnable (0)");
    check(b[b.size()-1]==1,"last byte is cutEnvEnable (1)");
    // and the four other v4 bytes are still where they were
    check(b[b.size()-6]==(unsigned char)gp.cutDamp,"cutDamp is 6 bytes from the end");
    check(b[b.size()-5]==(unsigned char)(gp.cutHighpass?1:0),"cutHighpass is 5 from the end");
    check(b[b.size()-4]==(unsigned char)gp.sendA,"sendA is 4 from the end");
    check(b[b.size()-3]==(unsigned char)gp.sendB,"sendB is 3 from the end");
  }

  printf("\n== 3. round trip through the shipped reader, all four combinations ==\n");
  for (int ve=0;ve<2;ve++) for (int ce=0;ce<2;ce++) {
    DivInstrumentGP a;
    a.volEnvEnable=(ve!=0); a.cutEnvEnable=(ce!=0);
    std::vector<unsigned char> b=buildFeat(a);
    DivInstrumentGP c; // starts from the defaults (true/true)
    loadFeat(b,c);
    printf("  wrote vol=%d cut=%d -> read vol=%d cut=%d\n",ve,ce,(int)c.volEnvEnable,(int)c.cutEnvEnable);
    check(c.volEnvEnable==a.volEnvEnable&&c.cutEnvEnable==a.cutEnvEnable,"flags survive the round trip");
    check(c.volInit==a.volInit&&c.cutInit==a.cutInit&&c.cutDamp==a.cutDamp,"the other fields survive too");
    check(c.vol.point.size()==a.vol.point.size()&&c.cut.point.size()==a.cut.point.size(),"the chains survive");
  }

  printf("\n== 4. a pre-v5 instrument (no flag bytes) loads with BOTH envelopes in use ==\n");
  {
    DivInstrumentGP gp;
    gp.volEnvEnable=false; gp.cutEnvEnable=false;   // would be written as 0,0
    std::vector<unsigned char> b=buildFeat(gp);
    // cut the payload back to the v4 layout: version byte 4, no flag bytes
    std::vector<unsigned char> v4(b.begin(),b.end()-2);
    v4[4]=4;
    reheader(v4);
    printf("  v4 payload: ");
    for (size_t i=0;i<v4.size();i++) printf("%02X ",v4[i]);
    printf("\n");
    DivInstrumentGP c;
    c.volEnvEnable=false; c.cutEnvEnable=false; // start from the WRONG state on purpose
    loadFeat(v4,c);
    printf("  read back: volEnvEnable=%d cutEnvEnable=%d\n",(int)c.volEnvEnable,(int)c.cutEnvEnable);
    check(c.volEnvEnable&&c.cutEnvEnable,"a v4 module must get both envelopes in use");
  }

  printf("\n== 5. a v3 payload (no damp/tap/sends either) also gets both envelopes ==\n");
  {
    DivInstrumentGP gp;
    std::vector<unsigned char> b=buildFeat(gp);
    // v3: version 3, no sendA/sendB, no flag bytes
    std::vector<unsigned char> v3(b.begin(),b.end()-4);
    v3[4]=3;
    reheader(v3);
    DivInstrumentGP c;
    c.volEnvEnable=false; c.cutEnvEnable=false;
    loadFeat(v3,c);
    printf("  read back: volEnvEnable=%d cutEnvEnable=%d cutDamp=%u\n",
           (int)c.volEnvEnable,(int)c.cutEnvEnable,(unsigned)c.cutDamp);
    check(c.volEnvEnable&&c.cutEnvEnable,"a v3 module must get both envelopes in use");
  }

  printf("\n%s\n",fails?"FAILURES ABOVE":"PASS: GP instrument \"Use envelope\" flags save/load correctly");
  return fails?1:0;
}
