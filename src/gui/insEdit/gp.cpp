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

// ---------------------------------------------------------------------------
// Roland GP (SC-55 family) TV envelope preview.
//
// The GP's TvVolume/TvCutoff ramps are simulated here with the exact integer
// math of the chip (gpLib's calcTv, steady-state nfs=1) so the drawn curve
// matches what the hardware will do.
// ---------------------------------------------------------------------------

#define GP_ENV_SIM_POINTS 256
#define GP_ENV_MAX_ITER (33103*6)
#define GP_ENV_RATE_INSTANT 0xba

namespace {

struct GpTvShape {
  int clock, exponential, shiftLinear, shiftShaped, preshift;
};

static GpTvShape gpTvShape(int speed) {
  bool w1=(speed&0xf0)==0;
  bool w2=w1||(speed&0x10)!=0;
  bool w3=((speed&0x80)==0)||((speed&0x40)==0&&(!w2||(speed&0x20)==0));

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

static inline int gpSar(int v, int s) {
  return v>>s;
}

// one calcTv write (dither terms omitted)
static int gpTvStep(int level, int target, const GpTvShape& sh, int tv) {
  static const int writeMask[4]={3,15,63,127};
  const int write=(sh.clock==4)?1:((tv&writeMask[sh.clock])==0);
  const int sum1=(target<<11)-(level<<4);

  if (!sh.exponential) {
    const int shifted=gpSar(sum1,sh.shiftLinear)-sum1;
    const int sum2=(target<<11)+shifted;
    if (write) level=(sum2>>4)&0x7fff;
  } else {
    const bool neg=(sum1&0x80000)!=0;
    int preshift=sh.preshift;
    if (neg) preshift^=~0x3f;

    int sum2=gpSar(preshift,sh.shiftShaped);
    sum2+=(level<<4);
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

struct GpEnvCache {
  int key; // init | target<<8 | rate<<16
  int settleIter;
  float level[GP_ENV_SIM_POINTS]; // 0..127
  bool used;
};

static GpEnvCache gpEnvCache[8];

// simulate the ramp; returns settle time in iterations (0 = frozen)
static const GpEnvCache* gpEnvSim(unsigned char init, unsigned char target, unsigned char rate) {
  const int key=(int)init|((int)target<<8)|((int)rate<<16);
  for (GpEnvCache& c: gpEnvCache) {
    if (c.used && c.key==key) return &c;
  }

  GpEnvCache& c=gpEnvCache[key&7];
  c.used=true;
  c.key=key;
  c.settleIter=0;

  const GpTvShape sh=gpTvShape(rate);
  int level=init<<7;
  const int targetLevel=target<<7;
  int settle=0;

  // sample the curve at ~iteration slots; keep a dense early window so fast
  // ramps are drawn accurately, then progressively sparser.
  int nextSample=0;
  int sampleIdx=0;
  float sampleStep=1.0f;

  for (int i=0; i<GP_ENV_MAX_ITER && sampleIdx<GP_ENV_SIM_POINTS; i++) {
    if (i>=nextSample) {
      c.level[sampleIdx++]=level/128.0f;
      // grow the sampling window: 128 points in the first 30ms, then stretch
      float t=i/33103.4f;
      sampleStep=(t<0.03f)?(0.03f*33103.4f/GP_ENV_SIM_POINTS):(t*3.0f/GP_ENV_SIM_POINTS);
      if (sampleStep<1.0f) sampleStep=1.0f;
      nextSample=i+(int)sampleStep;
    }
    level=gpTvStep(level,target,sh,i);
    // the linear branch converges asymptotically (stops within 1 LSB)
    if (settle==0 && abs(level-targetLevel)<=1) {
      settle=i+1;
    }
  }
  while (sampleIdx<GP_ENV_SIM_POINTS) {
    c.level[sampleIdx++]=level/128.0f;
  }

  // settle==0: either frozen at the initial level or slower than the window
  if (settle==0) {
    settle=(abs(level-(init<<7))<=1)?-1:-2;
  }
  c.settleIter=settle;
  return &c;
}

static float gpEnvTimeMs(unsigned char init, unsigned char target, unsigned char rate) {
  const GpEnvCache* c=gpEnvSim(init,target,rate);
  if (c->settleIter==-1) return -1.0f; // frozen
  if (c->settleIter==-2) return 6000.0f; // slower than the 6s window
  return (c->settleIter/33103.4f)*1000.0f;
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

void FurnaceGUI::drawGPEnv(unsigned char init, unsigned char target, unsigned char rate, bool relEnable, unsigned char relRate, const ImVec2& size) {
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
  if (!ImGui::ItemAdd(rect,ImGui::GetID("gpEnv"))) return;

  ImGui::RenderFrame(rect.Min,rect.Max,frameColor,true,style.FrameRounding);

  const float offX=relEnable?0.55f:1.0f;

  // time axis: attack occupies [0, offX], release (if any) [offX, 1]
  const GpEnvCache* atk=gpEnvSim(init,target,rate);
  const GpEnvCache* rel=relEnable?gpEnvSim(target,0,relRate):NULL;
  float atkMs=gpEnvTimeMs(init,target,rate);
  float relMs=relEnable?gpEnvTimeMs(target,0,relRate):0.0f;

  auto yOf=[&](float level) -> float {
    return ImLerp(rect.Min.y,rect.Max.y,1.0f-(level/127.0f));
  };
  auto xOfAtk=[&](int i) -> float {
    return ImLerp(rect.Min.x,rect.Max.x,offX*((float)i/(float)(GP_ENV_SIM_POINTS-1)));
  };
  auto xOfRel=[&](int i) -> float {
    return ImLerp(rect.Min.x,rect.Max.x,offX+(1.0f-offX)*((float)i/(float)(GP_ENV_SIM_POINTS-1)));
  };

  // guides: initial level and target level
  addDashedLine(dl,ImVec2(rect.Min.x+2,yOf(init)),ImVec2(rect.Max.x-2,yOf(init)),guide,3.0f,3.0f);
  if (target!=init) {
    addDashedLine(dl,ImVec2(rect.Min.x+2,yOf(target)),ImVec2(rect.Max.x-2,yOf(target)),guide,3.0f,3.0f);
  }

  // attack curve
  ImVec2 prev=ImVec2(xOfAtk(0),yOf(atk->level[0]));
  for (int i=1; i<GP_ENV_SIM_POINTS; i++) {
    ImVec2 cur=ImVec2(xOfAtk(i),yOf(atk->level[i]));
    addAALine(dl,prev,cur,color);
    prev=cur;
  }

  // note-off marker + release curve
  if (relEnable && rel) {
    float xOff=ImLerp(rect.Min.x,rect.Max.x,offX);
    addDashedLine(dl,ImVec2(xOff,rect.Min.y+2),ImVec2(xOff,rect.Max.y-2),guide,3.0f,3.0f);
    prev=ImVec2(xOfRel(0),yOf(rel->level[0]));
    for (int i=1; i<GP_ENV_SIM_POINTS; i++) {
      ImVec2 cur=ImVec2(xOfRel(i),yOf(rel->level[i]));
      addAALine(dl,prev,cur,colorDim);
      prev=cur;
    }
  }

  // captions
  char cap[64];
  if (atkMs<0.0f) {
    snprintf(cap,sizeof(cap),"freeze");
  } else if (atkMs<0.1f) {
    snprintf(cap,sizeof(cap),"instant");
  } else if (atkMs<1000.0f) {
    snprintf(cap,sizeof(cap),"%.1f ms",atkMs);
  } else {
    snprintf(cap,sizeof(cap),"%.2f s",atkMs/1000.0f);
  }
  dl->AddText(ImVec2(rect.Min.x+6*dpiScale,rect.Min.y+4*dpiScale),guide,cap);
  if (relEnable) {
    if (relMs<0.0f) {
      snprintf(cap,sizeof(cap),"rel: freeze");
    } else if (relMs<0.1f) {
      snprintf(cap,sizeof(cap),"rel: instant");
    } else if (relMs<1000.0f) {
      snprintf(cap,sizeof(cap),"rel: %.1f ms",relMs);
    } else {
      snprintf(cap,sizeof(cap),"rel: %.2f s",relMs/1000.0f);
    }
    ImVec2 ts=ImGui::CalcTextSize(cap);
    dl->AddText(ImVec2(rect.Max.x-ts.x-6*dpiScale,rect.Min.y+4*dpiScale),guide,cap);
  }
}

void FurnaceGUI::insEditGP(DivInstrument* ins) {
  static const unsigned char gpMax127=127;
  static const unsigned char gpMax255=255;

  if (ImGui::BeginTabItem("Roland GP")) {
    if (ImGui::BeginTable("GPParams",2)) {
      ImGui::TableSetupColumn("c0",ImGuiTableColumnFlags_WidthStretch,0.55f);
      ImGui::TableSetupColumn("c1",ImGuiTableColumnFlags_WidthStretch,0.45f);

      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      if (ImGui::BeginTable("GPParamsI",2)) {
        ImGui::TableSetupColumn("ci0",ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("ci1",ImGuiTableColumnFlags_WidthStretch);

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s",_("Volume Envelope"));
        ImGui::TableNextColumn();

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Initial"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        P(CWSliderScalar("##GPVolInit",ImGuiDataType_U8,&ins->gp.envVolInit,&_ZERO,&gpMax127)) rightClickable

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Target"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        P(CWSliderScalar("##GPVolTarget",ImGuiDataType_U8,&ins->gp.envVolTarget,&_ZERO,&gpMax127)) rightClickable

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Rate"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
        P(CWSliderScalar("##GPVolRate",ImGuiDataType_U8,&ins->gp.envVolRate,&_ZERO,&gpMax255)) rightClickable
        ImGui::SetItemTooltip("%s",_("0 = freeze, 0xBA = instant.\nrate/shape byte of the chip's TV envelope"));
        ImGui::SameLine();
        float ms=gpEnvTimeMs(ins->gp.envVolInit,ins->gp.envVolTarget,ins->gp.envVolRate);
        if (ms<0.0f) {
          ImGui::TextDisabled("%s",_("freeze"));
        } else if (ms<0.1f) {
          ImGui::TextDisabled("%s",_("instant"));
        } else if (ms<1000.0f) {
          ImGui::TextDisabled("%.1f ms",ms);
        } else {
          ImGui::TextDisabled("%.2f s",ms/1000.0f);
        }

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s",_("Release"));
        ImGui::TableNextColumn();

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Enable"));
        ImGui::TableNextColumn();
        P(ImGui::Checkbox(_("Fade out on note-off"),&ins->gp.relEnable))

        ImGui::BeginDisabled(!ins->gp.relEnable);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Release Rate"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
        P(CWSliderScalar("##GPRelRate",ImGuiDataType_U8,&ins->gp.relRate,&_ZERO,&gpMax255)) rightClickable
        ImGui::SetItemTooltip("%s",_("rate/shape byte used to fade the volume to zero on note-off"));
        ImGui::SameLine();
        ms=gpEnvTimeMs(ins->gp.envVolTarget,0,ins->gp.relRate);
        if (ms<0.0f) {
          ImGui::TextDisabled("%s",_("freeze"));
        } else if (ms<0.1f) {
          ImGui::TextDisabled("%s",_("instant"));
        } else if (ms<1000.0f) {
          ImGui::TextDisabled("%.1f ms",ms);
        } else {
          ImGui::TextDisabled("%.2f s",ms/1000.0f);
        }
        ImGui::EndDisabled();

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s",_("Filter Envelope"));
        ImGui::TableNextColumn();

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Initial"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        P(CWSliderScalar("##GPCutInit",ImGuiDataType_U8,&ins->gp.envCutInit,&_ZERO,&gpMax127)) rightClickable
        ImGui::SetItemTooltip("%s",_("the filter coefficient level: 1 = wide open, higher = darker/resonant"));

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Target"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        P(CWSliderScalar("##GPCutTarget",ImGuiDataType_U8,&ins->gp.envCutTarget,&_ZERO,&gpMax127)) rightClickable

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::Text(_("Rate"));
        ImGui::TableNextColumn();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
        P(CWSliderScalar("##GPCutRate",ImGuiDataType_U8,&ins->gp.envCutRate,&_ZERO,&gpMax255)) rightClickable
        ImGui::SameLine();
        ms=gpEnvTimeMs(ins->gp.envCutInit,ins->gp.envCutTarget,ins->gp.envCutRate);
        if (ms<0.0f) {
          ImGui::TextDisabled("%s",_("freeze"));
        } else if (ms<0.1f) {
          ImGui::TextDisabled("%s",_("instant"));
        } else if (ms<1000.0f) {
          ImGui::TextDisabled("%.1f ms",ms);
        } else {
          ImGui::TextDisabled("%.2f s",ms/1000.0f);
        }

        ImGui::EndTable();
      }

      ImGui::TableNextColumn();
      float gw=ImGui::GetContentRegionAvail().x;

      ImGui::TextDisabled("%s",_("Volume"));
      drawGPEnv(ins->gp.envVolInit,ins->gp.envVolTarget,ins->gp.envVolRate,ins->gp.relEnable,ins->gp.relRate,ImVec2(gw,96.0f*dpiScale));

      ImGui::TextDisabled("%s",_("Filter"));
      drawGPEnv(ins->gp.envCutInit,ins->gp.envCutTarget,ins->gp.envCutRate,false,0,ImVec2(gw,72.0f*dpiScale));

      ImGui::EndTable();
    }

    ImGui::EndTabItem();
  }

  // sample map + macros
  insEditGenericSample(ins);
}
