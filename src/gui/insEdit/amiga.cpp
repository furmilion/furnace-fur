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
#include <cmath>
#include <cstdio>

// Roland GP: the TVF cutoff frequency for a Cutoff macro step taken from the
// full-range (coefficient index) scale.
//
// Measured in test/gp/probe_cutoffres.cpp against the shipped filter block:
// the chip decodes TvCutoffLevel as coarse = reg>>8, fine = (reg>>1)&127 and
// the SVF coefficient is f = coarse/128 + fine/8192 = n/8192 with
// n = 64*coarse + fine. For a Chamberlin state-variable filter the cutoff is
// fc = fs*asin(f/2)/pi, fs = 24e6/725.
void macroHoverGPCutoffHz(int id, float val, void* u) {
  (void)u;
  static const double fs=33103.44827586207;
  int n=(int)(val+0.5f);
  if (n<0) n=0;
  if (n>8192) n=8192;
  double f=n/8192.0;
  double hz=(f<=0.0)?0.0:(fs*asin(f/2.0)/3.14159265358979323846);
  if (hz<0.5) {
    ImGui::SetTooltip("%d: %d\n%s",id,(int)val,_("filter closed (0 Hz)"));
  } else if (hz<1000.0) {
    ImGui::SetTooltip("%d: %d\nâ %.1f Hz",id,(int)val,hz);
  } else {
    ImGui::SetTooltip("%d: %d\nâ %.3f kHz",id,(int)val,hz/1000.0);
  }
}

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
      // The TVF coefficient index the Cutoff macro carries when the
      // instrument's "Full range" scale is on. Measured in
      // test/gp/probe_cutoffres.cpp: the 15-bit TvCutoffLevel register
      // decodes as coarse/128 + fine/8192 = (64*coarse + fine)/8192, so the
      // single integer n = 64*coarse + fine decides the cutoff. That is 8256
      // distinct values in the register, but the chip clamps the level
      // register at target<<7 = 32640 and no rate byte holds anything above
      // it, so n = 0..8192 (8193 distinct cutoffs) is the real maximum.
      const int gpCutMacroMax=ins->gp.cutMacroWide?8192:255;

      macroList.push_back(FurnaceGUIMacroDesc(_("Send A (reverb)"),&ins->std.ex4Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER],
        false,NULL,NULL,false,NULL,false,NULL,false,false,
        _("reverb send level, 0-255 (unity 128)\nbus A of the DSP effects unit\nwritten to the chip as you step through the macro\nthe 11xx pattern effect does the same")));
      macroList.push_back(FurnaceGUIMacroDesc(_("Send B (chorus)"),&ins->std.ex5Macro,0,255,158,uiColors[GUI_COLOR_MACRO_OTHER],
        false,NULL,NULL,false,NULL,false,NULL,false,false,
        _("chorus send level, 0-255 (unity 128)\nbus B of the DSP effects unit\nthe 12xx pattern effect does the same")));
      // filter and volume ramp macros. each pair is only in charge while the
      // matching envelope is switched off in the Roland GP tab ("Use
      // envelope"): with the envelope on it owns those registers and the
      // macro is ignored.
      if (ins->gp.cutMacroWide) {
        macroList.push_back(FurnaceGUIMacroDesc(_("Cutoff"),&ins->std.algMacro,0,gpCutMacroMax,160,uiColors[GUI_COLOR_MACRO_FILTER],
          false,NULL,macroHoverGPCutoffHz,false,NULL,false,NULL,false,false,
          _("TVF cutoff - FULL RANGE: the value is the filter's coefficient index\n0-8192, which gives 8193 distinct cutoff frequencies\n(0 Hz to about 5517 Hz), roughly 0.5 Hz per step\nacts only while the filter's \"Use envelope\" is off (Roland GP tab)\nthe tooltip over each step shows the frequency it sets")));
      } else {
        macroList.push_back(FurnaceGUIMacroDesc(_("Cutoff"),&ins->std.algMacro,0,255,160,uiColors[GUI_COLOR_MACRO_FILTER],
          false,NULL,NULL,false,NULL,false,NULL,false,false,
          _("TVF cutoff - LEGACY SCALE, 0-255 level byte\nthis only reaches 129 distinct cutoff frequencies\n(fine steps of the filter cannot be expressed through this scale)\nact only while the filter's \"Use envelope\" is off (Roland GP tab)\nswitch to full range in the Roland GP tab > Filter to get 8193 steps")));
      }
      macroList.push_back(FurnaceGUIMacroDesc(_("Resonance"),&ins->std.ex2Macro,0,127,160,uiColors[GUI_COLOR_MACRO_FILTER],
        false,NULL,NULL,false,NULL,false,NULL,false,false,
        _("TVF damping, RAW 0-127 - lower is MORE resonance\n0 = no damping: the filter self-oscillates at the cutoff frequency\n32 = Q 4 (strong resonance), 64 = Q 2, 127 = Q 1 (heavy damping)\nthis is the whole range of the Control register's damping field,\nso it needs no widening\nacts only while the filter's \"Use envelope\" is off\nthe 14xx pattern effect does the same")));
      macroList.push_back(FurnaceGUIMacroDesc(_("Volume Ramp Speed"),&ins->std.ex6Macro,0,255,160,uiColors[GUI_COLOR_MACRO_ENVELOPE],
        false,NULL,NULL,false,NULL,false,NULL,false,false,
        _("speed byte of the Vol1 volume envelope ramp, 0-255\n0xBA = instant, 0xFF = the slowest, 0x00 = frozen (hold)\nthis is a raw chip rate byte, so 0-255 is already its whole range\nwrite it BEFORE Volume Ramp Target in the same row:\nthe speed arms the ramp, the target then sweeps to it\nacts only while the volume's \"Use envelope\" is off\nthe 17xx pattern effect does the same")));
      macroList.push_back(FurnaceGUIMacroDesc(_("Volume Ramp Target"),&ins->std.ex7Macro,0,255,160,uiColors[GUI_COLOR_MACRO_ENVELOPE],
        false,NULL,NULL,false,NULL,false,NULL,false,false,
        _("target level of the Vol1 volume envelope ramp, 0-255\nwith a speed set it sweeps there, without one it jumps\nthis is a raw level byte, so 0-255 is already its whole range\nacts only while the volume's \"Use envelope\" is off\nthe 18xx pattern effect does the same")));
    }

    if (ins->type==DIV_INS_GP) {
      ImGui::TextDisabled("%s",_("hover a macro's name for what it does and when it acts"));
      if (ins->gp.cutMacroWide) {
        ImGui::TextDisabled("%s",_("Cutoff is on FULL RANGE (0-8192) - 8193 distinct cutoffs"));
      } else {
        ImGui::TextDisabled("%s",_("Cutoff is on the legacy 0-255 scale - switch to full range in Roland GP > Filter for 8193 steps"));
      }
    }
    drawMacros(macroList,macroEditStateMacros,ins);
    ImGui::EndTabItem();
  }
}
