#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <vector>
#include "gp.h"
using namespace gpLib;
static void wr2(GP& gp,int ch,int slot,unsigned short val) {
  gp.write8(0x3e,ch&0x1f);
  int base=((slot&8)?0x30:0x10)+((slot&7)<<1);
  gp.write8(base,(val>>8)&0xff);
  gp.write8(base+1,val&0xff);
}
static unsigned short rd2(GP& gp,int ch,int slot) {
  return (unsigned short)gp.regs().ram2[ch][slot];
}
enum { R1_CURL=0,R1_CURH=1,R1_LOOPL=2,R1_LOOPH=3,R1_ENDL=4,R1_ENDH=5,
       R2_PITCH=0,R2_PAN=1,R2_SENDS=2,R2_VOL1=3,R2_VOL2=4,R2_CUTOFF=5,
       R2_CTRL=6,R2_ADDRCTL=7,R2_PHASE=8,R2_VOL1LEVEL=9,R2_VOL2LEVEL=10,R2_CUTOFFLEVEL=11 };
static double sumAbs=0; static int n=0;
static void render(GP& gp,int frames,const char* tag) {
  sumAbs=0; n=0;
  for (int f=0;f<frames;f++) { auto s=gp.renderFrame(); sumAbs+=abs(s.first); n++; }
  printf("%-28s mean|L|=%10.1f\n",tag,sumAbs/n);
}
int main(int argc,char** argv) {
  unsigned char v1rate=(argc>1)?(unsigned char)strtol(argv[1],0,16):0xBA;
  int v1lvl=(argc>2)?(int)strtol(argv[2],0,10):4096;
  GP gp; gp.reset();
  // real-ish noise ROM in bank 0, DPCM-ish random bytes
  std::vector<uint8_t> rom(0x8000);
  unsigned seed=1234;
  for (size_t i=0;i<rom.size();i++) { seed=seed*1103515245+12345; rom[i]=(seed>>16)&0xff; }
  gp.setWaveRom(0,rom);
  int ch=0;
  wr2(gp,ch,R2_PITCH,16384); wr2(gp,ch,R2_PAN,0x8080); wr2(gp,ch,R2_SENDS,0);
  wr2(gp,ch,R2_CTRL,(unsigned short)(127<<8));
  wr2(gp,ch,R2_ADDRCTL,(unsigned short)(ch&31));
  wr2(gp,ch,R2_PHASE,0);
  wr2(gp,ch,R2_VOL1LEVEL,(unsigned short)v1lvl);
  wr2(gp,ch,R2_CUTOFFLEVEL,(unsigned short)(255<<7));
  wr2(gp,ch,R2_VOL1,(unsigned short)((((v1lvl>>7)&255)<<8)|v1rate));
  wr2(gp,ch,R2_CUTOFF,(unsigned short)((255<<8)|0xba));
  wr2(gp,ch,R2_VOL2,(unsigned short)((128<<8)|0xba));
  // RAM1: CUR=0, LOOP=0, END=0x4000-ish (20-bit words, three bytes: addr&3==1 high nibble, 2 mid, 3 low)
  auto wr1=[&](int slot,unsigned int val){
    int base=((slot&4)?0x24:0x04)+((slot&3)<<2); // careful: ram1Slot mapping
    gp.write8(0x3e,ch&0x1f);
    gp.write8(base+1,(val>>16)&0xf); gp.write8(base+2,(val>>8)&0xff); gp.write8(base+3,val&0xff);
  };
  // slot mapping from gpLib ram1Slot: ix bit0=addr&32, bit1=!(addr&4), bit2=!(addr&8)
  // we want ix=0..5: 0->addr&32=0,(addr&4)==0,(addr&8)==0 -> addr base 0x04? addr 0x04: 32=0,4=1 -> bit1=0... let me just use known good:
  // DivPlatformGP::gpRam1Base(slot)=((slot&4)?0x24:0x04)+((slot&3)<<2) — same as above.
  wr1(R1_CURL,0); wr1(R1_LOOPL,0); wr1(R1_ENDL,0x3f00);
  gp.write8(0x00,0); gp.write8(0x01,0); gp.write8(0x02,0); gp.write8(0x03,1<<ch);
  gp.read8(0x00);
  // frame 0 = key-on iteration, then restore levels like the platform does
  gp.renderFrame();
  wr2(gp,ch,R2_VOL1LEVEL,(unsigned short)v1lvl);
  wr2(gp,ch,R2_CUTOFFLEVEL,(unsigned short)(255<<7));
  printf("v1rate=%02X v1lvl=%d\n",v1rate,v1lvl);
  render(gp,200,"after key-on");
  printf("  regs: v1L=%d v1=%04X v2L=%d cutL=%d mask=%08X\n",
    rd2(gp,ch,R2_VOL1LEVEL)&0x7fff,rd2(gp,ch,R2_VOL1),rd2(gp,ch,R2_VOL2LEVEL)&0x7fff,
    rd2(gp,ch,R2_CUTOFFLEVEL)&0x7fff,gp.regs().voice_mask);
  // long-run: level hold vs output decay (the wrap case shows level
  // constant while the voice output collapses)
  printf("long run (rate=%02X level=%d):\n",v1rate,v1lvl);
  double acc=0; int m=0;
  for (int f=0;f<4000;f++) {
    auto s=gp.renderFrame(); acc+=abs(s.first); m++;
    if (f%500==499) printf("  f%5d v1L=%5d v1=%04X mean|L|=%10.1f\n",f,
      rd2(gp,ch,R2_VOL1LEVEL)&0x7fff,rd2(gp,ch,R2_VOL1),acc/m);
  }
  return 0;
}
