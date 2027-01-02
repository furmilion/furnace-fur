// LA32 raw import: a file opened as raw data with format LA32 must come
// out with half as many samples as it has bytes (2 stored bytes per
// sample), byte-for-byte identical - not twice as big.
//
// Reported by the user (2026-09-03): "Если при импорте сэмпла открыть
// любой файл как сырые данные с форматом LA32, итоговый сэмпл всегда
// окажется в 2 раза больше" - DivEngine::sampleFromFileRaw had no
// DIV_SAMPLE_DEPTH_LA32 case in its sample-count switch, so the count
// defaulted to the BYTE count while initInternal allocates 2 bytes per
// sample: an N-byte file became an N-"sample" sample whose second half
// is zero padding (measured before the fix: 8-byte file -> samples=8,
// lengthLA32=16, bytes = file data followed by 8 zero bytes).
//
// This probe drives the real DivEngine::sampleFromFileRaw and reads the
// resulting DivSample back. It links against the configured build tree
// (see build_probe_rawla32.sh), because sampleFromFileRaw lives on
// DivEngine, not in a form a subset build can link.
//
// build & run:
//   cd test/la32 && ./build_probe_rawla32.sh && ./probe_rawla32
#include <climits>
#include "engine.h"
#include <cstdio>
#include <cstring>
#include <vector>

void reportError(String what) { (void)what; } // normally defined in main.cpp

static int fails=0;
static void check(bool ok,const char* what) {
  printf("  [%s] %s\n",ok?"ok":"FAIL",what);
  if (!ok) fails++;
}

static DivEngine* eng=NULL;
static DivSample* importRaw(const char* path,const std::vector<unsigned char>& data) {
  FILE* f=fopen(path,"wb");
  if (f==NULL) return NULL;
  if (!data.empty()) fwrite(data.data(),1,data.size(),f);
  fclose(f);
  if (eng==NULL) eng=new DivEngine;
  return eng->sampleFromFileRaw(path,DIV_SAMPLE_DEPTH_LA32,1,false,false,false,32000);
}

static void runCase(const char* name,const char* path,
                    const std::vector<unsigned char>& data,
                    unsigned int expectSamples) {
  printf("== %s (%u bytes in) ==\n",name,(unsigned)data.size());
  DivSample* s=importRaw(path,data);
  check(s!=NULL,"sample imported");
  if (s==NULL) { printf("\n"); return; }
  printf("  samples=%u lengthLA32=%u depth=%d\n",s->samples,s->lengthLA32,(int)s->depth);
  check(s->depth==DIV_SAMPLE_DEPTH_LA32,"depth is LA32");
  check(s->samples==expectSamples,"sample count is bytes/2 (2 stored bytes per sample)");
  check(s->lengthLA32==expectSamples*2,"stored length is 2 bytes per sample");
  bool bytesOk=(s->lengthLA32==(unsigned)data.size() ||
                ((data.size()&1) && s->lengthLA32==(unsigned)data.size()+1));
  if (bytesOk && s->dataLA32!=NULL) {
    bytesOk=(memcmp(s->dataLA32,data.data(),data.size())==0);
    if ((data.size()&1) && s->lengthLA32==(unsigned)data.size()+1) {
      // odd file: the dangling byte is kept as a zero-padded pair,
      // the same convention the 16-bit raw import uses
      bytesOk=bytesOk && s->dataLA32[s->lengthLA32-1]==0;
    }
  } else {
    bytesOk=false;
  }
  check(bytesOk,"stored bytes are the file bytes (no doubling, no padding half)");
  delete s;
  remove(path);
  printf("\n");
}

int main() {
  printf("LA32 raw import, measured on the real DivEngine::sampleFromFileRaw.\n\n");

  runCase("8-byte file","probe_rawla32_even.bin",
          {0x10,0x20,0x30,0x40,0x50,0x60,0x70,0x7f},4);

  runCase("5-byte (odd) file","probe_rawla32_odd.bin",
          {0x11,0x22,0x33,0x44,0x55},3);

  std::vector<unsigned char> big(2048);
  for (size_t i=0;i<big.size();i++) big[i]=(unsigned char)((i*37+11)&0xff);
  runCase("2048-byte file","probe_rawla32_big.bin",big,1024);

  printf("%s\n",fails?"FAILURES ABOVE":"PASS: raw LA32 import keeps the file size (2 bytes per sample)");
  return fails?1:0;
}
