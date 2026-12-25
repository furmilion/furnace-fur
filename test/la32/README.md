# LA32 (Roland MT-32 family) — measurements before platform integration

Core ported verbatim from gearmulator (`source/ronaldo/custom_chips/la32`,
itself derived from Nuked-MT32, GPL-2.0-or-later) into
`src/engine/platform/sound/la32/`. `probe_la32.cpp` (build:
`./build_probe_la32.sh`) measures the shipped core:

## Chip shape

- 32 time-multiplexed partial slots; one frame of 32 slots = one output
  sample at **32000 Hz** (`La32Clock = 16384000`, slot rate = clock/16).
- Each partial is SYNTH (square/sawtooth + resonant wave) or PCM (reads the
  external wave ROM), with two envelope ramps, pan 0..7 and ring modulation.
  Output: 4 stereo pairs (indices 0..3 left, 4..7 right).
- Ramp A offsets the synth cutoff / scales PCM wave 1; ramp B is the synth
  amplitude / PCM wave 2 gain. Group modulation words (r5, shared by slot
  groups of 8) add smoothed pulse-width/cutoff/amplitude offsets; the
  smoothing settles at `state = target/2`, so neutral is targets
  `8000h/8000h/FFFC`, states `4000h/4000h/7FFEh`.

## Pitch word -> frequency (measured, square partial)

`freq = 32000 * exp2Fixed(word) / 2^19`, where the phase increment is
`exp2Fixed(word) = mantissa[word & 4095] << (word >> 12) >> 9`
(~ `8 * 2^(word/4096)`). Octave nibble steps exactly ×2 (word `9000h` =
250.0 Hz measured), fraction is 1/4096 octave (semitone = 341.33 units).
Word `A000h` = 500 Hz, `C000h` = 2000 Hz. A440 needs word ≈ `9D1Ah`.
Octave `F` = partial inactive. Range: ~0.49 Hz to ~8 kHz.

The "sawtooth" synth partial rings an octave above the square fundamental
for the same pitch word (measured sine-like wave at 2×); a platform must
compensate by one octave when programming saw partials. Square duty is set
by pulse width: pw `00` = 50%, doubling down per `40h` (80h = 12.5%).

## Ramps (measured)

Counter is 26-bit, level in bits [25:18] (target compared there), step per
frame `exp2Fixed(rate << 9)` — every +8 of rate doubles the step. Frames to
reach target `D0h` from 0: rate `7F` = 114 frames (3.6 ms), `60` = 1664
(52 ms), `40` = 26624 (0.83 s), `30` = 106496 (3.3 s); rates ≤ 20 need
>6 s for that target. Rate 0 holds the level (and raises no event).

## PCM ROM format (measured)

With config bit 1C1h[6] set (MT-32 format), a sample is 2 ROM bytes:
`first = sign<<7 | (log>>6)&7F`, `second = (log>>13&1)<<6 | log&3F`.
Output amplitude ∝ `2^(log/1024)` — 1024 log units per doubling, measured
fit exact (log `3000h` = 1/16 of max, `3800h` = 1/4, `3C00h` = 1/2).
So a 16-bit sample `m` encodes as
`log = clamp(round(3FFFh + 1024*log2(|m|/32767)), 0, 3FFFh)`.
With the format bit clear every non-zero sample collapses to log `2000h`.
Peak output at ramp target `D0h` was only ~1007 of 32767 — the platform
needs output gain staging (like GP).

PCM addressing: position within a 2048-sample page, page byte (bit 7 = A19,
so the ROM space is 512 KiB); a wave window is `2^sizeLog2` pages, aligned
to its size, loop or one-shot. Playback advances `increment/256`
samples/frame, so a sample recorded at 32 kHz plays at natural speed for
pitch word `5000h`-ish scaling: `increment = 256 * noteFreq/baseFreq`.
