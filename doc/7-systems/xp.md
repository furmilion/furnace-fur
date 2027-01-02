# Roland XP

the Roland XP PCM sound engine of the SC-88 series and the JV-1080/JV-2080. the chip shares the 384x12-bit interpolation ROM of the GP/LP engines; its per-voice TVF filter is driven by envelope chains here (parked wide open by default; the filter mode is selectable per instrument), while the effects DSP runs small programs of our own (bypass, an echo, and custom programs written in the XP DSP editor; see the effects DSP section).

this chip features:

- 64 voices of LDPCM sample playback at a `44100 Hz` rate - one Furnace channel per voice; the output is stereo (each voice sends to both mixer buses)
- samples are packed into a `128 MiB` wave ROM at song load (8 chip-selects of 16 MiB, each with sixteen 1 MiB banks - the chip's full address space, four times the SC-8850's 32 MiB): LDPCM-encoded by default (packed sequentially, a sample must fit in one bank window; a sample can also be stored directly in this format - the `LDPCM` depth in the sample editor, 1 byte per sample), or in the chip's native **FCE-DPCM** format when the sample is stored as FCE-DPCM (depth 17 in the sample editor: signed mantissa bytes plus exponent nibbles - like the GP, the first 32 KiB of every bank is reserved for the delta-scalar table the exponent fetch reads at blockAddr>>5, and streams live after it on a 16-byte grid; oversize FCE samples fall back to LDPCM with a log warning); a sample that does not fit its bank or the ROM is not loaded (its voice is silent) and the packer logs it. forward loops can start and end anywhere: wrap bytes after the loop region keep the chip's free-running 18-bit DPCM accumulator seamless across repeats. backward and ping-pong loops use the hardware reverse/alternate traversal bits (the core integrates the stored deltas in fetch order, like GP/LP, so backward samples are stored mirrored and ping-pong cycles are made to sum to exactly zero). one-shot samples decay to silence at the end instead of hanging on a DC level
- the pitch law: the chip pitch register is inverted from the note frequency (cells per frame = register increment / 65536). the sample plays at its center rate at note C-4 (108), scaled by the note ratio. the sample map applies in full: its note column sets the pitch the sample sounds at regardless of the pattern note (the offset is carried into legato/portamento/arpeggio, which arrive in pattern-note space)

## volume envelope

each voice has the chip's amplitude envelope, sequenced here by stage chains: stages are (level, rate) pairs played in sequence from key-on, with an optional loop region and a separate release chain. level is a linear target byte (`0` is silence, `255` is full volume). rate is the raw rate byte: `0` holds the current volume, `255` (`0xFF`) snaps to the level, anything else ramps on the chip's exponential curve with a 99% time of about `44100 * 2^((32-b)/16)` frames (~1 s at `0x20`) - the editor captions show the stage times. pattern volume scales the stage targets linearly; a volume change mid-ramp reprograms the running stage at the fastest non-snap rate.

## pitch and filter envelopes

besides the amplitude envelope, each voice has three more hardware ramp chains, all run from key-on with the same (level, rate) stage shape (optional loop region; no release variant - a plain `OFF` still cuts the voice, and `===` only runs the amplitude release chain):

- **pitch**: a pitch offset relative to the played note. level `128` is the note itself and each level step is 1/64 octave (`255` = +2 octaves, `0` = -2 octaves), so this is the classic pitch-envelope (attack glide, drop, vibrato-by-loop) control. pattern pitch effects (slides, tone portamento, vibrato) still move the base note while the chain runs, and the offset rides on top. with the chain off (the default), pitch is static per note and effects write the pitch register directly.
- **filter cutoff (TVF-F)**: the state-variable filter's cutoff, an exponential level law (`255` = fully open, `0` = closed). the sweep starts from the instrument's initial cutoff level (fully open by default); with no chain, that level is the constant cutoff.
- **filter damping (TVF-Q)**: a linear damping byte (`72` = the default initial level, `0` = ringing resonance at the cutoff, `255` = heavily damped). with no chain, the initial level is the constant damping.
- **filter mode**: which output of the filter feeds the voice - low-pass (the default), band-pass, high-pass, or high-pass minus low-pass (both sides of the cutoff pass, with emphasis at the cutoff itself). selectable per instrument on the Filter tab; it applies from key-on and at once on instrument change, and the cutoff/damping envelopes sweep the same way in every mode.
- **filter structure**: optionally pairs this voice with the next channel's voice (even channels are owners, odd channels partners): cascaded filters with an optional between-filter booster gain, or ring modulation between the two signals in several tapping variants (raw inputs, after the owner's filter, both filtered, with/without the partner dry). the partner channel plays with its own instrument/sample/pitch/envelopes (including its filter mode, which it drives itself), and its volume envelope scales the pair's output.

every stage of every chain picks its ramp curve: **exponential** (the chip log ramp - fast start, slow settle), **linear** (constant speed; the chip captures the step at stage start), and on the amp chains also **trunk** (the chip's velocity-mode decay: accelerating fall to silence with the level ignored - the firmware's release shape). the rate byte's stage-time law is duration-matched across curves (a linear stage crosses its distance in about the time the exponential stage would take to reach 99%), and the editor captions plus the envelope graphs show the per-curve times. rate `FF` snaps, `00` holds (both ignore the curve). the TVF damping ramp has no linear mode in hardware (no step register), so it is exponential-only.

## note-off

a plain `OFF` cuts the voice immediately. `===` runs the instrument's release chain if **Fade out on note release (`===`)** is enabled in the instrument.

## pattern effects

the standard tracker pitch and volume effects apply: pitch slides (`01`/`02`), tone portamento (`03`), vibrato (`04`/`05`), arpeggio (`00`, via legato pitch changes that do not retrigger the voice), fine pitch (`E5`) and the shortcut slides (`E1`/`E2`); slides step the base frequency per tick and stop on the target note. with a pitch envelope chain enabled they move the base note under the chain offset (see the pitch envelope section). the song's **Tuning (A-4)** setting shifts all sample playback pitch accordingly (the pitch reference is C-4 at A4 = 440 Hz).

`1Bxx` / `1Cxx` slide the TVF cutoff level up/down by `xx` units per tick (`xx = 00` stops; note-scoped - key-on resets it, so arm it after the note row, like the GP's slides). the first step that actually moves stops the TVF-F chain for the rest of the note. the generic macro effects (`F5xx` disable, `F6xx` enable, `F7xx` restart a macro) and the sample-position effect (`9xxx`) apply as usual.

## amp modulator and wave gain

each voice has a second amplitude envelope - the **amp modulator** - on its own hardware ramp (the slow counter, like pitch/TVF). it is combined with the volume envelope per frame: as a **product** by default (level `255` is unity, `0` is silence: classic tremolo territory when the chain loops), or as a **sum** when a stage's curve is set to Sum (the hardware curve bit of the modulator ramp register; the ramp itself stays exponential). with no chain enabled the modulator is parked at the constant unity value, exactly the pre-feature behavior. the chain runs from key-on; instrument changes mid-note leave it running (the new chain applies from the next note).

the **wave gain** is a coarse per-voice gain of the raw sample (the `playbackStateConfig` gain field, `x1`/`x2`/`x4`/`x8`) applied before the TVA and the filter. it comes from the instrument, applies at key-on and at once on instrument change, and defaults to `x1`.

## effects DSP

the chip carries a full programmable effects DSP: a microcoded processor with 288 program slots (256 run per sample frame), a 16-bit coefficient word per slot, three 64-cell IRAM banks and 64K words of ERAM delay memory. the firmware loads its reverb/chorus/delay programs into it; the program data itself is not part of the emulated core, so this platform assembles its own small programs and loads them through the host registers (see `loadDspProgram` in `src/engine/platform/xp.cpp`).

how a program sees the sound: every voice mixes through four sends into IRAM cells. sends A/B land in cells 0/1 (the dry stereo sum); sends C/D land in cells 2/3 (the wet inputs). the DSP reads the previous frame's cells, processes them (the 1-frame ping-pong is the hardware's own), writes the results back to cells 0/1 and emits them - which is why this platform's output comes from the DSP's serial bus A even for the dry signal.

controls (all pattern effects; the program reloads on change and the delay memory restarts silent, so expect a click on the switch row):

- `30xx`: effect type. `00` = bypass (the dry passthrough the platform shipped with), `01` = stereo echo, `02`..`FF` = custom programs 1-254 from the XP DSP editor (below; an empty or failing slot falls back to bypass).
- `31xx`: echo time, `00`-`FF` mapping to roughly 1.5 ms to 741 ms (64 + xx*128 frames at 44.1 kHz).
- `32xx`: echo feedback, `00`-`FF` mapping to 0..0.98 of the delayed signal fed back into the ring.
- `33xx`: echo wet mix, `00`-`FF` (the delayed signal's level in the output; the dry path is always present).
- `11xx` / `12xx`: per-channel send C / send D level (`00`-`FF`). the instrument's Send C/D (Volume tab) provide the defaults (applied on instrument change and at the first note); pattern sends then persist across notes until the next instrument change, like the GP's sends.

the echo itself is one ERAM ring per side: each frame reads the sample written `delay` frames ago, writes `wet input + feedback*delayed` back, and outputs `dry + mix*delayed`. measured in the test harness: a burst repeats at the programmed time, the second repeat sits at ~feedback times the first, and zero sends keep the wet path silent.

### custom programs: the XP DSP editor

Window menu -> XP DSP opens an editor for your own programs, numbered 1-254 (the sources are stored in the song; **Load echo example** fills in the stereo echo above as a starting point). **Apply** assembles it and shows errors, warnings and the loaded slot count; a program runs when the song selects it with `30xx` = program number + 1. Programs assemble on first use, so a saved program is ready before the first note that selects it.

the syntax (see `src/engine/xpdspasm.cpp`; the assembler is a pure text-to-arrays component with unit tests in `test/xp/xpdspasm_test.cpp`):

- sections `#COEF`, `#ADRS`, `#PROG`, `#END`; comments start with `'` (or `;`).
- `#COEF` entries map names to multiply coefficients: a fraction (`0.49`), a percent (`%50`), a raw value (`&H1000` = 4096/8192), or an earlier name. `ZERO` is reserved.
- `#ADRS` entries map names to ERAM offsets: numbers, `&H..`, `msNNN` (milliseconds at 44.1 kHz), or sums of earlier names (`ringL + delay`, `&H8000`).
- `#PROG` statements, one per line:
  - `load <cell>` / `store <cell>` / `storeeram <cell>`: latch a memory cell into the IRAM register, store the accumulator, or store the ERAM read latch. cells: `dryL`/`dryR`/`wetL`/`wetR` (= p0..p3), `p0`-`p63` (processing), `m0`-`m63` (mixer), `t0`-`t63` (IRAM3 params), or a raw memaddr number.
  - `mul <src>, <coef>`: issue a multiply; src is `fb` (feedback latch), `acc`, `iram`, `eram`, `sera`/`serb` (serial nodes). the result is readable from the next slot on.
  - `acc = <expr>`: the accumulator operation. forms: `acc`, `iram`, `mul`, `-acc`, `acc + iram`, `acc + mul`, `iram - acc`, `mul - acc`, `iram + mul`, `min(acc, iram)`, `max(acc, iram)`, `acc + mul>>13`, `mul>>13`, and the immediate forms `acc + N`, `iram + N`, `mul + N`, `-acc + N`, `acc & N`, `acc | N`, `acc ^ N`, `min(acc, N)`, `max(acc, N)` (N encodes as a 15-bit immediate, optionally shifted left 13).
  - `eram.read <offset>` / `eram.write <offset>`: the two-word ERAM access (a write stores the current accumulator); `eram.readidx` reads at the indexed offset (accumulator >> 12).
  - `emit`: output the next processing cell on bus A (L, then R, ...).
  - `nop`.

the assembler schedules for the hardware's latencies: a multiply result lands one slot after its `mul`, an IRAM load and an ERAM read land one slot after their access (indexed reads: two). Where a statement would read a latch too early it inserts alignment NOPs (with a warning in the editor). Two things are errors instead of silent corruption: reading `mul` with no live multiply, and a multiply-result being overwritten before use (the `acc =` forms `1`-`12` issue their own multiply with a zero coefficient, so consume the latch first - or use an immediate/logic form, which leave the multiplier alone). Programs are truncated at the 256-slot per-frame budget (with a warning).

notes: coefficients use the encoding `value = mantissa * 2^shift / 8192` (shift 0,1,2,4), so `1.0` is exact and arbitrary fractions are rounded. loading a program (Apply, or a `30xx` change) zeroes the ERAM delay memory, like the built-in programs.

## in the hardware, not yet exposed

the emulated core is a faithful model of the chip, and much of it is not wired up in this platform yet (the volume/pitch/filter envelope chains above drive all three hardware ramp curves - exponential, linear and the amp trunk velocity mode):

- the chip's **effects DSP** beyond bypass/echo/custom programs: ready-made reverb/chorus examples, the serial buses B/C/D taps, and the IRAM3 parameter ramps (`30xx`-`33xx` cover bypass/echo/the 254 custom programs)

those exist in the core and are planned as later steps for this platform; the tracked survey of the core's registers and programming model lives in `test/xp/README.md` in the source tree.
