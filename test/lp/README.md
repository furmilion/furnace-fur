# Roland LP tests

- `probe_lp.cpp` — gearmulator's `lp_test.cpp` (GPL-3.0) run against the
  ported core in `src/engine/platform/sound/lp/`: measured envelope
  curves (hash-checked), the shared interpolation ROM, envelope
  commit/IRQ semantics, predictor wrapping and loop-anchor behavior.
  Build & run:

  ```
  cd test/lp && ./build_probe_lp.sh && ./probe_lp
  ```

- `chklp.py` — headless render checks for the Furnace LP platform
  (builds minimal `.fur` modules with system `0x202` / instrument type
  70, renders with `build/furnace`, measures the WAV): sample pitch
  law, envelope attack timing, OFF hard cut, `===` release chain,
  one-shot decay to silence, sample-map freq column, linear pattern
  volume scaling.

  ```
  python3 test/lp/chklp.py
  ```
