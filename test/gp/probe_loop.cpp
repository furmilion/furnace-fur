// probe_loop.cpp — trace DpcmAccum / filter / voice output for a given
// FCE-DPCM stream loaded the way DivPlatformGP::renderSamples lays it out,
// with the same register setup keyOnChip/stepEnvelopes perform.
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "gp.h"
using namespace gpLib;

static inline int gpRam1Base(int slot) {
  return ((slot&1)?0x24:0x04)+((slot&4)?0:((slot&2)?4:8));
}
static inline int gpRam2Base(int slot) {
  return ((slot&8)?0x30:0x10)+((slot&7)<<1);
}
static void wr2(GP& gp,int ch,int slot,unsigned short val) {
  gp.write8(0x3e,ch&0x1f);
  int base=gpRam2Base(slot);
  gp.write8(base,(val>>8)&0xff);
  gp.write8(base+1,val&0xff);
}
static void wr1(GP& gp,int ch,int slot,unsigned int val) {
  gp.write8(0x3e,ch&0x1f);
  int base=gpRam1Base(slot);
  gp.write8(base+1,(val>>16)&0xf);
  gp.write8(base+2,(val>>8)&0xff);
  gp.write8(base+3,val&0xff);
}
enum { R1_CUR=4,R1_LOOP=2,R1_END=0,   // gp.cpp: GP_R1_CUR 4, GP_R1_LOOP 2, END 0
       R2_PITCH=0,R2_PAN=1,R2_SENDS=2,R2_VOL1=3,R2_VOL2=4,R2_CUTOFF=5,
       R2_CTRL=6,R2_ADDRCTL=7,R2_PHASE=8,R2_VOL1LEVEL=9,R2_VOL2LEVEL=10,
       R2_CUTOFFLEVEL=11 };

#define FCE_EXP_BASE 0x400
#define FCE_DATA_BASE 0x8000

// lay the stream out exactly as renderSamples does (forward, bank 0, data at
// FCE_DATA_BASE+0): deltas then exponent nibbles at blockAddr>>5
static void loadStream(std::vector<uint8_t>& rom,const std::vector<uint8_t>& stream,
                       unsigned int streamAddr) {
  unsigned int cnt=(unsigned int)stream[0]|((unsigned int)stream[1]<<8)|
                   ((unsigned int)stream[2]<<16)|((unsigned int)stream[3]<<24);
  const signed char* deltas=(const signed char*)&stream[4];
  const unsigned char* nibbles=&stream[4+cnt];
  for (unsigned int j=0; j<cnt; j++) rom[streamAddr+j]=(unsigned char)deltas[j];
  unsigned int blocks=(cnt+15)/16;
  for (unsigned int b=0; b<blocks; b++) {
    unsigned int blockAddr=streamAddr+(b<<4);
    unsigned int nibAddr=blockAddr>>5;
    if (nibAddr>=FCE_EXP_BASE && nibAddr<FCE_DATA_BASE) {
      if (blockAddr&0x10) rom[nibAddr]=(rom[nibAddr]&0x0f)|((nibbles[b]&15)<<4);
      else                rom[nibAddr]=(rom[nibAddr]&0xf0)|(nibbles[b]&15);
    }
  }
  printf("loaded %u deltas at 0x%X, %u nibbles\n",cnt,streamAddr,blocks);
}

int main(int argc,char** argv) {
  const char* path=(argc>1)?argv[1]:"/tmp/gp_chip/dc_loop.bin";
  int loopStartIdx=(argc>2)?atoi(argv[2]):1;   // AddrLoop index
  int frames=(argc>3)?atoi(argv[3]):3000;
  FILE* f=fopen(path,"rb");
  if (!f) { printf("no stream %s\n",path); return 1; }
  std::vector<uint8_t> stream;
  { uint8_t buf[65536]; size_t r; while ((r=fread(buf,1,sizeof(buf),f))>0) stream.insert(stream.end(),buf,buf+r); }
  fclose(f);
  unsigned int cnt=(unsigned int)stream[0]|((unsigned int)stream[1]<<8)|
                   ((unsigned int)stream[2]<<16)|((unsigned int)stream[3]<<24);

  GP gp; gp.reset();
  gp.write8(0x3c,0xc0);
  gp.write8(0x3d,27);
  std::vector<uint8_t> rom(0x80000,0);
  unsigned int streamAddr=FCE_DATA_BASE;
  loadStream(rom,stream,streamAddr);
  gp.setWaveRom(0,rom);

  int ch=0;
  // keyOnChip replica: instrument volInit=255 cutInit=255, chains (255,0xBA),
  // cutDamp=127, cutHighpass=0 (lowpass tap), vol column 255, pan 128/128
  unsigned int absBase=streamAddr;
  wr1(gp,ch,R1_CUR,absBase);
  wr1(gp,ch,R1_LOOP,absBase+loopStartIdx);
  wr1(gp,ch,R1_END,absBase+cnt-1);
  wr2(gp,ch,R2_ADDRCTL,(unsigned short)(ch&31));
  wr2(gp,ch,R2_PHASE,0);
  wr2(gp,ch,R2_PITCH,0x4000);          // arbitrary steady rate
  wr2(gp,ch,R2_CTRL,(unsigned short)((127<<8)|0));
  wr2(gp,ch,R2_VOL1LEVEL,(unsigned short)(255<<7));
  wr2(gp,ch,R2_CUTOFFLEVEL,(unsigned short)(255<<7));
  wr2(gp,ch,R2_VOL1,(unsigned short)((255<<8)|0xBA));
  wr2(gp,ch,R2_CUTOFF,(unsigned short)((255<<8)|0xBA));
  wr2(gp,ch,R2_VOL2,(unsigned short)((255<<8)|0xBA));
  wr2(gp,ch,R2_PAN,(unsigned short)((128>>1)<<8|(128>>1)));
  wr2(gp,ch,R2_SENDS,0);
  unsigned int voiceMask=1<<ch;
  gp.write8(0x00,(voiceMask>>24)&0xf);
  gp.write8(0x01,(voiceMask>>16)&0xff);
  gp.write8(0x02,(voiceMask>>8)&0xff);
  gp.write8(0x03,voiceMask&0xff);
  gp.read8(0x00);

  printf("cnt=%u loopIdx=%d frames=%d\n",cnt,loopStartIdx,frames);
  for (int fr=0; fr<frames; fr++) {
    auto s=gp.renderFrame();
    // stepEnvelopes envInitPending replica: re-assert levels until the key
    // latch is seen
    if (!(gp.regs().ram2[ch][R2_ADDRCTL]&0x20)) {
      wr2(gp,ch,R2_VOL1LEVEL,(unsigned short)(255<<7));
      wr2(gp,ch,R2_CUTOFFLEVEL,(unsigned short)(255<<7));
    }
    if (fr==0) { // re-assert once key-on iteration ran (platform does this)
    }
    if (fr<40 || fr%200==199) {
      const GP::Regs& r=gp.regs();
      printf("f%5d out=(%8d,%8d) vfLow=%11d vfBp=%11d cur=%06X loop=%06X end=%06X dpcm=%11d\n",
             fr,s.first,s.second,
             (int32_t)r.ram1[ch][3],
             (int32_t)r.ram1[ch][1],
             r.ram1[ch][4], r.ram1[ch][2], r.ram1[ch][0],
             (int32_t)r.ram1[ch][5]);
    }
  }
  return 0;
}
