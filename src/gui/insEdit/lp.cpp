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
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

#include "insEditCommon.h"
#include "IconsFontAwesome4.h"
#include "../intConst.h"
#include "../../engine/platform/sound/lp/lp.h"
#include <imgui.h>
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Roland LP volume envelope editor.
//
// Each voice has the chip's single volume envelope: a stage chain of
// (level, rate) pairs played in sequence, with an optional loop region
// and a separate release chain. Level is the raw LP envelope target
// byte (exponential curve: below 48 is silence, 255 is full volume);
// rate is stored as the raw LP rate byte, but the speed slider walks
// the 160 distinct chip behaviors in ascending-speed order (see
// lpRateToSlider below). The caption
// next to the rate slider shows the stage's exact duration in ms at
// the 32 kHz chip rate, computed with the core's measured curves
// (lpLib::LP::envelopeLevel/envelopeIncrement, test/lp/probe_lp.cpp).
// ---------------------------------------------------------------------------

namespace {

// exact stage duration in ms at the 32 kHz chip rate. rate 0 never
// arrives (the volume holds); rate 0xff snaps on the next sample. a
// stage that does not move the level (same 26-bit target) has no
// duration of its own, so the full-range (0-255) time is shown - that
// is what the speed slider is being adjusted against.
float lpStageMs(int from, int to, int rate) {
  if (rate <= 0) return -1.0f; // hold
  if (rate >= 0xff) return 0.0f; // snap
  int32_t a = lpLib::LP::envelopeLevel((uint8_t)from);
  int32_t b = lpLib::LP::envelopeLevel((uint8_t)to);
  int32_t delta = b > a ? b - a : a - b;
  if (delta == 0) delta = lpLib::LP::envelopeLevel(255);
  int32_t inc = lpLib::LP::envelopeIncrement((uint8_t)rate);
  if (inc <= 0) return -1.0f;
  double frames = (double)((delta + inc - 1) / inc);
  return (float)(frames * 1000.0 / 32000.0);
}

void lpFmtMs(char* buf, size_t sz, float ms) {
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

// The chip rate byte is not monotonic in speed: 0x80..0xdf duplicate
// the increments of 0x01..0x7f exactly, and only 0xe0..0xfe reaches
// slower than the lower half's slowest (0x01 = 72/sample). The speed
// slider therefore walks the 160 distinct chip behaviors in
// ascending-speed order: 0 = hold (0x00), 1..31 = the unique
// ultra-slow tail (0xfe..0xe0, increments 2..64), 32..158 =
// 0x01..0x7f, 159 = snap (0xff). File format is untouched: points
// still store the raw chip byte; duplicate bytes (0x80..0xdf, only
// reachable from older songs or raw macro/effect values displayed
// here) show at the position of their identical-speed lower twin.
int lpRateToSlider(int rate) {
  if (rate <= 0) return 0;
  if (rate >= 0xff) return 159;
  if (rate >= 0xe0) return 0xff - rate; // 0xfe..0xe0 -> 1..31
  if (rate < 0x80) return rate + 31; // 0x01..0x7f -> 32..158
  // duplicate-speed byte: find its lower-half twin by increment
  int32_t inc = lpLib::LP::envelopeIncrement((uint8_t)rate);
  for (int r = 1; r < 0x80; r++) {
    if (lpLib::LP::envelopeIncrement((uint8_t)r) == inc) return r + 31;
  }
  return 159;
}

int lpSliderToRate(int slider) {
  if (slider <= 0) return 0;
  if (slider >= 159) return 0xff;
  if (slider <= 31) return 0xff - slider; // 1..31 -> 0xfe..0xe0
  return slider - 31; // 32..158 -> 0x01..0x7f
}

} // anonymous namespace

void FurnaceGUI::insEditLP(DivInstrument* ins) {
  static const unsigned char lpMax255=255;
  static const int lpRateSliderMax=159;

  static int selVol=0, selRel=0;

  DivInstrumentLP& lp=ins->lp;

  // shared stage-list editor for the envelope chains. startLevel is
  // the level the chain starts from at stage 0 (0 for the volume
  // chain: key-on starts the volume at silence; for the release
  // chain, the last volume level, which is where the envelope sits
  // when === hits).
  auto stageList=[&](DivInstrumentLPEnvelope& env, int& sel, const char* id, bool allowLoop, int startLevel) {
    if (env.point.empty()) env.point.push_back(DivInstrumentLPPoint(0,0x60));
    if (sel<0 || sel>=(int)env.point.size()) sel=0;

    // per-chain unique ImGui IDs
    char idAdd[80], idDel[80], idUp[80], idDown[80];
    char idLvl[64], idRate[64], idLoop[64], idLs[64], idLe[64];
    snprintf(idAdd,sizeof(idAdd),ICON_FA_PLUS "##addLP_%s",id);
    snprintf(idDel,sizeof(idDel),ICON_FA_MINUS "##delLP_%s",id);
    snprintf(idUp,sizeof(idUp),ICON_FA_CARET_UP "##upLP_%s",id);
    snprintf(idDown,sizeof(idDown),ICON_FA_CARET_DOWN "##downLP_%s",id);
    snprintf(idLvl,sizeof(idLvl),"##LPlvl_%s",id);
    snprintf(idRate,sizeof(idRate),"##LPrate_%s",id);
    snprintf(idLoop,sizeof(idLoop),"##LPloop_%s",id);
    snprintf(idLs,sizeof(idLs),"##LPls_%s",id);
    snprintf(idLe,sizeof(idLe),"##LPle_%s",id);

    float rowH=ImGui::GetFrameHeightWithSpacing();
    ImGui::BeginChild(id,ImVec2(0,rowH*3.5f),true);
    for (int i=0; i<(int)env.point.size(); i++) {
      char lab[64];
      snprintf(lab,sizeof(lab),"%d: lvl %3d spd %3d###%s%d",i+1,env.point[i].level,lpRateToSlider(env.point[i].rate),id,i);
      if (ImGui::Selectable(lab,sel==i)) sel=i;
    }
    ImGui::EndChild();

    if (ImGui::SmallButton(idAdd)) {
      if (env.point.size()<255) {
        DivInstrumentLPPoint np=env.point[sel];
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
        DivInstrumentLPPoint tmp=env.point[sel];
        env.point[sel]=env.point[sel-1];
        env.point[sel-1]=tmp;
        sel--;
        PARAMETER;
      }
    }
    ImGui::SameLine();
    if (ImGui::SmallButton(idDown)) {
      if (sel+1<(int)env.point.size()) {
        DivInstrumentLPPoint tmp=env.point[sel];
        env.point[sel]=env.point[sel+1];
        env.point[sel+1]=tmp;
        sel++;
        PARAMETER;
      }
    }
    ImGui::SetItemTooltip("%s",_("move the selected stage up/down"));

    DivInstrumentLPPoint& p=env.point[sel];

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Level"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    P(CWSliderScalar(idLvl,ImGuiDataType_U8,&p.level,&_ZERO,&lpMax255)) rightClickable
    ImGui::SetItemTooltip("%s",_("envelope target level (0-255) on the chip's exponential curve:\nbelow 48 is silence, 255 is full volume"));

    ImGui::AlignTextToFramePadding();
    ImGui::Text("%s",_("Speed"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x-64.0f*dpiScale);
    int spd=lpRateToSlider(p.rate);
    if (CWSliderScalar(idRate,ImGuiDataType_S32,&spd,&_ZERO,&lpRateSliderMax)) {
      p.rate=(unsigned char)lpSliderToRate(spd);
      PARAMETER;
    }
    rightClickable
    ImGui::SetItemTooltip("%s",_("envelope speed (0-159): 0 = hold the volume, 1-31 = ultra slow, 32-158 = normal range, 159 = snap to the level\nthe number at right is the exact stage time at the 32 kHz chip rate\n(full 0-255 range time when this stage does not change the level)"));
    ImGui::SameLine();
    char cap[32];
    unsigned char from=(sel>0)?env.point[sel-1].level:(unsigned char)startLevel;
    lpFmtMs(cap,sizeof(cap),lpStageMs(from,p.level,p.rate));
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

  // tab order: Sample, Roland LP, Macros (sample tab only -
  // insEditGenericSample would also draw its own generic Macros tab,
  // duplicating the LP one below)
  insTabSample(ins);

  if (ImGui::BeginTabItem("Roland LP")) {
    if (ImGui::BeginTabBar("LPEnvTabs")) {
      if (ImGui::BeginTabItem(_("Volume"))) {
        stageList(lp.vol,selVol,"LPVolStages",true,0);
        ImGui::EndTabItem();
      }
      if (ImGui::BeginTabItem(_("Release"))) {
        P(ImGui::Checkbox(_("Fade out on note release (===)"),&lp.relEnable))
        ImGui::SetItemTooltip("%s",_("the release chain runs only on === (note release), never on plain OFF;\nplain OFF cuts the voice dead immediately"));
        ImGui::BeginDisabled(!lp.relEnable);
        stageList(lp.rel,selRel,"LPRelStages",false,lp.vol.point.empty()?255:lp.vol.point.back().level);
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
    macroList.push_back(FurnaceGUIMacroDesc(_("Envelope rate"),&ins->std.ex1Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Envelope level"),&ins->std.ex2Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    drawMacros(macroList,macroEditStateMacros,ins);
    ImGui::EndTabItem();
  }

}
