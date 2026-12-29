# Roland XP

the Roland XP PCM sound engine of the SC-88 series and the JV-1080/JV-2080. the chip shares the 384x12-bit interpolation ROM of the GP/LP engines; its per-voice TVF filter and effects DSP exist in the emulated core but are not exposed by this platform yet (the filter is parked wide open and the DSP runs a fixed passthrough).

this chip features:

- 64 voices of LDPCM sample playback at a `44100 Hz` rate - one Furnace channel per voice; the output is stereo (each voice sends to both mixer buses)
- samples are packed into a `128 MiB` wave ROM at song load (8 chip-selects of 16 MiB, each with sixteen 1 MiB banks - the chip's full address space, four times the SC-8850's 32 MiB): LDPCM-encoded by default (packed sequentially, a sample must fit in one bank window; a sample can also be stored directly in this format - the `LDPCM` depth in the sample editor, 1 byte per sample), or in the chip's native **FCE-DPCM** format when the sample is stored as FCE-DPCM (depth 17 in the sample editor: signed mantissa bytes plus exponent nibbles - like the GP, the first 32 KiB of every bank is reserved for the delta-scalar table the exponent fetch reads at blockAddr>>5, and streams live after it on a 16-byte grid; oversize FCE samples fall back to LDPCM with a log warning); a sample that does not fit its bank or the ROM is not loaded (its voice is silent) and the packer logs it. forward loops can start and end anywhere: wrap bytes after the loop region keep the chip's free-running 18-bit DPCM accumulator seamless across repeats. backward and ping-pong loops use the hardware reverse/alternate traversal bits (the core integrates the stored deltas in fetch order, like GP/LP, so backward samples are stored mirrored and ping-pong cycles are made to sum to exactly zero). one-shot samples decay to silence at the end instead of hanging on a DC level
- the pitch law: the chip pitch register is inverted from the note frequency (cells per frame = register increment / 65536). the sample plays at its center rate at note C-4 (108), scaled by the note ratio. the sample map applies in full: its note column sets the pitch the sample sounds at regardless of the pattern note (the offset is carried into legato/portamento/arpeggio, which arrive in pattern-note space)

## volume envelope

each voice has the chip's amplitude envelope, sequenced here by stage chains: stages are (level, rate) pairs played in sequence from key-on, with an optional loop region and a separate release chain. level is a linear target byte (`0` is silence, `255` is full volume). rate is the raw rate byte: `0` holds the current volume, `255` (`0xFF`) snaps to the level, anything else ramps on the chip's exponential curve with a 99% time of about `44100 * 2^((32-b)/16)` frames (~1 s at `0x20`) - the editor captions show the stage times. pattern volume scales the stage targets linearly; a volume change mid-ramp reprograms the running stage at the fastest non-snap rate.

## note-off

a plain `OFF` cuts the voice immediately. `===` runs the instrument's release chain if **Fade out on note release (`===`)** is enabled in the instrument.

## pattern effects

the standard tracker pitch and volume effects apply: pitch slides (`01`/`02`), tone portamento (`03`), vibrato (`04`/`05`), arpeggio (`00`, via legato pitch changes that do not retrigger the voice), fine pitch (`E5`) and the shortcut slides (`E1`/`E2`); slides step the base frequency per tick and stop on the target note.

## in the hardware, not yet exposed

the emulated core is a faithful model of the chip, and much of it is not wired up in this platform yet (the volume envelope above is the only hardware envelope in use):

- the per-voice **TVF filter**: cutoff and resonance each have their own hardware envelope ramp (exponential or linear), four modes (low-pass, band-pass, high-pass, high-pass minus low-pass), and paired-voice structures that cascade two voices' filters (with a booster gain and a ring modulator variant) for stereo patches. here the filter is parked wide open
- the **amp modulator**: a second amplitude envelope per voice, multiplied with the volume envelope (tremolo-style chains). here it is held constant
- **hardware pitch ramps** (linear curve) for portamento instead of the software slides. here pitch is static per note and slides are done by the tracker layer
- the chip's **effects DSP** with its reverb/chorus/delay programs and the extra mixer sends that feed them. here the DSP runs a fixed passthrough, so there are no built-in effects yet
- the per-voice coarse **wave gain** steps

all of these exist in the core and are planned as later steps for this platform; the tracked survey of the core's registers and programming model lives in `test/xp/README.md` in the source tree.
