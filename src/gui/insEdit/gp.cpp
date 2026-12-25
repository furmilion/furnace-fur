/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2026 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "insEditCommon.h"
#include "IconsFontAwesome4.h"
#include "../intConst.h"
#include <imgui.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// ---------------------------------------------------------------------------
// Roland GP (SC-55 family) TV envelope editor.
//
// The GP's TvVolume/TvCutoff ramps are simulated here with the exact integer
// math of the chip (gpLib's calcTv, steady-state nfs=1) so the drawn curve
// matches what the hardware will do. Stages are (level, rate) pairs played in
// sequence, with an optional loop region and a separate release chain.
// ---------------------------------------------------------------------------

#define GP_ENV_SIM_POINTS 256
#define GP_ENV_MAX_ITER (33103*600)
#define GP_ENV_RATE_INSTANT 0xba

namespace {

struct GpTvShape {
  int clock, exponential, shiftLinear, shiftShaped, preshift;
};

static GpTvShape gpTvShape(int speed) {
  bool w1=(speed&0xf0)==0;
  bool w2=w1||(speed&0x10)!=0;
  bool w3=((speed&0x80)==0)||(((speed&0x40)==0)&&(!w2||(speed&0x20)==0));

  int type=(w2?1:0)|(w3?8:0);
  if (speed&0x20) type|=2;
  if ((speed&0x80)==0||(speed&0x40)==0) type|=4;

  GpTvShape s;
  s.clock=(type&4)?4:(type&3);
  s.exponential=(type&8)?1:0;
  s.shiftLinear=(10-(speed&15))&15;
  s.shiftShaped=(10-(((speed>>4)&14)|(w2?1:0)))&15;
  s.preshift=((speed&15)<<9)|(w1?0:0x2000);
  return s;
}

// How close to its target a ramp can get (see gpSettleBand in platform/gp.cpp):
// slow proportional rates stall slightly short of the target because the level
// only moves when the scaled error plus the dither reaches the next unit.
static int gpSettleBand(unsigned char rate) {
  bool w1=(rate&0xf0)==0;
  bool w2=w1||(rate&0x10)!=0;
  bool w3=((rate&0x80)==0)||(((rate&0x40)==0)&&(!w2||(rate&0x20)==0));
  if (w3) return 1; // constant-speed branch snaps onto the target
  int shift=(10-(rate&15))&15;
  return (shift>4)?((1<<(shift-4))-1):1;
}


static inline int gpSar(int v, int s) {
  return v>>s;
}

// one calcTv write (gpLib calcTv, steady-state nfs=1)
static int gpTvStep(int level, int target, const GpTvShape& sh, int tv) {
  static const int writeMask[4]={3,15,63,127};
  static const int rev4[16]={0,8,4,12,2,10,6,14,1,9,5,13,3,11,7,15};
  const int write=(sh.clock==4)?1:((tv&writeMask[sh.clock])==0);
  // the envelope clock dither: four bits of the frame counter, bit-reversed.
  // this is not decorative - without it the level truncation stalls ramps
  // short of the target and they never settle (the chip always dithers).
  const int addlow=(sh.clock==4)?rev4[tv&15]:rev4[(tv>>(2+2*sh.clock))&15];
  const int sum1=(target<<11)-(level<<4);

  if (!sh.exponential) {
    const int shifted=gpSar(sum1,sh.shiftLinear)-sum1;
    const int sum2=(target<<11)+addlow+shifted;
    if (write) level=(sum2>>4)&0x7fff;
  } else {
    const bool neg=(sum1&0x80000)!=0;
    int preshift=sh.preshift;
    if (neg) preshift^=~0x3f;

    int sum2=gpSar(preshift,sh.shiftShaped);
    sum2+=(level<<4)|addlow;
    const int sum2l=gpSar(sum2,4);
    const int sum3=(target<<11)-(sum2l<<4);
    const bool neg2=(sum3&0x80000)!=0;
    const bool xnor=!(neg2^neg);

    if (write) {
      level=xnor?(sum2l&0x7fff):(target<<7);
    }
  }
  return level&0x7fff;
}

// --- single ramp timing (for captions) --------------------------------------

struct GpRampCache {
  int key;
  int settleIter; // -1 frozen, -2 slower than the window
  bool used;
};

static GpRampCache gpRampCache[16];

static int gpRampIters(unsigned char init, unsigned char target, unsigned char rate) {
  const int key=(int)init|((int)target<<8)|((int)rate<<16);
  GpRampCache& c=gpRampCache[(key^(key>>7))&15];
  if (c.used && c.key==key) return c.settleIter;
  c.used=true;
  c.key=key;

  const GpTvShape sh=gpTvShape(rate);
  const int band=gpSettleBand(rate);
  int level=init<<7;
  const int targetLevel=target<<7;
  int settle=0;
  for (int i=0; i<GP_ENV_MAX_ITER; i++) {
    level=gpTvStep(level,target,sh,i);
    if (abs(level-targetLevel)<=band) {
      settle=i+1;
      break;
    }
    if (level==init<<7 && i>=(1<<16)) {
      settle=-1; // the level never moved: frozen
      break;
    }
  }
  if (settle==0) settle=-2;
  c.settleIter=settle;
  return settle;
}

static float gpRampMs(unsigned char from, unsigned char to, unsigned char rate) {
  const int iters=gpRampIters(from,to,rate);
  if (iters==-1) return -1.0f; // frozen
  if (iters==-2) return -2.0f; // slower than the window
  return (iters/33103.4f)*1000.0f;
}

static void gpFormatMs(char* buf, size_t bufSize, float ms) {
  if (ms<-1.5f) {
    snprintf(buf,bufSize,">10 min");
  } else if (ms<0.0f) {
    snprintf(buf,bufSize,"%s","freeze");
  } else if (ms<0.1f) {
    snprintf(buf,bufSize,"%s","instant");
  } else if (ms<1000.0f) {
    snprintf(buf,bufSize,"%.1f ms",ms);
  } else if (ms<100000.0f) {
    snprintf(buf,bufSize,"%.2f s",ms/1000.0f);
  } else {
    snprintf(buf,bufSize,"%.1f min",ms/60000.0f);
  }
}

// approximate TVF cutoff for a filter level: natural frequency of the chip's
// state-variable filter. The SVF coefficient is f = coarse/128 + fine/8192
// with coarse = level>>1 and fine = (level&1)*64, which combines to
// f = ((level+1)>>1)/128. For the Chamberlin SVF the natural frequency is
// fc = fs*asin(f/2)/pi, so fc = fs*asin(((level+1)>>1)/256)/pi with
// fs = 24MHz/725 = 33103.45 Hz. Measured against the shipped filter math in
// test/gp/filter_freq.cpp (impulse ring matches the formula across the whole
// cutoff range). Note odd and even levels pair up (1,2 -> same cutoff) because
// the fine coefficient only carries level's bit 0. The resonance peak sits
// here at Damping 0 and drifts a little as damping grows.
static double gpCutHz(unsigned char level) {
  static const double fs=33103.44827586207; // 24e6/725
  double g=((level+1)>>1)/256.0; // f/2 of the SVF coefficient
  if (g>1.0) g=1.0;
  return fs*asin(g)/3.14159265358979323846;
}

static void gpFmtHz(char* buf, size_t bufSize, double hz) {
  if (hz<0.5) {
    snprintf(buf,bufSize,"%s","closed");
  } else if (hz<1000.0) {
    snprintf(buf,bufSize,"\xe2\x89\x88 %.0f Hz",hz);
  } else if (hz<10000.0) {
    snprintf(buf,bufSize,"\xe2\x89\x88 %.2f kHz",hz/1000.0);
  } else {
    snprintf(buf,bufSize,"\xe2\x89\x88 %.1f kHz",hz/1000.0);
  }
}

// Speed calibration.  The proportional branch (0xB0..0xFF) is a clean
// 5 x 16 grid: the high nibble picks the clock tap (write period: B = every
// frame, C = every 4, D = every 16, E = every 64, F = every 128 frames) and
// the low nibble the shift (time constant).  Within one family the speed byte
// order xB..xF, x0..xA runs slowest -> fastest (xB keeps 2^-15 per write,
// xA is instant) - the shift field wraps around n=11..15, which is why raw
// byte ranges look like a zebra.  So the exponential editor exposes two
// sliders - Type (family, F..B) and Speed (0..15, xB..xA) - while the file
// keeps the raw byte.  Toggling the shape re-encodes the byte by matching
// settle times across the two branches (reference ramp 0 -> 255).
static int gpSpeedAll[256]; // settle iters of each byte (ref ramp); big = freeze/over-cap
static bool gpSpeedBuilt=false;

static void gpBuildSpeedTables() {
  if (gpSpeedBuilt) return;
  gpSpeedBuilt=true;
  for (int i=0;i<256;i++) {
    int it=gpRampIters(0,255,(unsigned char)i);
    gpSpeedAll[i]=(it<0)?0x3fffffff:it;
  }
}

// exponential family (clock tap) <-> slider: 0 = F (every 128 frames, coarse)
// .. 4 = B (every frame, smooth); letters go F..B so both sliders run
// "right = faster/finer".
static int gpExpFamilyIdx(unsigned char rate) {
  int hi=(rate>>4)&0x0f;
  return (hi>=0xb && hi<=0xf)?(0xf-hi):0;
}

// speed position within a family, 0 = slowest (xB) .. 15 = fastest (xA)
static int gpExpSpeedIdx(unsigned char rate) {
  int nib=rate&15;
  return (nib>=0xb)?(nib-0xb):(nib+5);
}

// raw byte from (family, speed); speed nibbles run xB..xF, x0..xA
static unsigned char gpExpByte(int familyIdx, int speedIdx) {
  if (familyIdx<0) familyIdx=0;
  if (familyIdx>4) familyIdx=4;
  if (speedIdx<0) speedIdx=0;
  if (speedIdx>15) speedIdx=15;
  const int hi=0xf-familyIdx; // 0=F .. 4=B -> 0xF..0xB
  const int nib=(speedIdx<5)?(0xb+speedIdx):(speedIdx-5);
  return (unsigned char)((hi<<4)|nib);
}

// shape toggle: nearest byte in the other branch by log settle time
static unsigned char gpSpeedMatch(unsigned char rate, bool toExp) {
  gpBuildSpeedTables();
  double want=log((double)gpSpeedAll[rate]+1.0);
  double bestD=1e300;
  unsigned char best=toExp?0xba:0xaf;
  for (int i=0;i<256;i++) {
    if ((i>=0xb0)!=toExp) continue;
    double d=fabs(log((double)gpSpeedAll[i]+1.0)-want);
    if (d<bestD) {
      bestD=d;
      best=(unsigned char)i;
    }
  }
  return best;
}

// --- multi-stage chain simulation -------------------------------------------

#define GP_CHAIN_MAX_STAGES 32

struct GpChainSim {
  int key[3]; // hash of params
  bool used;
  int n;
  float x[GP_ENV_SIM_POINTS];     // seconds
  float level[GP_ENV_SIM_POINTS]; // 0..255
  int nStages;                    // stage boundaries (incl. start)
  float stageX[GP_CHAIN_MAX_STAGES+1];
  float stageLevel[GP_CHAIN_MAX_STAGES+1];
  bool looped;
};

static GpChainSim gpChainCache[8];

static unsigned int gpChainHash(unsigned char init, const DivInstrumentGPEnvelope& env) {
  unsigned int h=2166136261u;
  auto mix=[&h](unsigned int v) {
    h^=v;
    h*=16777619u;
  };
  mix(init);
  mix(env.loopStart);
  mix(env.loopEnd);
  mix((unsigned int)env.point.size());
  for (const DivInstrumentGPPoint& p: env.point) {
    mix(((unsigned int)p.level<<8)|p.rate);
  }
  return h;
}

static const GpChainSim* gpChainSim(unsigned char init, const DivInstrumentGPEnvelope& env) {
  const unsigned int h=gpChainHash(init,env);
  for (GpChainSim& c: gpChainCache) {
    if (c.used && c.key[0]==(int)h) return &c;
  }

  GpChainSim& c=gpChainCache[h&7];
  memset(&c,0,sizeof(GpChainSim));
  c.used=true;
  c.key[0]=(int)h;
  c.looped=(env.loopEnd!=255 && env.loopEnd<env.point.size() && env.loopStart<=env.loopEnd && env.loopStart<env.point.size());

  if (env.point.empty()) {
    c.n=1;
    c.x[0]=0.0f;
    c.level[0]=init;
    c.nStages=1;
    c.stageX[0]=0.0f;
    c.stageLevel[0]=init;
    return &c;
  }

  int level=init<<7;
  size_t pos=0;
  size_t shPos=(size_t)-1;
  GpTvShape sh=gpTvShape(0);
  int visits=0;
  const int maxVisits=(int)env.point.size()*(c.looped?2:1)+2;

  c.nStages=1;
  c.stageX[0]=0.0f;
  c.stageLevel[0]=init;

  int nextSample=0;
  int sampleIdx=0;
  float sampleStep=1.0f;
  int i=0;
  bool done=false;
  int lastLevel=init<<7;
  int lastMove=0;

  while (i<GP_ENV_MAX_ITER && sampleIdx<GP_ENV_SIM_POINTS && !done) {
    if (i>=nextSample) {
      c.x[sampleIdx]=i/33103.4f;
      c.level[sampleIdx++]=level/128.0f;
      if (sampleIdx<64) {
        sampleStep=0.05f*33103.4f/64.0f;   // fine grid over the first 50 ms
      } else {
        float t=i/33103.4f;
        sampleStep=t*1620.0f;              // geometric out to the 10 min horizon
      }
      if (sampleStep<1.0f) sampleStep=1.0f;
      nextSample=i+(int)sampleStep;
    }
    const DivInstrumentGPPoint& pt=env.point[pos];
    if (pos!=shPos) {
      sh=gpTvShape(pt.rate);
      shPos=pos;
    }
    level=gpTvStep(level,pt.level,sh,i);
    if (level!=lastLevel) {
      lastLevel=level;
      lastMove=i;
    } else if (i-lastMove>=(1<<16)) {
      done=true; // frozen rate: the chain will never advance
      break;
    }
    if (abs(level-(pt.level<<7))<=gpSettleBand(pt.rate)) {
      // stage boundary
      if (pos+1<env.point.size()) {
        pos++;
      } else if (c.looped && visits<maxVisits) {
        pos=env.loopStart;
      } else {
        done=true;
        break;
      }
      visits++;
      if (c.nStages<GP_CHAIN_MAX_STAGES+1) {
        c.stageX[c.nStages]=i/33103.4f;
        c.stageLevel[c.nStages]=level/128.0f;
        c.nStages++;
      }
    }
    i++;
  }
  // extend the last sampled value to the horizon
  while (sampleIdx<GP_ENV_SIM_POINTS) {
    c.x[sampleIdx]=i/33103.4f;
    c.level[sampleIdx++]=level/128.0f;
  }
  return &c;
}

static void addDashedLine(ImDrawList* dl, const ImVec2& p1, const ImVec2& p2, const ImU32 color, float seg=4.0f, float gap=3.0f) {
  ImVec2 d=ImVec2(p2.x-p1.x,p2.y-p1.y);
  float len=sqrtf(d.x*d.x+d.y*d.y);
  if (len<1.0f) return;
  ImVec2 step=ImVec2(d.x/len*(seg+gap),d.y/len*(seg+gap));
  int count=(int)(len/(seg+gap));
  for (int i=0; i<=count; i++) {
    ImVec2 a=ImVec2(p1.x+step.x*i,p1.y+step.y*i);
    ImVec2 b=ImVec2(a.x+d.x/len*seg,a.y+d.y/len*seg);
    if ((b.x-p1.x)*d.x+(b.y-p1.y)*d.y>len*len) {
      b=p2;
      dl->AddLine(a,b,color);
      break;
    }
    dl->AddLine(a,b,color);
  }
}

} // namespace

void FurnaceGUI::drawGPEnv(unsigned char init, const DivInstrumentGPEnvelope& env, const DivInstrumentGPEnvelope* rel, const ImVec2& size, bool freqAxis) {
  ImDrawList* dl=ImGui::GetWindowDrawList();
  ImGuiWindow* window=ImGui::GetCurrentWindow();

  ImVec2 minArea=window->DC.CursorPos;
  ImVec2 maxArea=ImVec2(minArea.x+size.x,minArea.y+size.y);
  ImRect rect=ImRect(minArea,maxArea);
  ImGuiStyle& style=ImGui::GetStyle();
  ImU32 color=ImGui::GetColorU32(uiColors[GUI_COLOR_FM_ENVELOPE]);
  ImU32 colorDim=ImGui::GetColorU32(ImVec4(uiColors[GUI_COLOR_FM_ENVELOPE].x,uiColors[GUI_COLOR_FM_ENVELOPE].y,uiColors[GUI_COLOR_FM_ENVELOPE].z,0.45f));
  ImU32 guide=ImGui::GetColorU32(ImGuiCol_TextDisabled);
  ImU32 frameColor=ImGui::GetColorU32(ImGuiCol_FrameBg);

  ImGui::ItemSize(size,style.FramePadding.y);
  if (!ImGui::ItemAdd(rect,ImGui::GetID((const void*)&env))) return;

  ImGui::RenderFrame(rect.Min,rect.Max,frameColor,true,style.FrameRounding);

  const bool withRel=(rel!=NULL && !rel->point.empty());
  const float offX=withRel?0.55f:1.0f;

  const GpChainSim* atk=gpChainSim(init,env);
  const GpChainSim* rls=NULL;
  if (withRel) {
    unsigned char from=(unsigned char)(atk->level[GP_ENV_SIM_POINTS-1]+0.5f);
    rls=gpChainSim(from,*rel);
  }

  auto yOf=[&](float level) -> float {
    return ImLerp(rect.Min.y,rect.Max.y,1.0f-(level/255.0f));
  };
  auto xOfAtk=[&](float t, float total) -> float {
    float f=(total>0.0001f)?(t/total):1.0f;
    if (f>1.0f) f=1.0f;
    return ImLerp(rect.Min.x,rect.Max.x,offX*f);
  };
  auto xOfRel=[&](float t, float total) -> float {
    float f=(total>0.0001f)?(t/total):1.0f;
    if (f>1.0f) f=1.0f;
    return ImLerp(rect.Min.x,rect.Max.x,offX+(1.0f-offX)*f);
  };

  const float atkTotal=atk->x[GP_ENV_SIM_POINTS-1];
  const float relTotal=rls?rls->x[GP_ENV_SIM_POINTS-1]:0.0f;

  // guides: initial level and the levels of all stages
  addDashedLine(dl,ImVec2(rect.Min.x+2,yOf(init)),ImVec2(rect.Max.x-2,yOf(init)),guide,3.0f,3.0f);

  // attack/hold curve
  ImVec2 prev=ImVec2(xOfAtk(atk->x[0],atkTotal),yOf(atk->level[0]));
  for (int i=1; i<GP_ENV_SIM_POINTS; i++) {
    ImVec2 cur=ImVec2(xOfAtk(atk->x[i],atkTotal),yOf(atk->level[i]));
    addAALine(dl,prev,cur,color);
    prev=cur;
  }
  // stage boundary markers
  for (int s=0; s<atk->nStages; s++) {
    ImVec2 p=ImVec2(xOfAtk(atk->stageX[s],atkTotal),yOf(atk->stageLevel[s]));
    dl->AddCircleFilled(p,2.5f*dpiScale,color);
  }

  // note-off marker + release curve
  if (withRel && rls) {
    float xOff=ImLerp(rect.Min.x,rect.Max.x,offX);
    addDashedLine(dl,ImVec2(xOff,rect.Min.y+2),ImVec2(xOff,rect.Max.y-2),guide,3.0f,3.0f);
    prev=ImVec2(xOfRel(rls->x[0],relTotal),yOf(rls->level[0]));
    for (int i=1; i<GP_ENV_SIM_POINTS; i++) {
      ImVec2 cur=ImVec2(xOfRel(rls->x[i],relTotal),yOf(rls->level[i]));
      addAALine(dl,prev,cur,colorDim);
      prev=cur;
    }
  }

  // captions
  char cap[64];
  if (atk->looped) {
    snprintf(cap,sizeof(cap),"loop");
  } else {
    snprintf(cap,sizeof(cap),"%.2f s",atkTotal);
  }
  dl->AddText(ImVec2(rect.Min.x+6*dpiScale,rect.Min.y+4*dpiScale),guide,cap);
  if (withRel && rls) {
    if (rls->looped) {
      snprintf(cap,sizeof(cap),"rel: loop");
    } else {
      snprintf(cap,sizeof(cap),"rel: %.2f s",relTotal);
    }
    ImVec2 ts=ImGui::CalcTextSize(cap);
    dl->AddText(ImVec2(rect.Max.x-ts.x-6*dpiScale,rect.Min.y+4*dpiScale),guide,cap);
  }
  // cutoff-frequency axis along the right edge (filter graphs)
  if (freqAxis) {
    const unsigned char marks[3]={64,128,192};
    for (unsigned char lv: marks) {
      char hz[32];
      gpFmtHz(hz,sizeof(hz),gpCutHz(lv));
      ImVec2 ts=ImGui::CalcTextSize(hz);
      float y=yOf((float)lv);
      if (y-ts.y*0.5f<rect.Min.y+2.0f*dpiScale) y=rect.Min.y+2.0f*dpiScale+ts.y*0.5f;
      if (y+ts.y*0.5f>rect.Max.y-2.0f*dpiScale) y=rect.Max.y-2.0f*dpiScale-ts.y*0.5f;
      dl->AddText(ImVec2(rect.Max.x-ts.x-6*dpiScale,y-ts.y*0.5f),guide,hz);
    }
  }
}

void FurnaceGUI::insEditGP(DivInstrument* ins) {
  static const unsigned char gpMax127=127;
  static const unsigned char gpMax255=255;

  static int selVol=0, selRel=0, selCut=0;

  DivInstrumentGP& gp=ins->gp;

  // shared stage-list editor (isCut: the level row of the filter chain also
  // shows the approximate cutoff frequency for the level)
  auto stageList=[&](DivInstrumentGPEnvelope& env, int& sel, const char* id, bool allowLoop, unsigned char from0, bool isCut=false) {
    char idShape[64];
    if (env.point.empty()) env.point.push_back(DivInstrumentGPPoint(0,0xba));
    if (sel<0 || sel>=(int)env.point.size()) sel=0;

    // per-chain unique ImGui IDs (this editor is instanced three times)
    char idAdd[80], idDel[80], idUp[80], idDown[80];
    char idLvl[64], idRate[64], idFam[64], idLoop[64], idLs[64], idLe[64];
    snprintf(idAdd,sizeof(idAdd),ICON_FA_PLUS "##addGP_%s",id);
    snprintf(idDel,sizeof(idDel),ICON_FA_MINUS "##delGP_%s",id);
    snprintf(idUp,sizeof(idUp),ICON_FA_CARET_UP "##upGP_%s",id);
    snprintf(idDown,sizeof(idDown),ICON_FA_CARET_DOWN "##downGP_%s",id);
    snprintf(idLvl,sizeof(idLvl),"##GPlvl_%s",id);
    snprintf(idRate,sizeof(idRate),"##GPrate_%s",id);
    snprintf(idLoop,sizeof(idLoop),"##GPloop_%s",id);
    snprintf(idLs,sizeof(idLs),"##GPls_%s",id);
    snprintf(idLe,sizeof(idLe),"##GPle_%s",id);
    snprintf(idShape,sizeof(idShape),"Exponential##GPshape_%s",id);
    snprintf(idFam,sizeof(idFam),"##GPfam_%s",id);

    float rowH=ImGui::GetFrameHeightWithSpacing();
    ImGui::BeginChild(id,ImVec2(0,rowH*3.5f),true);
    for (int i=0; i<(int)env.point.size(); i++) {
      char lab[64];
      if (env.point[i].rate>=0xb0) {
        snprintf(lab,sizeof(lab),"%d: lvl %3d %c %2d###%s%d",i+1,env.point[i].level,
                 "FEDCB"[gpExpFamilyIdx(env.point[i].rate)],gpExpSpeedIdx(env.point[i].rate),id,i);
      } else {
        snprintf(lab,sizeof(lab),"%d: lvl %3d spd %3d###%s%d",i+1,env.point[i].level,env.point[i].rate,id,i);
      }
      if (ImGui::Selectable(lab,sel==i)) sel=i;
    }
    ImGui::EndChild();

    if (ImGui::SmallButton(idAdd)) {
      if (env.point.size()<255) {
        DivInstrumentGPPoint np=env.point[sel];
        env.point.insert(env.point.begin()+sel+1,np);
        sel++;
        PARAMETER;
      }
    }
    ImGui::SetItemTooltip("%s",_("add a stage after the selected one"));
    ImGui::SameLine();
    if (ImGui::SmallButton(idDel)) {
      if (env.point.size()>1) {
        env.point.erase(env.point.begin()+sel);
        if (sel>=(int)env.point.size()) sel=(int)env.point.size()-1;
        PARAMETER;
      }
    }
    ImGui::SetItemTooltip("%s",_("remove the selected stage"));
    ImGui::SameLine();
    if (ImGui::SmallButton(idUp)) {
      if (sel>0) {
        DivInstrumentGPPoint tmp=env.point[sel];
        env.point[sel]=env.point[sel-1];
        env.point[sel-1]=tmp;
        sel--;
        PARAMETER;
      }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(idDown)) {
      if (sel+1<(int)env.point.size()) {
        DivInstrumentGPPoint tmp=env.point[sel];
        env.point[sel]=env.point[sel+1];
        env.point[sel+1]=tmp;
        sel++;
        PARAMETER;
      }
    }

    DivInstrumentGPPoint& p=env.point[sel];

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Level"));
    ImGui::SameLine();
    if (isCut) {
      char hz[32];
      gpFmtHz(hz,sizeof(hz),gpCutHz(p.level));
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-76.0f*dpiScale);
      P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&gpMax255)) rightClickable
      ImGui::SetItemTooltip("%s",_("target level of this stage; the caption shows its approximate cutoff frequency"));
      ImGui::SameLine();
      ImGui::TextDisabled("%s",hz);
    } else {
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
      P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&gpMax255)) rightClickable
    }

    // shape: checked = exponential (proportional branch 0xB0..0xFF), off =
    // linear (constant-speed branch 0x00..0xAF).  It picks the speed range.
    const bool gpExpNow=(p.rate>=0xb0);
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Shape"));
    ImGui::SameLine();
    bool gpExp=gpExpNow;
    P(ImGui::Checkbox(idShape,&gpExp))
    if (gpExp!=gpExpNow) {
      p.rate=gpSpeedMatch(p.rate,gpExp);
      PARAMETER;
    }
    ImGui::SetItemTooltip("%s",_("on: exponential curve (fast start, slow settle)\noff: linear ramp (constant speed)"));

    // type (exponential only): the family = clock tap - F (every 128 frames,
    // coarse steps) .. B (every frame, smooth); right = finer/faster.
    if (gpExpNow) {
      ImGui::AlignTextToFramePadding();
      ImGui::Text("%s",_("Type"));
      ImGui::SameLine();
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-130.0f*dpiScale);
      int fam=gpExpFamilyIdx(p.rate);
      int famMax=4;
      if (CWSliderScalar(idFam,ImGuiDataType_S32,&fam,&_ZERO,&famMax)) {
        p.rate=gpExpByte(fam,gpExpSpeedIdx(p.rate));
        PARAMETER;
      }
      rightClickable
      ImGui::SetItemTooltip("%s",_("exponential type (clock tap): how often the level updates.\nF = every 128 frames (coarse steps) ... B = every frame (smooth)"));
      ImGui::SameLine();
      static const char* const famCap[5]={"F: 128 frames","E: 64 frames","D: 16 frames","C: 4 frames","B: 1 frame"};
      ImGui::TextDisabled("%s",famCap[gpExpFamilyIdx(p.rate)]);
    }

    // speed: slider position only - 0 = slowest, max = fastest (instant).
    // 0..175 on the linear branch (the byte itself), 0..15 on the exponential
    // one (the byte order xB..xF, x0..xA); the file keeps the raw byte.
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Speed"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
    int spd=gpExpNow?gpExpSpeedIdx(p.rate):p.rate;
    int spdMax=gpExpNow?15:175;
    if (CWSliderScalar(idRate,ImGuiDataType_S32,&spd,&_ZERO,&spdMax)) {
      if (gpExpNow) {
        p.rate=gpExpByte(gpExpFamilyIdx(p.rate),spd);
      } else {
        p.rate=(unsigned char)((spd<0)?0:((spd>175)?175:spd));
      }
      PARAMETER;
    }
    rightClickable
    char tip[128];
    if (gpExpNow) {
      snprintf(tip,sizeof(tip),_("0 = slowest (xB), 15 = fastest (xA = instant).\ninternal rate byte: %02X"),p.rate);
    } else {
      snprintf(tip,sizeof(tip),_("0 = slowest, max = fastest (instant).\ninternal rate byte: %02X"),p.rate);
    }
    ImGui::SetItemTooltip("%s",tip);
    ImGui::SameLine();
    char cap[32];
    unsigned char from=(sel>0)?env.point[sel-1].level:from0;
    gpFormatMs(cap,sizeof(cap),gpRampMs(from,p.level,p.rate));
    ImGui::TextDisabled("%s",cap);

    if (allowLoop) {
      bool loopOn=(env.loopEnd!=255);
      if (ImGui::Checkbox(idLoop,&loopOn)) {
        if (loopOn) {
          env.loopStart=0;
          env.loopEnd=(unsigned char)(env.point.size()-1);
        } else {
          env.loopStart=255;
          env.loopEnd=255;
        }
        PARAMETER;
      }
      ImGui::SameLine();
      ImGui::Text("%s",_("Loop"));
      if (loopOn) {
        int ls=env.loopStart;
        int le=env.loopEnd;
        ImGui::SameLine();
        ImGui::SetNextItemWidth(40.0f*dpiScale);
        if (ImGui::SliderInt(idLs,&ls,0,(int)env.point.size()-1)) {
          env.loopStart=(unsigned char)ls;
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("loop start stage"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(40.0f*dpiScale);
        if (ImGui::SliderInt(idLe,&le,0,(int)env.point.size()-1)) {
          env.loopEnd=(unsigned char)le;
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("loop end stage (inclusive)"));
      }
    }
  };

  if (ImGui::BeginTabItem("Roland GP")) {
    // envelopes in their own sub-tabs (the editors do not get in each
    // other's way); the graph sits at the top of each page, full width
    if (ImGui::BeginTabBar("GPEnvTabs")) {
      if (ImGui::BeginTabItem(_("Volume"))) {
        drawGPEnv(gp.volInit,gp.vol,gp.relEnable?&gp.rel:NULL,ImVec2(ImGui::GetContentRegionAvail().x,140.0f*dpiScale));
        ImGui::Spacing();

        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Initial"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        P(CWSliderScalar("##GPVolInit",ImGuiDataType_U8,&gp.volInit,&_ZERO,&gpMax255)) rightClickable
        ImGui::SetItemTooltip("%s",_("the volume envelope starts from this level (0-255; 255 is full volume)"));

        ImGui::Spacing();
        P(ImGui::Checkbox(_("Use envelope"),&gp.volEnvEnable))
        ImGui::SetItemTooltip("%s",_("when off the volume envelope chain is not run at all:\nthe volume simply holds the Initial level, and the\nVolume Ramp Speed / Volume Ramp Target macros drive the ramp instead"));
        ImGui::BeginDisabled(!gp.volEnvEnable);
        stageList(gp.vol,selVol,"GPVolStages",true,gp.volInit);
        ImGui::EndDisabled();

        ImGui::Spacing();
        ImGui::TextDisabled("%s",_("Release (on note-off)"));
        P(ImGui::Checkbox(_("Fade out on note-off"),&gp.relEnable))
        ImGui::BeginDisabled(!gp.relEnable);
        stageList(gp.rel,selRel,"GPRelStages",true,(unsigned char)(gpChainSim(gp.volInit,gp.vol)->level[GP_ENV_SIM_POINTS-1]+0.5f));
        ImGui::EndDisabled();

        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Filter"))) {
        drawGPEnv(gp.cutInit,gp.cut,NULL,ImVec2(ImGui::GetContentRegionAvail().x,140.0f*dpiScale),true);
        ImGui::Spacing();

        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Initial"));
        ImGui::SameLine();
        {
          char hz[32];
          gpFmtHz(hz,sizeof(hz),gpCutHz(gp.cutInit));
          ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-76.0f*dpiScale);
          P(CWSliderScalar("##GPCutInit",ImGuiDataType_U8,&gp.cutInit,&_ZERO,&gpMax255)) rightClickable
          ImGui::SetItemTooltip("%s",_("cutoff level (0-255): the envelope sweeps through these levels\nthe caption shows the approximate cutoff frequency (measured from the chip's filter math)\nwith Damping 0 the filter self-oscillates at this frequency"));
          ImGui::SameLine();
          ImGui::TextDisabled("%s",hz);
        }

        P(ImGui::Checkbox(_("Use envelope"),&gp.cutEnvEnable))
        ImGui::SetItemTooltip("%s",_("when off the filter envelope chain is not run at all:\nthe cutoff simply holds the Initial level, and the\nCutoff / Resonance macros drive the filter instead"));

        // Cutoff macro scale. The 0..255 legacy byte can only express
        // level<<7, which lands on 129 distinct cutoff frequencies; the full
        // range sends the TVF coefficient index instead. Measured in
        // test/gp/probe_cutoffres.cpp: 8193 distinct cutoffs, 0 Hz to about
        // 5517 Hz, roughly 0.5 Hz per step.
        {
          int scale=gp.cutMacroWide?1:0;
          ImGui::AlignTextToFramePadding();
          ImGui::Text("%s",_("Cutoff macro scale"));
          ImGui::SameLine();
          ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
          P(CWSliderScalar("##GPCutMacroScale",ImGuiDataType_S32,&scale,&_ZERO,&_ONE,
                           scale?_("full range (0-8192)"):_("legacy level (0-255)")))
          if (scale!=(gp.cutMacroWide?1:0)) { MARK_MODIFIED gp.cutMacroWide=(scale!=0); }
          ImGui::SetItemTooltip("%s",_("how the Cutoff macro's values are read (Macros tab):\nlegacy level (0-255): the level byte the envelope uses. It is\n  written as level<<7, so it reaches only 129 distinct cutoff\n  frequencies - the filter's fine steps are lost. This is what\n  every module saved before this option existed means, so old\n  songs keep sounding exactly the same.\nfull range (0-8192): the value IS the TVF coefficient index, which\n  reaches 8193 distinct cutoffs (0 Hz to about 5517 Hz). The chip\n  itself clamps the level register at target<<7, so 8193 is the real\n  maximum even though the register expresses 8256.\nonly relevant while \"Use envelope\" above is off - with the envelope\non, it owns the cutoff and the Cutoff macro is ignored."));
        }
        ImGui::BeginDisabled(!gp.cutEnvEnable);
        stageList(gp.cut,selCut,"GPCutStages",true,gp.cutInit,true);
        ImGui::EndDisabled();

        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Damping"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-72.0f*dpiScale);
        P(CWSliderScalar("##GPCutDamp",ImGuiDataType_U8,&gp.cutDamp,&_ZERO,&gpMax127)) rightClickable
        ImGui::SameLine();
        if (gp.cutDamp==0) {
          ImGui::TextDisabled("%s","self-osc");
        } else {
          ImGui::TextDisabled("Q %.2f",128.0f/(float)gp.cutDamp);
        }
        ImGui::SetItemTooltip("%s",_("TVF damping feedback (1/Q):\n0 = none - the filter self-oscillates at the cutoff frequency\n32 = Q 4 (strong resonance), 64 = Q 2, 127 = Q 1 (heavy damping)\nall cutoff x damping settings are stable"));

        P(ImGui::Checkbox(_("Highpass tap (v3)"),&gp.cutHighpass))
        ImGui::SetItemTooltip("%s",_("off = lowpass output\non = highpass output"));

        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }

    ImGui::EndTabItem();
  }

  // sample map + macros
  insEditGenericSample(ins,255,255);
}
