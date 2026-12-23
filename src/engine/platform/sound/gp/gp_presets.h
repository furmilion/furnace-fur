/* Roland GP effect-program presets.
 *
 * Captured from real SC-55 units by running the emulator with the original
 * ROM set and monitoring the GP chip's effect registers (see
 * test/gp/nuked-sc55/: sc55mon boots the ROMs, switches the GS reverb and
 * chorus macros and snapshots Ram2[28..31]/Ram1[31]; sc55presets.py turns
 * the dump into gp_fx_presets.inc).
 *
 * Each entry holds the exact words DivPlatformGP::writeEffectProgram()
 * writes for one (reverb macro x chorus macro) combination.
 */
#pragma once
#include <stdint.h>

struct GpFxPreset {
  uint16_t fxa[12]; // Ram2[28] ERAM layout A
  uint16_t fxb[10]; // Ram2[29] ERAM layout B
  uint16_t dac[10]; // Ram2[30] effect coefficients
  uint16_t lfo[11]; // Ram2[31] chorus
  uint32_t line[3]; // Ram1[31] chorus line END/LOOP/CUR (24-bit)
};

#include "gp_fx_presets.inc"

// Returns the captured preset for GS reverb macro revType and chorus macro
// chType (0..7), or 0 when the dump has not been captured yet (the engine
// then falls back to the computed default program).
static inline const GpFxPreset* gpFxPreset(int revType, int chType) {
  if (!gpFxPresetsCaptured) return 0;
  if (revType < 0 || revType > 7 || chType < 0 || chType > 7) return 0;
  return &gpFxPresets[revType][chType];
}
