# Roland LP

the Roland LP PCM sound engine (Fujitsu MB87419 + MB87420) of the U-110/U-220, CM-32P/CM-64, R-8M and D-70. the MB87420 holds a 384x12-bit interpolation ROM shared with the GP/XP engines. the chip's chorus/tremolo voices are not modelled.

this chip features:

- 32 voices of DPCM sample playback at a `32000 Hz` rate - one Furnace channel per voice; the output is mono (the chip has no per-voice pan)
- samples are DPCM-encoded into a `1 MiB` program ROM (4 banks of `256 KiB`) at song load; a sample that does not fit is not loaded and its voice is silent. full loop support: loop start and end can be anywhere (the byte at the loop start is the predictor anchor - repeats start at the following byte). backward/ping-pong loops play as forward loops (the editor warns about both). one-shot samples decay to silence at the end instead of hanging on a DC level
- the pitch law: the step word is bytes-per-sample in 14-bit fraction (`0x4000` = the sample's center rate). the sample plays at its center rate at note C-4 (108), scaled by the note ratio. the sample map applies in full: its note column sets the pitch the sample sounds at regardless of the pattern note (the offset is carried into legato/portamento/arpeggio, which arrive in pattern-note space)

## volume envelope

each voice has the chip's single volume envelope, sequenced here by stage chains: stages are (level, rate) pairs played in sequence from key-on, with an optional loop region and a separate release chain. level is the raw envelope target byte on the chip's exponential curve (below 48 is silence, 255 is full volume). rate is the raw rate byte: `0` holds the current volume, `255` (`0xFF`) snaps to the level, anything else ramps at the chip's measured increment - the editor captions show the exact stage times. pattern volume scales the stage targets linearly.

## note-off

a plain `OFF` cuts the voice immediately. `===` runs the instrument's release chain if **Fade out on note release (`===`)** is enabled in the instrument.

## pattern effects

the standard tracker pitch and volume effects apply: pitch slides (`01`/`02`), tone portamento (`03`), vibrato (`04`/`05`), arpeggio (`00`, via legato pitch changes that do not retrigger the voice), fine pitch (`E5`) and the shortcut slides (`E1`/`E2`); slides step the base frequency per tick and stop on the target note. per-voice hardware effects are not exposed yet.
