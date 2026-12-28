# Roland XP tests

- `probe_xp.cpp` — core-only check of the vendored gearmulator XP
  core (`src/engine/platform/sound/xp/`, GPL-3.0): programs one voice
  in LDPCM mode (the LP byte law; XP's native FCE-DPCM needs the
  packed exponent cache), launches it through the release mask
  (write 0x3900, commit on read), loads a 2-slot DSP passthrough
  program (ioCtrl=1 emits mixer-bank words 0/1 on bus A), and
  measures the pitched tone on the serial output. Verifies the
  pitch register law (octave per +0x4000 of the top nibble, ~4 cells
  per frame at 0x3FFFF).

  ```
  cd test/xp && ./build_probe_xp.sh
  ```

- `chkxp.py` — headless render checks for the Furnace XP platform
  (once the platform wrapper lands).
