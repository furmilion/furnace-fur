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

void FurnaceGUI::insEditGenericSample(DivInstrument* ins, int volMacroMax, int panMacroMax) {
  std::vector<FurnaceGUIMacroDesc> macroList;

  insTabSample(ins);

  if (ins->amiga.useWave) {
    insTabWavetable(ins);
  }

  if (ImGui::BeginTabItem(_("Macros"))) {
    // macros go here...
    macroList.push_back(FurnaceGUIMacroDesc(_("Volume"),&ins->std.volMacro,0,volMacroMax,160,uiColors[GUI_COLOR_MACRO_VOLUME]));
    macroList.push_back(FurnaceGUIMacroDesc(_("Arpeggio"),&ins->std.arpMacro,-120,120,160,uiColors[GUI_COLOR_MACRO_PITCH],true,NULL,macroHoverNote,false,NULL,true,ins->std.arpMacro.val));
    if (ins->type!=DIV_INS_GP) {
      // GP plays samples from the wave ROM and has no wavetable mode
      macroList.push_back(FurnaceGUIMacroDesc(_("Waveform"),&ins->std.waveMacro,0,MACRO_WAVE_COUNT,160,uiColors[GUI_COLOR_MACRO_WAVE],false,NULL,NULL,false,NULL));
    }
    if (ins->std.panLMacro.mode) {
      macroList.push_back(FurnaceGUIMacroDesc(_("Panning"),&ins->std.panLMacro,-16,16,63,uiColors[GUI_COLOR_MACRO_OTHER],false,macroQSoundMode));
      macroList.push_back(FurnaceGUIMacroDesc(_("Surround"),&ins->std.panRMacro,0,1,32,uiColors[GUI_COLOR_MACRO_OTHER],false,NULL,NULL,true));
    } else {
      macroList.push_back(FurnaceGUIMacroDesc(_("Panning (left)"),&ins->std.panLMacro,0,panMacroMax,158,uiColors[GUI_COLOR_MACRO_OTHER],false,macroQSoundMode));
      macroList.push_back(FurnaceGUIMacroDesc(_("Panning (right)"),&ins->std.panRMacro,0,panMacroMax,158,uiColors[GUI_COLOR_MACRO_OTHER]));
    }
    macroList.push_back(FurnaceGUIMacroDesc(_("Pitch"),&ins->std.pitchMacro,-2048,2047,160,uiColors[GUI_COLOR_MACRO_PITCH],true,macroRelativeMode));
    macroList.push_back(FurnaceGUIMacroDesc(_("Phase Reset"),&ins->std.phaseResetMacro,0,1,32,uiColors[GUI_COLOR_MACRO_OTHER],false,NULL,NULL,true));
    if (ins->type==DIV_INS_GP) {
      macroList.push_back(FurnaceGUIMacroDesc(_("Send A (reverb)"),&ins->std.ex4Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Send B (chorus)"),&ins->std.ex5Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER]));
      // filter and volume ramp macros. each pair is only in charge while the
      // matching envelope is switched off in the Roland GP tab ("Use
      // envelope"): with the envelope on it owns those registers and the
      // macro is ignored.
      macroList.push_back(FurnaceGUIMacroDesc(_("Cutoff"),&ins->std.algMacro,0,255,160,uiColors[GUI_COLOR_MACRO_FILTER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Resonance"),&ins->std.ex2Macro,0,127,160,uiColors[GUI_COLOR_MACRO_FILTER]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Volume Ramp Speed"),&ins->std.ex6Macro,0,255,160,uiColors[GUI_COLOR_MACRO_ENVELOPE]));
      macroList.push_back(FurnaceGUIMacroDesc(_("Volume Ramp Target"),&ins->std.ex7Macro,0,255,160,uiColors[GUI_COLOR_MACRO_ENVELOPE]));
    }

    if (ins->type==DIV_INS_GP) {
      ImGui::TextDisabled("%s",_("Cutoff and Resonance act only while the filter's \"Use envelope\" is off;\nVolume Ramp Speed and Volume Ramp Target only while the volume's is off (Roland GP tab)"));
    }
    drawMacros(macroList,macroEditStateMacros,ins);
    ImGui::EndTabItem();
  }
}
