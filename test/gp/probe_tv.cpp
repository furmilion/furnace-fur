#include <cstdint>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "svf_helpers.inc"
static struct { bool nfs; } m_regs;
static int m_tvAddLow[5];
static int m_tvWrite[5];
#include "tv.inc"
int main() {
  m_regs.nfs=true;
  for (int i=0;i<5;i++) { m_tvAddLow[i]=(i==4)?15:1; m_tvWrite[i]=1; }
  // e=0 (Vol1): adjust=(0xFF<<8)|0x80, level starts at 32640
  uint16_t level=(uint16_t)32640;
  unsigned short adjust=(unsigned short)((0xff<<8)|0x80);
  int vm=0;
  printf("e=0, adjust=FF80, level init 32640:\n");
  for (int i=0;i<8;i++) {
    calcTv(0,adjust,&level,1,&vm);
    printf("  step %d: level=%d  volmul=%d (coarse=%d fine=%d)\n",i,level&0x7fff,vm,int8_t(vm>>8),(vm>>1)&127);
  }
  // same but rate BA
  level=(uint16_t)32640; adjust=(unsigned short)((0xff<<8)|0xba);
  printf("e=0, adjust=FFBA, level init 32640:\n");
  for (int i=0;i<4;i++) {
    calcTv(0,adjust,&level,1,&vm);
    printf("  step %d: level=%d  volmul=%d (coarse=%d fine=%d)\n",i,level&0x7fff,vm,int8_t(vm>>8),(vm>>1)&127);
  }
  // e=0, adjust=20BA (control), level 4096
  level=(uint16_t)4096; adjust=(unsigned short)((0x20<<8)|0xba);
  printf("e=0, adjust=20BA, level init 4096:\n");
  for (int i=0;i<4;i++) {
    calcTv(0,adjust,&level,1,&vm);
    printf("  step %d: level=%d  volmul=%d (coarse=%d fine=%d)\n",i,level&0x7fff,vm,int8_t(vm>>8),(vm>>1)&127);
  }

  // shape entries for the rates used above + a manual walk for FF80 at
  // level 32640, showing exactly where the wrap happens
  printf("\nshape entries (nfs=1):\n");
  for (int sp=0; sp<256; sp++) {
    if (sp==0x00 || sp==0x80 || sp==0xBA || sp==0xC0 || sp==0xD0) {
      const TvShape& s = g_tvShapes.entry[1][sp];
      printf("  speed %02X: exp=%d clock=%d shiftLin=%d shiftShaped=%d preshift=%04X\n",
        sp,(int)s.exponential,(int)s.clock,(int)s.shiftLinear,(int)s.shiftShaped,s.preshift);
    }
  }
  {
    int speed=0x80, target=0xFF; uint16_t level=32640;
    const TvShape& shape = g_tvShapes.entry[1][speed];
    int addlow = m_tvAddLow[shape.clock];
    int sum1 = (target << 11) - (level << 4);
    int neg = (sum1 & 0x80000) != 0;
    int preshift = shape.preshift;
    if(neg) preshift ^= ~0x3f;
    int sum2 = sar(preshift, shape.shiftShaped) + ((level << 4) | addlow);
    int sum2_l = sar(sum2, 4);
    printf("walk FF80/level=32640: sum1=%d neg=%d preshift=%d sum2=%d sum2_l=%d -> volmul=%d\n",
      sum1,neg,preshift,sum2,sum2_l,sum2_l & 0x7ffe);
  }
  return 0;
}
