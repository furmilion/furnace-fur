/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (c) 2021-2026 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA.
 */

#include "insEditCommon.h"
#include "../../engine/platform/xp.h"
#include "IconsFontAwesome4.h"
#include "../intConst.h"
#include <imgui.h>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Roland XP envelope editor.
//
// Each voice has the chip's hardware ramp envelopes: stage chains of
// (level, rate, curve) triples played in sequence from key-on, with
// optional loop regions. The volume chain has a separate release
// chain (=== only). The pitch, TVF cutoff and TVF damping chains
// are optional (an empty chain is disabled: static pitch /
// parked-open filter) and have no release variant. Rate is the XP
// ramp rate byte (0 = hold, 0xff = snap); curve picks the chip ramp
// curve (exponential / linear / amp trunk). The caption next to the
// rate slider shows the stage's approximate duration; the graph at
// the top of each page simulates the chain (the GP editor's shape).
// Level meanings per chain are in the tooltips.
// ---------------------------------------------------------------------------

namespace {

// approximate stage duration in ms at the 44.1 kHz chip rate. the
// log ramp closes a fixed fraction of the remaining distance per
// service, so a partial move takes proportionally less time; when
// the stage does not move the level, the full-range (0-255) time
// is shown - that is what the speed slider is being adjusted
// against. linear stages scale their duration with the distance;
// trunk stages decay to silence on the velocity-buildup law.
float xpStageMs(int from, int to, int rate, int curve) {
  if (rate <= 0) return -1.0f; // hold
  if (rate >= 0xff) return 0.0f; // snap
  double frac = fabs((double)to - (double)from) / 255.0;
  if (curve >= 2) {
    unsigned char iv;
    unsigned short r12;
    DivPlatformXP::rateForByte(rate,false,false,iv,r12);
    static const int fpsTab[4]={2,16,64,256};
    double E=(double)from*(262142.0/255.0); // amp register units at outVol 255
    if (E<1.0) return 0.0f;
    double frames=2.0*sqrt(E/(double)(r12>0?r12:1))*(double)fpsTab[iv&3];
    return (float)(frames*1000.0/44100.0);
  }
  double frames = 44100.0 * pow(2.0, (32.0 - (double)rate) / 16.0);
  if (frames < 120.0) frames = 120.0;
  if (frames > 44100.0 * 64.0) frames = 44100.0 * 64.0;
  if (curve == 1) {
    // linear: full-range time is the same nominal law, partial
    // moves scale with the distance
    return (float)(frames*frac*1000.0/44100.0);
  }
  if (frac <= 0.0) frac = 1.0;
  if (frac > 0.999) frac = 0.999;
  double t = frames * (log(1.0 / (1.0 - frac)) / 4.605);
  return (float)(t * 1000.0 / 44100.0);
}

void xpFmtMs(char* buf, size_t sz, float ms) {
  if (ms < 0.0f) {
    snprintf(buf, sz, "hold");
  } else if (ms == 0.0f) {
    snprintf(buf, sz, "snap");
  } else if (ms < 1.0f) {
    snprintf(buf, sz, "<1ms");
  } else if (ms < 1000.0f) {
    snprintf(buf, sz, "%.0fms", ms);
  } else {
    snprintf(buf, sz, "%.2fs", ms / 1000.0f);
  }
}

// nominal 99% stage time in seconds for a rate byte (the platform
// rate-table law, before clamping to the chip fields)
float xpT99s(int b) {
  double frames = 44100.0 * pow(2.0, (32.0 - (double)b) / 16.0);
  if (frames < 120.0) frames = 120.0;
  if (frames > 44100.0 * 64.0) frames = 44100.0 * 64.0;
  return (float)(frames/44100.0);
}

// --- chain simulation for the graph ----------------------------------------
// Analytic per-stage shapes (log exponential / linear / trunk
// integrator), sampled into a polyline; x is seconds.

struct XpEnvSim {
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

void xpSimPush(XpEnvSim& s, float t, float l) {
  if (s.n>=XpEnvSim::MAXP) return;
  if (s.n>0 && s.x[s.n-1]==t && s.lvl[s.n-1]==l) return;
  s.x[s.n]=t;
  s.lvl[s.n]=l;
  s.n++;
}

void xpSimMark(XpEnvSim& s, float t, float l) {
  if (s.nStages>=XpEnvSim::MAXST) return;
  s.stageX[s.nStages]=t;
  s.stageLvl[s.nStages]=l;
  s.nStages++;
}

XpEnvSim xpChainSim(unsigned char init, const DivInstrumentXPEnvelope& env, bool ampMod=false) {
  XpEnvSim s;
  float t=0.0f;
  float lvl=(float)init;
  xpSimPush(s,t,lvl);
  xpSimMark(s,t,lvl);
  if (env.point.empty()) return s;

  const bool looped=(env.loopEnd!=255 && env.loopEnd<(int)env.point.size() &&
                     env.loopStart<=env.loopEnd && env.loopStart<(int)env.point.size());
  s.looped=looped;
  const float HORIZON=8.0f;

  int pos=0;
  int wraps=0;
  bool done=false;
  while (!done && s.n<XpEnvSim::MAXP) {
    const DivInstrumentXPPoint& pt=env.point[pos];
    float from=lvl;
    if (pt.rate>=255) {
      lvl=(float)pt.level;
      xpSimPush(s,t,lvl);
    } else if (pt.rate<=0) {
      s.held=true;
      xpSimPush(s,t+0.5f,lvl);
      t+=0.5f;
      break;
    } else if (!ampMod && pt.curve>=2) {
      // trunk: numerical walk of the velocity integrator in amp
      // register units (entry at the current level, threshold at
      // half of it, velocity steered by the rate, capped at -1 -
      // the same recurrence as the core, parity alternation kept)
      unsigned char iv;
      unsigned short r12;
      DivPlatformXP::rateForByte(pt.rate,false,false,iv,r12);
      static const float fpsTab[4]={2,16,64,256};
      float stepS=fpsTab[iv&3]/44100.0f;
      long cur=(long)lround(from*(262142.0/255.0));
      long dest=((cur>>3)<<2);
      long acc=0;
      int parity=0;
      int guard=0;
      while (cur>1 && guard++<300000 && t<HORIZON) {
        long prev=cur;
        long d=acc+parity;
        long stepv=(d>=0)?(d>>1):-(((-d)+1)>>1);
        long next=prev+stepv;
        if (next<0 || next>0x3ffff) next=0;
        cur=next;
        long steered=(prev>dest)?(acc-(long)r12):(acc+(long)r12);
        acc=(steered<-1)?steered:-1;
        parity^=1;
        t+=stepS;
        lvl=(float)((double)cur*(255.0/262142.0));
        xpSimPush(s,t,lvl);
        if (s.n>=XpEnvSim::MAXP) break;
      }
      lvl=0.0f;
      xpSimPush(s,t,lvl);
    } else if (!ampMod && pt.curve==1) {
      float to=(float)pt.level;
      float dur=xpT99s(pt.rate)*fabsf(to-from)/255.0f;
      if (dur>0.0f) {
        const int NP=16;
        for (int k=1; k<=NP; k++) {
          float tt=dur*(float)k/(float)NP;
          xpSimPush(s,t+tt,from+(to-from)*tt/dur);
        }
        t+=dur;
      }
      lvl=to;
      xpSimPush(s,t,lvl);
    } else {
      float to=(float)pt.level;
      float dist=fabsf(to-from);
      if (dist>0.4f) {
        float tau=xpT99s(pt.rate)/4.605f;
        float dur=tau*logf(dist/0.4f);
        if (t+dur>HORIZON) dur=HORIZON-t;
        if (dur>0.0f) {
          const int NP=24;
          for (int k=1; k<=NP; k++) {
            float tt=dur*(float)k/(float)NP;
            xpSimPush(s,t+tt,to+(from-to)*expf(-tt/tau));
          }
          t+=dur;
        }
      }
      lvl=to;
      xpSimPush(s,t,lvl);
    }
    xpSimMark(s,t,lvl);
    if (t>=HORIZON) break;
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

  if (!s.held && s.n>0 && s.n<XpEnvSim::MAXP) {
    float ext=t+0.02f+0.1f*t;
    if (ext>HORIZON+1.0f) ext=HORIZON+1.0f;
    if (ext>t) xpSimPush(s,ext,lvl);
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

// approximate cutoff frequency for a TVF-F level byte (the
// exponential coefficient law; Chamberlin f ~ coefficient)
float xpCutHz(float lv) {
  double coef=64.0*pow(446096.0/64.0,(double)lv/255.0);
  return (float)((coef/524288.0)*44100.0/(2.0*3.14159265));
}

void xpFmtHz(char* buf, size_t sz, float hz) {
  if (hz<1000.0f) {
    snprintf(buf,sz,"%.0fHz",hz);
  } else {
    snprintf(buf,sz,"%.2fkHz",hz/1000.0f);
  }
}

} // anonymous namespace

void FurnaceGUI::drawXPEnv(unsigned char init, const DivInstrumentXPEnvelope& env, const DivInstrumentXPEnvelope* rel, const ImVec2& size, bool freqAxis, bool ampMod) {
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

  XpEnvSim atk=xpChainSim(init,env,ampMod);
  XpEnvSim rls;
  bool haveRls=false;
  if (withRel) {
    unsigned char from=atk.n>0?(unsigned char)(atk.lvl[atk.n-1]+0.5f):init;
    rls=xpChainSim(from,*rel);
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
  // cutoff-frequency axis along the right edge (filter graph)
  if (freqAxis) {
    const unsigned char marks[3]={64,128,192};
    for (unsigned char lv: marks) {
      char hz[32];
      xpFmtHz(hz,sizeof(hz),xpCutHz((float)lv));
      ImVec2 ts=ImGui::CalcTextSize(hz);
      float y=yOf((float)lv);
      if (y-ts.y*0.5f<rect.Min.y+2.0f*dpiScale) y=rect.Min.y+2.0f*dpiScale+ts.y*0.5f;
      if (y+ts.y*0.5f>rect.Max.y-2.0f*dpiScale) y=rect.Max.y-2.0f*dpiScale-ts.y*0.5f;
      dl->AddText(ImVec2(rect.Max.x-ts.x-6*dpiScale,y-ts.y*0.5f),guide,hz);
    }
  }
}

void FurnaceGUI::insEditXP(DivInstrument* ins) {
  static const unsigned char xpMax255=255;
  static const int xpRateMax=255;

  static int selVol=0, selRel=0, selPitch=0, selTvfF=0, selTvfQ=0, selAmpMod=0;

  DivInstrumentXP& xp=ins->xp;

  // shared stage-list editor for the envelope chains. startLevel is
  // the level the chain starts from at stage 0 (0 for the volume
  // chain: key-on starts the amp at silence; for the release
  // chain, the last volume level, which is where the envelope sits
  // when === hits). curveMode: 0 = no curve selector (TVF-Q is
  // exponential-only in hardware), 1 = exponential/linear,
  // 2 = exponential/linear/trunk (amp chains).
  auto stageList=[&](DivInstrumentXPEnvelope& env, int& sel, const char* id, bool allowLoop, int startLevel, const char* lvlTip, int curveMode, bool isCut=false) {
    if (env.point.empty()) env.point.push_back(DivInstrumentXPPoint(0,0x60));
    if (sel<0 || sel>=(int)env.point.size()) sel=0;

    // per-chain unique ImGui IDs
    char idAdd[80], idDel[80], idUp[80], idDown[80];
    char idLvl[64], idRate[64], idCurve[64], idLoop[64], idLs[64], idLe[64];
    snprintf(idAdd,sizeof(idAdd),ICON_FA_PLUS "##addXP_%s",id);
    snprintf(idDel,sizeof(idDel),ICON_FA_MINUS "##delXP_%s",id);
    snprintf(idUp,sizeof(idUp),ICON_FA_CARET_UP "##upXP_%s",id);
    snprintf(idDown,sizeof(idDown),ICON_FA_CARET_DOWN "##downXP_%s",id);
    snprintf(idLvl,sizeof(idLvl),"##XPlvl_%s",id);
    snprintf(idRate,sizeof(idRate),"##XPrate_%s",id);
    snprintf(idCurve,sizeof(idCurve),"##XPcurve_%s",id);
    snprintf(idLoop,sizeof(idLoop),"##XPloop_%s",id);
    snprintf(idLs,sizeof(idLs),"##XPls_%s",id);
    snprintf(idLe,sizeof(idLe),"##XPle_%s",id);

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
        DivInstrumentXPPoint np=env.point[sel];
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
        DivInstrumentXPPoint tmp=env.point[sel];
        env.point[sel]=env.point[sel-1];
        env.point[sel-1]=tmp;
        sel--;
        PARAMETER;
      }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(idDown)) {
      if (sel+1<(int)env.point.size()) {
        DivInstrumentXPPoint tmp=env.point[sel];
        env.point[sel]=env.point[sel+1];
        env.point[sel+1]=tmp;
        sel++;
        PARAMETER;
      }
    }
    ImGui::SetItemTooltip("%s",_("move the selected stage up/down"));

    DivInstrumentXPPoint& p=env.point[sel];

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Level"));
    ImGui::SameLine();
    if (isCut) {
      char hz[32];
      xpFmtHz(hz,sizeof(hz),xpCutHz((float)p.level));
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-76.0f*dpiScale);
      P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&xpMax255)) rightClickable
      ImGui::SetItemTooltip("%s",lvlTip);
      ImGui::SameLine();
      ImGui::TextDisabled("%s",hz);
    } else {
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
      P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&xpMax255)) rightClickable
      ImGui::SetItemTooltip("%s",lvlTip);
    }

    if (curveMode>0) {
      int ci;
      const char* curveItems;
      if (curveMode==3) {
        // amp modulator: the curve byte selects the combine law
        // (1 = Sum, anything else = Product); the ramp itself is
        // always the exponential log ramp in hardware
        ci=(p.curve==1)?1:0;
        curveItems="Exponential\0Sum\0";
      } else if (curveMode>=2) {
        ci=(p.curve>2)?2:(int)p.curve;
        curveItems="Exponential\0Linear\0Trunk\0";
      } else {
        // on this family curve 2 also steps exponentially in
        // hardware, so anything but 1 displays as Exponential
        ci=(p.curve==1)?1:0;
        curveItems="Exponential\0Linear\0";
      }
      ImGui::AlignTextToFramePadding();
      ImGui::Text("%s",_("Curve"));
      ImGui::SameLine();
      ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
      if (ImGui::Combo(idCurve,&ci,curveItems)) {
        p.curve=(unsigned char)ci;
        PARAMETER;
      }
      if (curveMode==3) {
        ImGui::SetItemTooltip("%s",_("combine law from this stage on:\nExponential = Product: the modulator multiplies the volume envelope (level 255 = unity, 0 = silence - tremolo shapes and loops)\nSum = the modulator is added to the volume envelope instead (level 255 adds about as much again as full volume)\nthe ramp itself is always the exponential log ramp\n(hold and snap rates ignore the curve)"));
      } else {
        ImGui::SetItemTooltip("%s",_("ramp curve of this stage:\nExponential = the chip log ramp (fast start, slow settle)\nLinear = constant speed (the step is captured at stage start)\nTrunk = amp only: accelerating decay to silence (the firmware release shape); the level is ignored\n(hold and snap rates ignore the curve)"));
      }
    }

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Speed"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
    int spd=p.rate;
    if (CWSliderScalar(idRate,ImGuiDataType_S32,&spd,&_ZERO,&xpRateMax)) {
      p.rate=(unsigned char)spd;
      PARAMETER;
    }
    rightClickable
    ImGui::SetItemTooltip("%s",_("envelope rate (0-255): 0 = hold the current value, 255 = snap to the level\nthe number at right is the approximate stage time at the 44.1 kHz chip rate\n(full 0-255 range time when this stage does not change the level)"));
    ImGui::SameLine();
    char cap[32];
    unsigned char from=(sel>0)?env.point[sel-1].level:(unsigned char)startLevel;
    xpFmtMs(cap,sizeof(cap),xpStageMs(from,p.level,p.rate,curveMode==3?0:p.curve));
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
  auto envGraph=[&](unsigned char init, const DivInstrumentXPEnvelope& env, const DivInstrumentXPEnvelope* rel, bool freqAxis, bool ampMod=false) {
    drawXPEnv(init,env,rel,ImVec2(ImGui::GetContentRegionAvail().x,140.0f*dpiScale),freqAxis,ampMod);
    ImGui::Spacing();
  };

  // tab order: Sample, Roland XP, Macros (sample tab only -
  // insEditGenericSample would also draw its own generic Macros tab,
  // duplicating the XP one below)
  insTabSample(ins);

  if (ImGui::BeginTabItem("Roland XP")) {
    if (ImGui::BeginTabBar("XPEnvTabs")) {
      if (ImGui::BeginTabItem(_("Volume"))) {
        envGraph(0,xp.vol,xp.relEnable?&xp.rel:NULL,false);
        stageList(xp.vol,selVol,"XPVolStages",true,0,_("envelope target level (0-255, linear): 0 is silence, 255 is full volume"),2);
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Wave gain"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        int wg=(int)xp.waveGain;
        if (ImGui::Combo("##XPWaveGain",&wg,"x1\0x2\0x4\0x8\0")) {
          xp.waveGain=(unsigned char)wg;
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("coarse gain of the raw sample, before the envelopes and the filter:\nx1 = plain level, x2/x4/x8 boost the wave itself (watch for clipping into the filter)"));
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Send C"));
        ImGui::SameLine();
        P(CWSliderScalar("##xpSendC",ImGuiDataType_U8,&xp.sendC,&_ZERO,&xpMax255)) rightClickable
        ImGui::SetItemTooltip("%s",_("level this voice sends into DSP input C (the wet/effects side of the DSP program), 0-255; 0 sends nothing (the default). pattern effect 11xx overrides it per channel"));
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Send D"));
        ImGui::SameLine();
        P(CWSliderScalar("##xpSendD",ImGuiDataType_U8,&xp.sendD,&_ZERO,&xpMax255)) rightClickable
        ImGui::SetItemTooltip("%s",_("level this voice sends into DSP input D (the right wet side), 0-255; 0 sends nothing (the default). pattern effect 12xx overrides it per channel"));
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Amp mod"))) {
        // the modulator parks at unity in Product mode, at zero
        // in Sum mode (set by the first stage's curve)
        unsigned char ampModInit=(!xp.ampMod.point.empty() && xp.ampMod.point[0].curve==1)?0:255;
        envGraph(ampModInit,xp.ampMod,NULL,false,true);
        bool ampModOn=!xp.ampMod.point.empty();
        if (ImGui::Checkbox(_("Amp modulator##xpAmpModOn"),&ampModOn)) {
          if (ampModOn) {
            if (xp.ampMod.point.empty()) xp.ampMod.point.push_back(DivInstrumentXPPoint(255,0x60));
          } else {
            xp.ampMod.point.clear();
            xp.ampMod.loopStart=255;
            xp.ampMod.loopEnd=255;
            selAmpMod=0;
          }
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("the second amplitude envelope of the voice, run from key-on and combined with the volume envelope:\nProduct (curve Exponential): it multiplies the volume - level 255 passes the volume untouched, lower levels attenuate (tremolo shapes and loops)\nSum (curve Sum): it is added to the volume envelope instead\noff = the modulator is held at unity and does nothing"));
        ImGui::BeginDisabled(!ampModOn);
        if (ampModOn) {
          stageList(xp.ampMod,selAmpMod,"XPAmpModStages",true,ampModInit,_("modulator target level (0-255, linear): in Product mode 255 is unity (no change) and 0 is silence; in Sum mode 0 adds nothing"),3);
        }
        ImGui::EndDisabled();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Release"))) {
        unsigned char relFrom=xp.vol.point.empty()?255:xp.vol.point.back().level;
        envGraph(relFrom,xp.rel,NULL,false);
        P(ImGui::Checkbox(_("Fade out on note release (===)"),&xp.relEnable))
        ImGui::SetItemTooltip("%s",_("the release chain runs only on === (note release), never on plain OFF;\nplain OFF cuts the voice dead immediately"));
        ImGui::BeginDisabled(!xp.relEnable);
        stageList(xp.rel,selRel,"XPRelStages",false,relFrom,_("release target level (0-255, linear): 0 is silence, 255 is full volume"),2);
        ImGui::EndDisabled();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Pitch"))) {
        envGraph(128,xp.pitch,NULL,false);
        bool pitchOn=!xp.pitch.point.empty();
        if (ImGui::Checkbox(_("Pitch envelope##xpPitchOn"),&pitchOn)) {
          if (pitchOn) {
            if (xp.pitch.point.empty()) xp.pitch.point.push_back(DivInstrumentXPPoint(128,0x60));
          } else {
            xp.pitch.point.clear();
            xp.pitch.loopStart=255;
            xp.pitch.loopEnd=255;
            selPitch=0;
          }
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("pitch offset envelope, run from key-on. while it runs, pattern pitch effects (slides, vibrato) still move the base note and the chain offset rides on top.\nwith the envelope off, pitch is static per note (effects write the pitch register directly)"));
        ImGui::BeginDisabled(!pitchOn);
        if (pitchOn) {
          stageList(xp.pitch,selPitch,"XPPitchStages",true,128,_("pitch offset (0-255): 128 is the note itself, each step is 1/64 octave (255 = +2 octaves, 0 = -2 octaves)"),1);
        }
        ImGui::EndDisabled();
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Filter"))) {
        // the filter mode taps a different output of the same SVF
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Filter mode"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        int fm=xp.filterMode&3;
        if (ImGui::Combo(_("##xpFilterMode"),&fm,_("Low-pass\0Band-pass\0High-pass\0HP-LP\0"))) {
          xp.filterMode=(unsigned char)fm;
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("TVF filter mode (which output of the filter feeds the voice):\nLow-pass = the classic cutoff behavior\nBand-pass = only the band around the cutoff passes\nHigh-pass = everything above the cutoff passes\nHP-LP = high-pass minus low-pass (both sides of the cutoff pass, with emphasis at the cutoff)\nthe mode applies from key-on (and at once on instrument change); the cutoff and damping envelopes are unaffected"));
        // paired-voice structures: cascaded filters / ring modulation
        // between this voice (A) and the next channel's voice (B)
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s",_("Filter structure"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        int fs=xp.filterStructure>9?0:xp.filterStructure;
        if (ImGui::Combo(_("##xpFilterStruct"),&fs,_("Single voice\0Cascade (sum -> A -> B)\0Cascade, boost between filters\0Cascade, boost before filters\0Ring mod -> both filters\0Ring mod + partner -> both filters\0A filter -> ring mod -> B filter\0A filter -> ring + partner -> B filter\0Ring mod (both filtered)\0Ring mod + filtered partner\0"))) {
          xp.filterStructure=(unsigned char)fs;
          PARAMETER;
        }
        ImGui::SetItemTooltip("%s",_("paired-voice filter structure:\nSingle voice = this channel plays alone\nthe others pair this channel (A) with the NEXT channel's voice (B): the two run through cascaded filters, and several structures ring-modulate the two signals together\nthe partner channel keeps its own instrument/sample/pitch/envelopes - including its filter mode, which it drives itself; the pair's output comes out of this channel, scaled by the partner channel's volume envelope\nonly even channels (0, 2, 4...) can be the owner; on odd channels the structure is ignored"));
        {
          bool boostOn=xp.filterStructure==2 || xp.filterStructure==3;
          ImGui::BeginDisabled(!boostOn);
          ImGui::AlignTextToFramePadding();
          ImGui::Text("%s",_("Booster"));
          ImGui::SameLine();
          ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
          int fb=xp.filterBooster&3;
          if (ImGui::Combo(_("##xpFilterBoost"),&fb,_("x1\0x2\0x4\0x8\0"))) {
            xp.filterBooster=(unsigned char)fb;
            PARAMETER;
          }
          ImGui::SetItemTooltip("%s",_("gain between the two filters in the cascade-with-boost structures (the boosted signal clips to 16 bits)"));
          ImGui::EndDisabled();
        }
        // cutoff and damping side by side, so both chains (graphs
        // and stage lists) stay visible at once
        if (ImGui::BeginTable("##xpFilterCols",2,ImGuiTableFlags_SizingStretchSame)) {
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          ImGui::TextDisabled("%s",_("Cutoff"));
          ImGui::TableNextColumn();
          ImGui::TextDisabled("%s",_("Damping"));

          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          envGraph(xp.tvfFInit,xp.tvfF,NULL,true);
          ImGui::TableNextColumn();
          envGraph(xp.tvfQInit,xp.tvfQ,NULL,false);

          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          {
            bool tvfFOn=!xp.tvfF.point.empty();
            if (ImGui::Checkbox(_("Filter cutoff envelope##xpTvfFOn"),&tvfFOn)) {
              if (tvfFOn) {
                if (xp.tvfF.point.empty()) xp.tvfF.point.push_back(DivInstrumentXPPoint(255,0x60));
              } else {
                xp.tvfF.point.clear();
                xp.tvfF.loopStart=255;
                xp.tvfF.loopEnd=255;
                selTvfF=0;
              }
              PARAMETER;
            }
            ImGui::SetItemTooltip("%s",_("TVF filter cutoff envelope, run from key-on.\nwith the envelope off, the cutoff stays at the initial level (fully open by default); when on, sweeps start from there"));
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%s",_("Initial cutoff"));
            ImGui::SameLine();
            {
              char hz[32];
              xpFmtHz(hz,sizeof(hz),xpCutHz((float)xp.tvfFInit));
              ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-76.0f*dpiScale);
              P(CWSliderScalar("##xpTvfFInit",ImGuiDataType_U8,&xp.tvfFInit,&_ZERO,&xpMax255)) rightClickable
              ImGui::SetItemTooltip("%s",_("the cutoff the voice starts from at key-on:\nwith the envelope off this is the constant cutoff;\nwith it on, sweeps start here (255 = fully open)"));
              ImGui::SameLine();
              ImGui::TextDisabled("%s",hz);
            }
            ImGui::BeginDisabled(!tvfFOn);
            if (tvfFOn) {
              stageList(xp.tvfF,selTvfF,"XPTvfFStages",true,xp.tvfFInit,_("filter cutoff (0-255, exponential): 255 is fully open, 0 is closed;\nthe caption shows the approximate cutoff frequency"),1,true);
            }
            ImGui::EndDisabled();
          }
          ImGui::TableNextColumn();
          {
            bool tvfQOn=!xp.tvfQ.point.empty();
            if (ImGui::Checkbox(_("Filter damping envelope##xpTvfQOn"),&tvfQOn)) {
              if (tvfQOn) {
                if (xp.tvfQ.point.empty()) xp.tvfQ.point.push_back(DivInstrumentXPPoint(72,0x60));
              } else {
                xp.tvfQ.point.clear();
                xp.tvfQ.loopStart=255;
                xp.tvfQ.loopEnd=255;
                selTvfQ=0;
              }
              PARAMETER;
            }
            ImGui::SetItemTooltip("%s",_("TVF filter damping envelope, run from key-on.\nwith the envelope off, the damping stays at the initial level (72 by default); when on, sweeps start from there.\nthe damping ramp is exponential-only in hardware"));
            ImGui::AlignTextToFramePadding();
            ImGui::Text("%s",_("Initial damping"));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
            P(CWSliderScalar("##xpTvfQInit",ImGuiDataType_U8,&xp.tvfQInit,&_ZERO,&xpMax255)) rightClickable
            ImGui::SetItemTooltip("%s",_("the damping the voice starts from at key-on:\nwith the envelope off this is the constant damping;\nwith it on, sweeps start here (72 = the default)"));
            ImGui::BeginDisabled(!tvfQOn);
            if (tvfQOn) {
              stageList(xp.tvfQ,selTvfQ,"XPTvfQStages",true,xp.tvfQInit,_("filter damping (0-255, linear): 72 is the default initial level, 0 is ringing resonance, 255 is heavily damped"),0);
            }
            ImGui::EndDisabled();
          }
          ImGui::EndTable();
        }
        ImGui::EndTabItem();
      }
      ImGui::EndTabBar();
    }

    ImGui::EndTabItem();
  }

  std::vector<FurnaceGUIMacroDesc> macroList;
  if (ImGui::BeginTabItem(_("Macros"))) {
    macroList.push_back(FurnaceGUIMacroDesc(_("Volume"),&ins->std.volMacro,0,255,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Arpeggio"),&ins->std.arpMacro,-120,120,160,uiColors[GUI_COLOR_MACRO_PITCH],true,NULL,macroHoverNote,false,NULL,true,ins->std.arpMacro.val));
    macroList.push_back(FurnaceGUIMacroDesc(_("Pitch"),&ins->std.pitchMacro,-2048,2047,160,uiColors[GUI_COLOR_MACRO_PITCH],true,macroRelativeMode));
    macroList.push_back(FurnaceGUIMacroDesc(_("TVF cutoff"),&ins->std.ex1Macro,0,255,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("TVF damping"),&ins->std.ex2Macro,0,255,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Wave gain"),&ins->std.ex3Macro,0,3,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Send C"),&ins->std.ex4Macro,0,255,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Send D"),&ins->std.ex5Macro,0,255,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Phase Reset"),&ins->std.phaseResetMacro,0,1,32,uiColors[GUI_COLOR_MACRO_OTHER],false,NULL,NULL,true));
    drawMacros(macroList,macroEditStateMacros,ins);
    ImGui::EndTabItem();
  }

}
