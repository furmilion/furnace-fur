# sc55mon - headless Nuked-SC55 effect-register monitor

Vendored Nuked-SC55 core (https://github.com/nukeykt/Nuked-SC55, GPLv2,
see LICENSE and UPSTREAM-README.md) plus:

- sc55mon.cpp - headless harness: boots the module from a ROM set and
  snapshots the GP chip effect registers (pcm.ram2[28..31], pcm.ram1[31])
  for each GS reverb/chorus macro setting.
- sdl_shim/ - the tiny SDL2 surface mcu.cpp uses (no real SDL needed).
- lcd_stub.cpp - no-op LCD (mcu.cpp still drives the LCD controller).
- sc55presets.py - dump.csv -> src/engine/platform/sound/gp/gp_fx_presets.inc.
- build.sh - builds ./sc55mon with g++.

See ../../README.md ("Пресеты эффектов из настоящего SC-55") for the
workflow and the ROM file names per model.
