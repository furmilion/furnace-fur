# Roland XP

the Roland XP PCM sound engine of the SC-88 series and the JV-1080/JV-2080. the chip shares the 384x12-bit interpolation ROM of the GP/LP engines; its per-voice TVF filter is driven by envelope chains here (parked wide open by default; the filter mode is selectable per instrument), while the effects DSP still runs a fixed passthrough.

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

the standard tracker pitch and volume effects apply: pitch slides (`01`/`02`), tone portamento (`03`), vibrato (`04`/`05`), arpeggio (`00`, via legato pitch changes that do not retrigger the voice), fine pitch (`E5`) and the shortcut slides (`E1`/`E2`); slides step the base frequency per tick and stop on the target note. with a pitch envelope chain enabled they move the base note under the chain offset (see the pitch envelope section).

## amp modulator and wave gain

each voice has a second amplitude envelope - the **amp modulator** - on its own hardware ramp (the slow counter, like pitch/TVF). it is combined with the volume envelope per frame: as a **product** by default (level `255` is unity, `0` is silence: classic tremolo territory when the chain loops), or as a **sum** when a stage's curve is set to Sum (the hardware curve bit of the modulator ramp register; the ramp itself stays exponential). with no chain enabled the modulator is parked at the constant unity value, exactly the pre-feature behavior. the chain runs from key-on; instrument changes mid-note leave it running (the new chain applies from the next note).

the **wave gain** is a coarse per-voice gain of the raw sample (the `playbackStateConfig` gain field, `x1`/`x2`/`x4`/`x8`) applied before the TVA and the filter. it comes from the instrument, applies at key-on and at once on instrument change, and defaults to `x1`.

## in the hardware, not yet exposed

the emulated core is a faithful model of the chip, and much of it is not wired up in this platform yet (the volume/pitch/filter envelope chains above drive all three hardware ramp curves - exponential, linear and the amp trunk velocity mode):

- the chip's **effects DSP** with its reverb/chorus/delay programs and the extra mixer sends that feed them. here the DSP runs a fixed passthrough, so there are no built-in effects yet

that exists in the core and is planned as a later step for this platform; the tracked survey of the core's registers and programming model lives in `test/xp/README.md` in the source tree.
