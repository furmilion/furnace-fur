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
so the ROM space is 1 MiB - the probe loaded only the lower 512 KiB);
a wave window is `2^sizeLog2` pages, aligned
to its size, loop or one-shot. Playback advances `increment/256`
samples/frame, so a sample recorded at 32 kHz plays at natural speed for
pitch word `5000h`-ish scaling: `increment = 256 * noteFreq/baseFreq`.

## Furnace platform integration (v1, synth partials)

`python3 test/la32/chkla32.py` renders minimal LA32 modules headless and
measures the WAV. All checks pass (2026-12-21):

- pitch law: notes 48/96/108/120 measure 8.00/131.43/261.43/522.86 Hz
  against 8.18/130.81/261.63/523.25 expected (<0.5%); the sawtooth -1
  octave compensation is correct (261.43 Hz for note 108).
- ramp B attack: rate 7F settles in ~35 ms; rate 40 reaches the same
  settled RMS (2212) after ~1 s, with early RMS 0.5 - the doubling law.
- OFF hard-cuts (RMS 2211.8 -> 0.0 within 0.1 s); `===` with the release
  chain enabled keeps sounding (1429.2 just after, 5.6 at +2 s, 0.0 at
  +5 s); `===` with release disabled cuts like OFF.
- a looping ramp B chain keeps oscillating (window RMS 0..1379 forever).
- pattern volume: vol FF vs 7F gives RMS ratio 0.500 - the volume is
  baked into the (log-domain) ramp target as -16 levels per halving.
- cutoff 0 is silent, as on the chip.
- the four stereo pairs are eight real outputs (pair p -> master
  channels 2p/2p+1): a note on pair 2 alone is dropped by the stereo
  CLI export instead of being summed in (fixture `pair2drop`).
- tracker pitch effects (they arrive as `DIV_CMD_PITCH` /
  `DIV_CMD_NOTE_PORTA` / `DIV_CMD_LEGATO`, which dispatch must implement):
  slide up `01` runs away from 261 Hz, slide down `02` collapses to the
  floor, tone portamento `03` settles exactly on the 523.25 Hz target,
  vibrato `04` wobbles 250-270 Hz around the note, arpeggio `00` alternates
  261/523 per tick, fine pitch `E5` shifts +127/128 semitone (278 Hz),
  shortcut slides `E1`/`E2` land exactly an octave away, and a slide on a
  PCM partial moves the sample rate (500 -> 1316 Hz). On the old code all
  of these left the frequency stuck at the note (262 Hz).
- LA32 pattern effects `20xx`–`29xx` (per-system handlers in sysDef ->
  dedicated `DIV_CMD_LA32_*` commands): mode switch square->saw live and
  across retriggers, no-op on sample channels; pulse width (RMS
  2212->1446, even harmonics appear); manual amplitude ramp from the
  `22xx`-armed rate (slow ~1 s decay vs the `7F` chain stage); the
  direction bit writes the target byte (up = 255, down = 0) so the ramp
  crawls to that extreme from anywhere; the rate always applies (a
  running ramp is reprogrammed at once), but the direction write only
  happens while no target is active; a `22xx`/`24xx` on a note row is
  captured at key-on and applies to that note's stages after the first
  (the attack stage keeps the instrument rate, the next note resets);
  filter ramp `24xx`/`25xx` opens the cutoff (RMS 1578->
  2209); `26xx` cutoff 0 silences; `27xx` resonance 31 + decay 7 at
  cutoff 0x90 explodes H3/H1 (0.22 -> 6.12); `28xx` moves the partial to
  another output pair (out of the stereo mix and back); `29xx` ring
  mutes the dry output of the first partial of a pair; C64-style
  slides `2Axx`–`2Dxx` (pulse width up/down, cutoff up/down, xx per
  tick, `xx=00` stops: harmonic grows 0.00->0.81 then freezes, cutoff
  slide opens RMS 6->2212 and closes 2212->0); wavetable partials
  stretched over the reserved per-channel ROM pages (sine stays pure
  at H3 0.001, square H3 0.309, both at the exact note frequency;
  wave-macro frame switch mid-note without retrigger).

The vendored core carries two small, documented Furnace additions:
an explicit clamp instead of `std::clamp` (so it builds under the
project's C++14; MSVC precompiled headers reject a per-file
`/std:c++17`), and a per-slot bus-contribution tap used only by the
channel oscilloscopes (the audio path is unchanged).

TVF pitch tracking (measured 2026-12-21, `probe_tvfilter.cpp`): at a
fixed cutoff byte the harmonic ratios and the fundamental amplitude are
identical across pitches (cutoff `C0h`: H3/H1 = 0.331, H5/H1 = 0.196,
H7/H1 = 0.137 at 125/250/500 Hz). The chip's TVF is memoryless
phase-domain waveshaping (`computeVoiceSynth` derives everything from
the phase), so the waveform shape per period is pitch-invariant and
the cutoff in Hz is proportional to f0 - brightness is glued to pitch,
unlike an analog VCF with an absolute cutoff. The cutoff byte also
scales the amplitude (40h is ~300x quieter than C0h at the same pitch).

Changing partial type on the fly (measured 2026-12-21, `probe_switch.cpp`):
the chip itself allows it - r1/r4 are decoded both ways every slot and the
type is chosen per slot by r4 bit 7, while phase and ramp counters are
shared state. Measured, all without retriggering (no pitch-F phase reset):
- square -> saw by flipping r4 bit 6: the fundamental jumps an octave up
  (the known saw quirk); phase delta across the flip is exactly one
  increment (4096 at word 9000h) and ramp B stays at level D0 `0xd0`. With
  the platform's -1 octave pitch compensation the fundamental is restored.
- synth -> PCM (r4 bit 7, r1 pages, window nibble): playback starts at the
  sample matching the oscillator phase fraction (`phase>>8 & 0x7ff` of the
  page), and word 9000h with a 2048-sample loop gives the same 250 Hz
  (16 samples/frame). PCM -> synth likewise resumes at once.
- caveat: ramp meanings swap with the type. Synth ramp A is the cutoff
  offset (parked at 0), PCM ramp A is the wave-1 gain, so a bare type flip
  with A at 0 stays silent until A is raised (raising A alone, no
  retrigger, makes it sound). A musical type morph must reprogram the
  ramps together with r1/r4.
- caveat: a one-shot PCM read that ran out (`pcmEnded`) stays muted across
  type flips - flipping to synth and back to the same one-shot window is
  still silent (RMS 0.0) until the partial is retriggered via pitch F, or
  the window loop bit is set (`advanceWindow` resumes the read).
In the Furnace platform only the wave (square/saw) part is exposed today:
an instrument change on a sounding channel reprograms the synth registers
and pitch in `tick()` (`insChanged`), so square <-> saw already switches
live; PCM partials (wave = Sample) are not implemented yet.

Ring modulation (measured 2026-12-21, `probe_ring.cpp`): slots form
adjacent pairs (2n, 2n+1); every slot's raw sum is held as the next
slot's modulator. The odd slot's ring bit replaces its output with the
product modulator x own sum (one split 14x8 multiply, ~= mod*sum/8192).
Measured via the slot tap and dry-only reference renders:
- ring on/on: even tap exactly 0, odd tap fits k*dry_even*dry_odd with
  k = 1.223e-4 and relative residual 0.008 (multiplier truncation).
- even ring off: modulator heard dry, product bit-identical.
- odd ring off: carrier dry, bit-identical; even stays muted.
- PCM sine 250 Hz modulator x square 500 Hz carrier: spectrum peaks
  only at 750/250 Hz (40.2/40.1), the dry carrier's 500 Hz suppressed
  to 0.2 (~200x down).
- an interpolated PCM carrier is never ring modulated: it passes dry
  bit-identical (sidebands at 500/1000 Hz >40 dB below the 750 Hz peak),
  though interpolated PCM works fine as the modulator of the next slot.
In Furnace terms (channel = slot): enable Ring modulation on channel
2/4/6... (the carrier, second of the pair) for the product, and on the
preceding channel too if the modulator's dry output should be muted.

Pan law (measured 2026-12-21, `probe_pan.cpp` + wrapper renders in
`chksla32.py`): the 3-bit pan is a linear (constant-sum) law - left gain
`(pan*73)>>2` of 128, right the complement - so L+R is constant across
pans 0-6 (measured sum 1.0000 of full scale at every step). Two quirks:
pan 7 mutes the right side entirely (left then 127/128), and there is no
exact centre (3.5 would be centre; 3 = 54/74, 4 = 73/55). Pan changes
apply on the very next slot computation, and the four output pairs pan
independently. The platform maps Furnace panL/panR to chip pan
`round(panL*7/(panL+panR))`: the default (255/255) lands on chip pan 4,
linear-pan effect 128 lands on chip pan 3 (both verified in rendered
wavs; the test fixture's systemPan 0.5 halves the left ear in the wav
and is accounted for in the expectations).

Samples under the magnifier (`probe_pcm.cpp`, `chksla32.py`): sample
advance is `exp2Fixed(pitchWord)/256` per frame (measured exact at
powers of two, -0.23% at 22050/44100 center rates); a looped window
wraps to its base every window-length frames, a one-shot mutes exactly
at the window end after playing any encoded zeros; tiled loops whose
cycle does not divide the window click at the wrap (9.6x the natural
max step) unless the window is enlarged or its tail crossfaded - the
platform does both. PCM staging matches synth staging (probe ratio
1.0006, wrapper sine-peak/square-RMS 1.009). Windows must be aligned to their size (the chip masks the page
register to derive the window base) - the packer pads the cursor up
to the window alignment or the sample plays the previous sample's
last page first (caught by the `alignpack` fixture).
Loop start points are ignored on LA32 (no loop-start register; the
sample editor warns YM2608-style and the sample loops from its start),
and backward/ping-pong modes degrade to a forward loop (editor warns)
instead of being unrolled into the window. Fixture caveats found the
hard way: rendered WAVs are 44100 Hz although the chip runs at 32000
(engine resamples), and the engine output has a ~13 Hz DC high-pass
(`blip_set_dc`) that eats DC and slow ramps in fixtures - use AC
signals with short segments for those tests. v244 note maps store
entries for notes 60..179 only.

Samples + partial macros (Task 16, verified in `chksla32.py`): with
"use sample" on, the partial plays the instrument's sample from a
1 MiB wave ROM built by `renderSamples()` - power-of-two windows per
sample (at most 128 pages = 262144 samples; page 255 is the silent
page), forward-loop samples tile `[0, loopEnd)`, empty samples play
the silent page, and a sample that does not fit is not loaded and the
partial is silent (no synth fallback). Samples may also be stored in
the native `LA32` editor format (depth 18: raw chip log pairs - the
codec lives in `DivSample::render`; raw-file import goes through the
same 2-bytes-per-sample count - `probe_rawla32.cpp` guards it, an
N-byte file must import as N/2 samples, not N). The sample map's note
column is honored too - the sample sounds at the mapped note and the
offset (`sampleNoteDelta`) is carried into legato/portamento/arpeggio
(`mapfreq`/`maparp`/`mapporta` fixtures: pattern 108 mapped to 96
sounds 250 Hz, arpeggio alternates 250/500, a porta to 120 settles at
500). PCM pitch is centred so the
sample's center rate plays at note `108` (C-4). Ramp B carries the
amplitude envelope in PCM mode too (ramp A is parked at 0, it would
be the wave-1 gain). The Type macro (Ex1: 0 square / 1 saw) is only
consulted WITHOUT "use sample" (with it on, the partial always plays
the sample and the macro row is hidden in the GUI); it switches a
sounding synth partial live without retriggering - chip phase/ramp
state is shared across the type bit. Ex2-Ex7 override
cutoff/resonance/resonance-decay/ramp-A level/pulse width/ring live;
Ex5 (ramp A level) bypasses the ramp A chain; Ex8 overrides the ramp
A (filter) rate of every stage, and Ex9 does the same for ramp B.
Volume (pattern/macro) rescales of the current ramp B stage move
promptly (rate `7F`, unless Ex9 overrides): at the stage rate a fast
looping volume macro would be averaged away by a slow stage (caught
by the `volloopx` fixture: RMS 4283 averaged vs 2801 toggling). The
chip register file is exposed as a register pool (512 bytes) for the
register viewer/debugger. The single Panning macro (PanL slot,
0..7) writes the chip pan register directly.

Two integration traps found by measurement, both fixed:
the platform must answer `DIV_CMD_GET_VOLMAX` with 255, otherwise
playback clamps the channel volume to 0 at the first note; and the
ramp level is a 14-bit **log** level (amplitude doubles every 16 level
units), so tracker volume enters as a level offset, not a multiplier.
