# Roland XP

the Roland XP PCM sound engine of the SC-88 series and the JV-1080/JV-2080. the chip shares the 384x12-bit interpolation ROM of the GP/LP engines; its per-voice TVF filter and effects DSP exist in the emulated core but are not exposed by this platform yet (the filter is parked wide open and the DSP runs a fixed passthrough).

this chip features:

- 64 voices of LDPCM sample playback at a `44100 Hz` rate - one Furnace channel per voice; the output is stereo (each voice sends to both mixer buses)
- samples are LDPCM-encoded into a `1 MiB` wave ROM at song load (packed sequentially; a sample can also be stored directly in this format - the `LDPCM` depth in the sample editor, 1 byte per sample); a sample that does not fit is not loaded and its voice is silent. forward loops can start and end anywhere: wrap bytes after the loop region keep the chip's free-running 18-bit DPCM accumulator seamless across repeats. backward/ping-pong loops play as forward loops (the editor warns about both). one-shot samples decay to silence at the end instead of hanging on a DC level
- the pitch law: the chip pitch register is inverted from the note frequency (cells per frame = register increment / 65536). the sample plays at its center rate at note C-4 (108), scaled by the note ratio. the sample map applies in full: its note column sets the pitch the sample sounds at regardless of the pattern note (the offset is carried into legato/portamento/arpeggio, which arrive in pattern-note space)

## volume envelope

each voice has the chip's amplitude envelope, sequenced here by stage chains: stages are (level, rate) pairs played in sequence from key-on, with an optional loop region and a separate release chain. level is a linear target byte (`0` is silence, `255` is full volume). rate is the raw rate byte: `0` holds the current volume, `255` (`0xFF`) snaps to the level, anything else ramps on the chip's exponential curve with a 99% time of about `44100 * 2^((32-b)/16)` frames (~1 s at `0x20`) - the editor captions show the stage times. pattern volume scales the stage targets linearly; a volume change mid-ramp reprograms the running stage at the fastest non-snap rate.

## note-off

a plain `OFF` cuts the voice immediately. `===` runs the instrument's release chain if **Fade out on note release (`===`)** is enabled in the instrument.

## pattern effects

the standard tracker pitch and volume effects apply: pitch slides (`01`/`02`), tone portamento (`03`), vibrato (`04`/`05`), arpeggio (`00`, via legato pitch changes that do not retrigger the voice), fine pitch (`E5`) and the shortcut slides (`E1`/`E2`); slides step the base frequency per tick and stop on the target note.
