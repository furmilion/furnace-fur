/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2026 tildearrow and contributors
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
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "insEditCommon.h"
#include "IconsFontAwesome4.h"
#include "../intConst.h"
#include <imgui.h>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Roland XP volume envelope editor.
//
// Each voice has the chip's amp envelope: a stage chain of
// (level, rate) pairs played in sequence, with an optional loop
// region and a separate release chain. Level is a linear 0..255
// level byte (0 = silence, 255 = full volume); rate is the XP
// amp-ramp rate byte (0 = hold, 0xff = snap). The caption next to
// the rate slider shows the stage's approximate duration (the chip
// log ramp's measured time law, see platform/xp.cpp).
// ---------------------------------------------------------------------------

namespace {

// approximate stage duration in ms at the 44.1 kHz chip rate. the
// log ramp closes a fixed fraction of the remaining distance per
// service, so a partial move takes proportionally less time; when
// the stage does not move the level, the full-range (0-255) time
// is shown - that is what the speed slider is being adjusted
// against.
float xpStageMs(int from, int to, int rate) {
  if (rate <= 0) return -1.0f; // hold
  if (rate >= 0xff) return 0.0f; // snap
  double frames = 44100.0 * pow(2.0, (32.0 - (double)rate) / 16.0);
  double frac = fabs((double)to - (double)from) / 255.0;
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

} // anonymous namespace

void FurnaceGUI::insEditXP(DivInstrument* ins) {
  static const unsigned char xpMax255=255;
  static const int xpRateMax=255;

  static int selVol=0, selRel=0;

  DivInstrumentXP& xp=ins->xp;

  // shared stage-list editor for the envelope chains. startLevel is
  // the level the chain starts from at stage 0 (0 for the volume
  // chain: key-on starts the amp at silence; for the release
  // chain, the last volume level, which is where the envelope sits
  // when === hits).
  auto stageList=[&](DivInstrumentXPEnvelope& env, int& sel, const char* id, bool allowLoop, int startLevel) {
    if (env.point.empty()) env.point.push_back(DivInstrumentXPPoint(0,0x60));
    if (sel<0 || sel>=(int)env.point.size()) sel=0;

    // per-chain unique ImGui IDs
    char idAdd[80], idDel[80], idUp[80], idDown[80];
    char idLvl[64], idRate[64], idLoop[64], idLs[64], idLe[64];
    snprintf(idAdd,sizeof(idAdd),ICON_FA_PLUS "##addXP_%s",id);
    snprintf(idDel,sizeof(idDel),ICON_FA_MINUS "##delXP_%s",id);
    snprintf(idUp,sizeof(idUp),ICON_FA_CARET_UP "##upXP_%s",id);
    snprintf(idDown,sizeof(idDown),ICON_FA_CARET_DOWN "##downXP_%s",id);
    snprintf(idLvl,sizeof(idLvl),"##XPlvl_%s",id);
    snprintf(idRate,sizeof(idRate),"##XPrate_%s",id);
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
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&xpMax255)) rightClickable
    ImGui::SetItemTooltip("%s",_("envelope target level (0-255, linear): 0 is silence, 255 is full volume"));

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
    ImGui::SetItemTooltip("%s",_("envelope rate (0-255): 0 = hold the volume, 255 = snap to the level\nthe number at right is the approximate stage time at the 44.1 kHz chip rate\n(full 0-255 range time when this stage does not change the level)"));
    ImGui::SameLine();
    char cap[32];
    unsigned char from=(sel>0)?env.point[sel-1].level:(unsigned char)startLevel;
    xpFmtMs(cap,sizeof(cap),xpStageMs(from,p.level,p.rate));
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

  // tab order: Sample, Roland XP, Macros (sample tab only -
  // insEditGenericSample would also draw its own generic Macros tab,
  // duplicating the XP one below)
  insTabSample(ins);

  if (ImGui::BeginTabItem("Roland XP")) {
    if (ImGui::BeginTabBar("XPEnvTabs")) {
      if (ImGui::BeginTabItem(_("Volume"))) {
        stageList(xp.vol,selVol,"XPVolStages",true,0);
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Release"))) {
        P(ImGui::Checkbox(_("Fade out on note release (===)"),&xp.relEnable))
        ImGui::SetItemTooltip("%s",_("the release chain runs only on === (note release), never on plain OFF;\nplain OFF cuts the voice dead immediately"));
        ImGui::BeginDisabled(!xp.relEnable);
        stageList(xp.rel,selRel,"XPRelStages",false,xp.vol.point.empty()?255:xp.vol.point.back().level);
        ImGui::EndDisabled();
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
    drawMacros(macroList,macroEditStateMacros,ins);
    ImGui::EndTabItem();
  }

}
