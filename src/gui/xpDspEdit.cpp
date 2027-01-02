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

#include "gui.h"
#include "imgui.h"
#include "misc/cpp/imgui_stdlib.h"
#include "../engine/xpdspasm.h"
#include "../engine/platform/xp.h"
#include "../engine/sysDef.h"

// Find the first XP dispatcher in the song. Returns NULL if none.
static DivPlatformXP* findXPDispatch(DivEngine* e) {
  for (int i=0; i<e->song.systemLen; i++) {
    if (e->song.system[i]==DIV_SYSTEM_XP) {
      return (DivPlatformXP*)e->getDispatch(i);
    }
  }
  return NULL;
}

void FurnaceGUI::drawXPDSP() {
  if (nextWindow==GUI_WINDOW_XP_DSP) {
    xpDspOpen=true;
    ImGui::SetNextWindowFocus();
    nextWindow=GUI_WINDOW_NOTHING;
  }
  if (!xpDspOpen) return;
  if (ImGui::Begin("XP DSP",&xpDspOpen,globalWinFlags,_("XP DSP"))) {
    DivPlatformXP* p=findXPDispatch(e);

    if (p==NULL) {
      ImGui::TextWrapped("%s",_("Add a Roland XP chip to edit the effects DSP program."));
    } else {
      // Program selector: pattern effect 30xx = program + 1
      // (00 = bypass/nothing, 01 = built-in echo).
      if (xpDspProg<0) xpDspProg=0;
      if (xpDspProg>253) xpDspProg=253;
      int progDisplay=xpDspProg+1;
      ImGui::SetNextItemWidth(120.0f*dpiScale);
      if (ImGui::InputInt(_("Program (1-254)"),&progDisplay)) {
        if (progDisplay<1) progDisplay=1;
        if (progDisplay>254) progDisplay=254;
        xpDspProg=progDisplay-1;
        e->reloadXPDSP(xpDspProg);
      }
      ImGui::SameLine();
      ImGui::TextDisabled("%s 30%02X",_("pattern effect:"),xpDspProg+1);

      // Source editor - large multi-line input. Direct binding to song state.
      ImVec2 avail=ImGui::GetContentRegionAvail();
      avail.y-=ImGui::GetFrameHeightWithSpacing()*6.0f;  // reserve space for controls
      if (avail.y<100.0f*dpiScale) avail.y=100.0f*dpiScale;

      ImGui::InputTextMultiline(
        "##XPDSPDSPSource",
        &e->song.xpDspSources[xpDspProg],
        avail,
        ImGuiInputTextFlags_AllowTabInput
      );

      if (ImGui::Button(_("Apply"))) {
        e->reloadXPDSP(xpDspProg);
      }
      ImGui::SameLine();
      if (ImGui::Button(_("Clear"))) {
        e->song.xpDspSources[xpDspProg]="";
        e->reloadXPDSP(xpDspProg);
      }
      ImGui::SameLine();
      if (ImGui::Button(_("Load echo example"))) {
        e->song.xpDspSources[xpDspProg]=xpDspExampleEcho;
        e->reloadXPDSP(xpDspProg);
      }

      ImGui::TextWrapped("%s",_("Select this program with pattern effect 30xx = program + 1 (00 = bypass/nothing, 01 = built-in echo, 02-FF = programs 1-254). Feed it with the instruments' Send C/D or pattern effects 11xx/12xx."));

      // Status line + diagnostics. These come from the last reset() or
      // reloadDSP() call on the platform; empty if nothing compiled yet.
      const std::vector<std::string>& errs=p->getDSPErrors();
      const std::vector<std::string>& warns=p->getDSPWarnings();
      int steps=p->getDSPStepsLoaded();

      if (!errs.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text,ImVec4(1.0f,0.4f,0.4f,1.0f));
        for (const std::string& err : errs) ImGui::TextWrapped("error: %s",err.c_str());
        ImGui::PopStyleColor();
      } else {
        ImGui::Text(_("%s: %d slot%s"),_("program"),steps,(steps==1)?"":"s");
      }

      if (!warns.empty()) {
        if (ImGui::TreeNodeEx(
              "warnings",
              ImGuiTreeNodeFlags_DefaultOpen,
              _("warnings (%d)"),(int)warns.size())) {
          for (const std::string& w : warns) ImGui::BulletText("%s",w.c_str());
          ImGui::TreePop();
        }
      }
    }
  }
  ImGui::End();
}
