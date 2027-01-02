/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2026 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * along with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "insEditCommon.h"
#include "IconsFontAwesome4.h"
#include "../intConst.h"
#include <imgui.h>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Roland LA32 partial editor (synth + PCM partials).
//
// Each partial has two chip envelope ramps: ramp A offsets the synth
// cutoff, ramp B is the amplitude. Stages are (level, rate) pairs whose
// step doubles every +8 of rate (measured in test/la32/probe_la32.cpp);
// the caption next to the rate slider shows the stage's approximate
// duration in milliseconds at 32 kHz, and the graph at the top of each
// envelope page simulates the chain (both ramps are linear in the
// level, so the drawn curve is the exact chip trajectory).
// ---------------------------------------------------------------------------

namespace {

// approximate duration (in ms) of a ramp stage at the 32 kHz chip rate.
// the counter steps by 8 * 2^(rate/8) per frame (core rampStepSize) and
// the level travels |delta| * 2^18 counter units (the level lives in
// bits 25:18). a stage that does not move (delta 0) has no duration of
// its own, so the full-range (0-255) time at this rate is shown instead
// - that is what the speed slider is being adjusted against.
float la32RampMs(int from, int to, int rate) {
  if (rate <= 0) return -1.0f; // never arrives
  int delta = to - from;
  if (delta < 0) delta = -delta;
  if (delta == 0) delta = 255;
  double step = 8.0 * pow(2.0, rate / 8.0);
  double frames = (delta * 262144.0) / step;
  return (float)(frames * 1000.0 / 32000.0);
}

void la32FmtMs(char* buf, size_t sz, float ms) {
  if (ms < 0.0f) {
    snprintf(buf, sz, "hold");
  } else if (ms < 1.0f) {
    snprintf(buf, sz, "<1ms");
  } else if (ms < 1000.0f) {
    snprintf(buf, sz, "%.0fms", ms);
  } else {
    snprintf(buf, sz, "%.2fs", ms / 1000.0f);
  }
}

// --- chain simulation for the graph ----------------------------------------
// The ramps are linear in the level (constant counter velocity), so
// each stage is a straight segment over its exact duration.

struct LaEnvSim {
  static const int MAXP=1024;
  static const int MAXST=512;
  float x[MAXP];    // seconds
  float lvl[MAXP];  // 0..255
  int n=0;
  float stageX[MAXST];
  float stageLvl[MAXST];
  int nStages=0;
  bool looped=false;
  bool held=false;
  float total=0.0f; // seconds (last x)
};

void laSimPush(LaEnvSim& s, float t, float l) {
  if (s.n>=LaEnvSim::MAXP) return;
  if (s.n>0 && s.x[s.n-1]==t && s.lvl[s.n-1]==l) return;
  s.x[s.n]=t;
  s.lvl[s.n]=l;
  s.n++;
}

void laSimMark(LaEnvSim& s, float t, float l) {
  if (s.nStages>=LaEnvSim::MAXST) return;
  s.stageX[s.nStages]=t;
  s.stageLvl[s.nStages]=l;
  s.nStages++;
}

LaEnvSim laChainSim(unsigned char init, const DivInstrumentLA32Envelope& env) {
  LaEnvSim s;
  float t=0.0f;
  float lvl=(float)init;
  laSimPush(s,t,lvl);
  laSimMark(s,t,lvl);
  if (env.point.empty()) return s;

  const bool looped=(env.loopEnd!=255 && env.loopEnd<(int)env.point.size() &&
                     env.loopStart<=env.loopEnd && env.loopStart<(int)env.point.size());
  s.looped=looped;
  const float HORIZON=8.0f;

  int pos=0;
  int wraps=0;
  bool done=false;
  while (!done && s.n<LaEnvSim::MAXP) {
    const DivInstrumentLA32Point& pt=env.point[pos];
    float from=lvl;
    float to=(float)pt.level;
    if (pt.rate<=0) {
      s.held=true;
      laSimPush(s,t+0.5f,lvl);
      t+=0.5f;
      break;
    }
    float step=8.0f*powf(2.0f,(float)pt.rate/8.0f);
    float dur=fabsf(to-from)*262144.0f/step/32000.0f;
    float frac=1.0f;
    if (t+dur>HORIZON) {
      frac=(dur>0.0f)?(HORIZON-t)/dur:0.0f;
      if (frac<0.0f) frac=0.0f;
    }
    if (dur>0.0f && frac>0.0f) {
      const int NP=16;
      float realDur=dur*frac;
      float realTo=from+(to-from)*frac;
      for (int k=1; k<=NP; k++) {
        float tt=realDur*(float)k/(float)NP;
        laSimPush(s,t+tt,from+(realTo-from)*tt/realDur);
      }
      t+=realDur;
      lvl=realTo;
    }
    laSimPush(s,t,lvl);
    laSimMark(s,t,lvl);
    if (frac<1.0f || t>=HORIZON) break;
    if (pos+1<(int)env.point.size()) {
      pos++;
    } else if (looped) {
      wraps++;
      if (wraps>=2) break;
      pos=env.loopStart;
    } else {
      break;
    }
  }

  if (!s.held && s.n>0 && s.n<LaEnvSim::MAXP) {
    float ext=t+0.02f+0.1f*t;
    if (ext>HORIZON+1.0f) ext=HORIZON+1.0f;
    if (ext>t) laSimPush(s,ext,lvl);
  }
  s.total=(s.n>0)?s.x[s.n-1]:0.0f;
  return s;
}

void addDashedLine(ImDrawList* dl, const ImVec2& p1, const ImVec2& p2, const ImU32 color, float seg=4.0f, float gap=3.0f) {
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

} // anonymous namespace

void FurnaceGUI::drawLA32Env(unsigned char init, const DivInstrumentLA32Envelope& env, const DivInstrumentLA32Envelope* rel, const ImVec2& size) {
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

  LaEnvSim atk=laChainSim(init,env);
  LaEnvSim rls;
  bool haveRls=false;
  if (withRel) {
    unsigned char from=atk.n>0?(unsigned char)(atk.lvl[atk.n-1]+0.5f):init;
    rls=laChainSim(from,*rel);
    haveRls=rls.n>1;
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

  const float atkTotal=atk.total;
  const float relTotal=haveRls?rls.total:0.0f;

  // guides: initial level
  addDashedLine(dl,ImVec2(rect.Min.x+2,yOf((float)init)),ImVec2(rect.Max.x-2,yOf((float)init)),guide,3.0f,3.0f);

  // attack/hold curve
  if (atk.n>1) {
    ImVec2 prev=ImVec2(xOfAtk(atk.x[0],atkTotal),yOf(atk.lvl[0]));
    for (int i=1; i<atk.n; i++) {
      ImVec2 cur=ImVec2(xOfAtk(atk.x[i],atkTotal),yOf(atk.lvl[i]));
      addAALine(dl,prev,cur,color);
      prev=cur;
    }
  }
  // stage boundary markers
  for (int si=0; si<atk.nStages; si++) {
    ImVec2 p=ImVec2(xOfAtk(atk.stageX[si],atkTotal),yOf(atk.stageLvl[si]));
    dl->AddCircleFilled(p,2.5f*dpiScale,color);
  }

  // note-off marker + release curve
  if (withRel && haveRls) {
    float xOff=ImLerp(rect.Min.x,rect.Max.x,offX);
    addDashedLine(dl,ImVec2(xOff,rect.Min.y+2),ImVec2(xOff,rect.Max.y-2),guide,3.0f,3.0f);
    ImVec2 prev=ImVec2(xOfRel(rls.x[0],relTotal),yOf(rls.lvl[0]));
    for (int i=1; i<rls.n; i++) {
      ImVec2 cur=ImVec2(xOfRel(rls.x[i],relTotal),yOf(rls.lvl[i]));
      addAALine(dl,prev,cur,colorDim);
      prev=cur;
    }
  }

  // captions
  if (!env.point.empty()) {
    char cap[64];
    if (atk.looped) {
      snprintf(cap,sizeof(cap),"loop");
    } else if (atk.held) {
      snprintf(cap,sizeof(cap),"hold");
    } else {
      snprintf(cap,sizeof(cap),"%.2f s",atkTotal);
    }
    dl->AddText(ImVec2(rect.Min.x+6*dpiScale,rect.Min.y+4*dpiScale),guide,cap);
    if (withRel && haveRls) {
      if (rls.looped) {
        snprintf(cap,sizeof(cap),"rel: loop");
      } else if (rls.held) {
        snprintf(cap,sizeof(cap),"rel: hold");
      } else {
        snprintf(cap,sizeof(cap),"rel: %.2f s",relTotal);
      }
      ImVec2 ts=ImGui::CalcTextSize(cap);
      dl->AddText(ImVec2(rect.Max.x-ts.x-6*dpiScale,rect.Min.y+4*dpiScale),guide,cap);
    }
  }
}

void FurnaceGUI::insEditLA32(DivInstrument* ins) {
  static const unsigned char laMax255=255;
  static const unsigned char laMax31=31;
  static const unsigned char laMax7=7;

  static int selA=0, selB=0, selRel=0;

  DivInstrumentLA32& la=ins->la32;

  // shared stage-list editor for the ramp chains. startLevel is the level
  // the chain starts from at stage 0 (0 for ramps A/B: key-on resets the
  // counters; for the release chain, the last ramp B level, which is
  // where the counter sits when === hits).
  auto stageList=[&](DivInstrumentLA32Envelope& env, int& sel, const char* id, bool allowLoop, int startLevel) {
    if (env.point.empty()) env.point.push_back(DivInstrumentLA32Point(0,0x40));
    if (sel<0 || sel>=(int)env.point.size()) sel=0;

    // per-chain unique ImGui IDs
    char idAdd[80], idDel[80], idUp[80], idDown[80];
    char idLvl[64], idRate[64], idLoop[64], idLs[64], idLe[64];
    snprintf(idAdd,sizeof(idAdd),ICON_FA_PLUS "##addLA_%s",id);
    snprintf(idDel,sizeof(idDel),ICON_FA_MINUS "##delLA_%s",id);
    snprintf(idUp,sizeof(idUp),ICON_FA_CARET_UP "##upLA_%s",id);
    snprintf(idDown,sizeof(idDown),ICON_FA_CARET_DOWN "##downLA_%s",id);
    snprintf(idLvl,sizeof(idLvl),"##LAlvl_%s",id);
    snprintf(idRate,sizeof(idRate),"##LArate_%s",id);
    snprintf(idLoop,sizeof(idLoop),"##LAloop_%s",id);
    snprintf(idLs,sizeof(idLs),"##LAls_%s",id);
    snprintf(idLe,sizeof(idLe),"##LAle_%s",id);

    float rowH=ImGui::GetFrameHeightWithSpacing();
    ImGui::BeginChild(id,ImVec2(0,rowH*3.5f),true);
    for (int i=0; i<(int)env.point.size(); i++) {
      char lab[64];
      snprintf(lab,sizeof(lab),"%d: lvl %3d spd %3d###%s%d",i+1,env.point[i].level,env.point[i].rate,id,i);
      if (ImGui::Selectable(lab,sel==i)) sel=i;
    }
    ImGui::EndChild();

    if (ImGui::SmallButton(idAdd)) {
      if (env.point.size()<255) {
        DivInstrumentLA32Point np=env.point[sel];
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
        DivInstrumentLA32Point tmp=env.point[sel];
        env.point[sel]=env.point[sel-1];
        env.point[sel-1]=tmp;
        sel--;
        PARAMETER;
      }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(idDown)) {
      if (sel+1<(int)env.point.size()) {
        DivInstrumentLA32Point tmp=env.point[sel];
        env.point[sel]=env.point[sel+1];
        env.point[sel+1]=tmp;
        sel++;
        PARAMETER;
      }
    }
    ImGui::SetItemTooltip("%s",_("move the selected stage up/down"));

    DivInstrumentLA32Point& p=env.point[sel];

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Level"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&laMax255)) rightClickable

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Speed"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
    int spd=p.rate;
    if (CWSliderScalar(idRate,ImGuiDataType_S32,&spd,&_ZERO,&_ONE_HUNDRED_TWENTY_SEVEN)) {
      p.rate=(unsigned char)((spd<0)?0:((spd>127)?127:spd));
      PARAMETER;
    }
    rightClickable
    ImGui::SetItemTooltip("%s",_("ramp rate (0-127); the counter step doubles every +8 rates,\n0 = hold the level forever\nthe number at right is the stage time at the 32 kHz chip rate\n(full 0-255 range time when this stage does not change the level)"));
    ImGui::SameLine();
    char cap[32];
    unsigned char from=(sel>0)?env.point[sel-1].level:(unsigned char)startLevel;
    la32FmtMs(cap,sizeof(cap),la32RampMs(from,p.level,p.rate));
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

  // one envelope graph (GP-style), sized to the page width
  auto envGraph=[&](unsigned char init, const DivInstrumentLA32Envelope& env, const DivInstrumentLA32Envelope* rel) {
    drawLA32Env(init,env,rel,ImVec2(ImGui::GetContentRegionAvail().x,140.0f*dpiScale));
    ImGui::Spacing();
  };

  // tab order: Sample, Roland LA32, Macros (sample tab only -
  // insEditGenericSample would also draw its own generic Macros tab,
  // duplicating the LA32 one below)
  insTabSample(ins);

  if (ImGui::BeginTabItem("Roland LA32")) {
    P(ImGui::Checkbox(_("Use wavetable"),&la.useWavetable))
    ImGui::SetItemTooltip("%s",_("play a Furnace wavetable instead of the synth waveforms:\nthe wavetable (Waveform macro \"Wavetable\" + Wavetable tab) is stretched\nover the partial's reserved ROM page (pages 254 down to 223,\none per channel) and looped as a PCM partial.\nTakes precedence over Use sample (Sample tab)."));
    // --- synth parameters -------------------------------------------------
    // with "use sample" on, the partial always plays the sample (the
    // synth wave and the Type macro are not consulted), so this slider
    // is hidden entirely
    if (!ins->amiga.useSample && !la.useWavetable) {
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Wave"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-76.0f*dpiScale);
    int wave=la.wave>1?0:la.wave;
    if (ImGui::SliderInt("##LAWave",&wave,0,1)) {
      la.wave=(unsigned char)wave;
      PARAMETER;
    }
    ImGui::SetItemTooltip("%s",_("0 = square wave, 1 = sawtooth wave\nthe sawtooth partial rings an octave above the square fundamental;\nthe engine compensates by programming it one octave lower\n\nwith Use sample on (Sample tab) this slider is hidden and the sample\nalways plays; the Type macro is hidden there too"));
    ImGui::SameLine();
    static const char* const waveCap[2]={"Square","Sawtooth"};
    ImGui::TextDisabled("%s",_(waveCap[wave]));
    }

    // with "use sample" on the partial plays PCM through wave 2: the
    // filter (cutoff/resonance), the pulse width and the whole ramp A
    // (cutoff envelope) do not apply, so they are hidden entirely
    if (!ins->amiga.useSample && !la.useWavetable) {
    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Cutoff"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar("##LACutoff",ImGuiDataType_U8,&la.cutoff,&_ZERO,&laMax255)) rightClickable
    ImGui::SetItemTooltip("%s",_("synth cutoff (0-255). ramp A offsets this value.\na cutoff of 0 is silent - it also scales the amplitude"));

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Pulse width"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar("##LAPulseWidth",ImGuiDataType_U8,&la.pulseWidth,&_ZERO,&laMax255)) rightClickable
    ImGui::SetItemTooltip("%s",_("square pulse width (0-255): 0 = 50% duty, 64 = 25%, 128 = 12.5%, 192 = 6.25%"));

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Resonance"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar("##LAResonance",ImGuiDataType_U8,&la.resonance,&_ZERO,&laMax31)) rightClickable

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Resonance decay"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar("##LAResDecay",ImGuiDataType_U8,&la.resonanceDecay,&_ZERO,&laMax7)) rightClickable
    }

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Output pair"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    int pair=la.outputPair;
    if (ImGui::SliderInt("##LAOutPair",&pair,0,3)) {
      la.outputPair=(unsigned char)pair;
      PARAMETER;
    }
    ImGui::SetItemTooltip("%s",_("which of the chip's four stereo output pairs this partial feeds\n(pair p goes to master channels 2p/2p+1 via the patchbay;\n\nsum the pairs in the patchbay or use a multichannel master\nto hear them apart)"));

    P(ImGui::Checkbox(_("Ring modulation"),&la.ring))
    ImGui::SetItemTooltip("%s",_("on = ring modulation: this partial must be the second of a slot pair\n(channels 2, 4, 6, ...); its output becomes the product with the\nprevious partial's output. enable it on the previous partial too\nif its dry output should be muted, leaving only the product"));

    if (ImGui::BeginTabBar("LAEnvTabs")) {
      if (ImGui::BeginTabItem(_("Amplitude (ramp B)"))) {
        envGraph(0,la.rampB,la.relEnable?&la.rel:NULL);
        stageList(la.rampB,selB,"LABStages",true,0);
        ImGui::EndTabItem();
      }
      if (!ins->amiga.useSample && !la.useWavetable && ImGui::BeginTabItem(_("Cutoff (ramp A)"))) {
        envGraph(0,la.rampA,NULL);
        stageList(la.rampA,selA,"LAStages",true,0);
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Release"))) {
        unsigned char relFrom=la.rampB.point.empty()?255:la.rampB.point.back().level;
        envGraph(relFrom,la.rel,NULL);
        P(ImGui::Checkbox(_("Fade out on note release (===)"),&la.relEnable))
        ImGui::SetItemTooltip("%s",_("the release chain runs only on === (note release), never on plain OFF;\nplain OFF cuts the partial dead immediately"));
        ImGui::BeginDisabled(!la.relEnable);
        stageList(la.rel,selRel,"LARelStages",false,relFrom);
        ImGui::EndDisabled();
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }

    ImGui::EndTabItem();
  }

  if (la.useWavetable) {
    insTabWavetable(ins);
  }

  std::vector<FurnaceGUIMacroDesc> macroList;
  if (ImGui::BeginTabItem(_("Macros"))) {
    macroList.push_back(FurnaceGUIMacroDesc(_("Volume"),&ins->std.volMacro,0,255,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Arpeggio"),&ins->std.arpMacro,-120,120,160,uiColors[GUI_COLOR_MACRO_PITCH],true,NULL,macroHoverNote,false,NULL,true,ins->std.arpMacro.val));
    // single pan macro (8 chip positions), stored in the PanL slot
    macroList.push_back(FurnaceGUIMacroDesc(_("Panning"),&ins->std.panLMacro,0,7,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Pitch"),&ins->std.pitchMacro,-2048,2047,160,uiColors[GUI_COLOR_MACRO_PITCH],true,macroRelativeMode));
    // partial macros (Ex1..Ex8); the Type macro only exists without
    // "use sample" - with it on, the partial always plays the sample
    if (!ins->amiga.useSample && !la.useWavetable) {
      macroList.push_back(FurnaceGUIMacroDesc(_("Type"),&ins->std.ex1Macro,0,1,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    }
    // the filter macros only exist without "use sample" (PCM partials
    // are not filtered): Ex2/Ex3/Ex4 cutoff/resonance, Ex5 ramp A level,
    // Ex6 pulse width, Ex8 ramp A rate
    if (!ins->amiga.useSample && !la.useWavetable) {
      macroList.push_back(FurnaceGUIMacroDesc(_("Cutoff"),&ins->std.ex2Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Resonance"),&ins->std.ex3Macro,0,31,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Resonance decay"),&ins->std.ex4Macro,0,7,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Ramp A level"),&ins->std.ex5Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Pulse width"),&ins->std.ex6Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Ramp A rate"),&ins->std.ex8Macro,0,127,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    }
    if (la.useWavetable) {
      macroList.push_back(FurnaceGUIMacroDesc(_("Wavetable"),&ins->std.waveMacro,0,MACRO_WAVE_COUNT,160,uiColors[GUI_COLOR_MACRO_WAVE],false,NULL,NULL,false,NULL));
    }
    macroList.push_back(FurnaceGUIMacroDesc(_("Ring modulation"),&ins->std.ex7Macro,0,1,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Ramp B rate"),&ins->std.ex9Macro,0,127,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    drawMacros(macroList,macroEditStateMacros,ins);
    ImGui::EndTabItem();
  }

}
