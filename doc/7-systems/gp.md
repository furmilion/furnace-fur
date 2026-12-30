# Roland GP

the Toshiba TC24SC201AF tone generator at the heart of the Roland SC-55 family.

this chip features:

- 28 channels of DPCM sample playback
- a per-voice TV filter with its own envelope: cutoff, damping (resonance), lowpass/highpass tap, and a rampable cutoff and volume
- a shared DSP effects unit with a reverb and a chorus section
- 8-bit and 16-bit PCM samples, and a DPCM sample format of its own

the sample playback clock is `24000000/725` = `33103.448 Hz`, which is also the clock the filter runs at.

## effects

- `11xx`: **set reverb send level.** `xx` may be a value between `00` and `FF`.
- `12xx`: **set chorus send level.** `xx` may be a value between `00` and `FF`.
- `13xx`: **set filter cutoff level.** `xx` may be a value between `00` and `FF`.
  - this is the same 0-255 level byte the instrument's filter envelope uses, so it reaches 129 distinct cutoff frequencies.
  - it overrides the instrument's filter for the rest of the note.
- `14xx`: **set filter damping and type.**
  - `xx` bits 6:0 are the raw damping, `0` to `7F`. `0` self-oscillates at the cutoff frequency, `7F` is heavy damping.
  - bit 7 is the output tap: `0` = lowpass, `1` = highpass.
- `15xx`: **set filter ramp speed.** `xx` is a raw chip rate byte.
  - `BA` is instant, `FF` is the slowest, `00` freezes the ramp.
- `16xx`: **set filter ramp target.** `xx` may be a value between `00` and `FF`.
  - while a ramp is running this retargets it; when idle it sets the cutoff directly.
- `1Bxx`/`1Cxx`: **filter cutoff slide up/down.** moves the cutoff level by `xx` per tick (like the C64 slides); `xx=00` stops the slide. the first step that actually moves stops the instrument's cutoff envelope for the rest of the note, and the slide lasts until the next note.
- `17xx`: **set volume ramp speed.** `xx` is a raw chip rate byte, same values as `15xx`.
- `18xx`: **set volume ramp target.** `xx` may be a value between `00` and `FF`. same rules as `16xx`.
- `19xx`: **select DSP effect register byte.** `xx` is the byte index in the effects program:
  - `00`-`17`: fxa, `18`-`2F`: fxb, `30`-`47`: dac, `48`-`5F`: lfo, `60`-`68`: chorus line.
  - even index = low byte of the word, odd = high byte.
  - the latch is chip-wide: the effects section is shared by all 28 voices, so the channel the effect is written on does not matter.
- `1Axx`: **write value to the selected DSP effect register byte.** `xx` is the value.
  - it takes effect on the chip's next iteration and lasts until the song restarts or loops.

## note-off

a plain `OFF` cuts the channel immediately. `===` runs the instrument's release chain if **Fade out on note-off** is enabled in the instrument.

## info

this chip uses the [Roland GP](../4-instrument/gp.md) instrument editor, and the [Generic Sample](../4-instrument/sample.md) instrument type works on it too.

maximum sample length is 1015792 (one 1MiB wave-ROM bank).

loop modes: forward, backward and ping-pong are all supported.

## chip config

the following options are available in the Chip Manager window:

- **Model**:
  - **SC-55mkII**: 24 MHz clock.
  - **SC-55mkI (saturating filter)**: 20 MHz clock and the first-generation saturating filter.
- **Effects (reverb/chorus)**:
  - **Reverb type**: `Custom (registers below)`, Room 1, Room 2, Room 3, Hall 1, Hall 2, Plate, Delay, Panning Delay. these are the GS reverb macros captured from the real SC-55.
  - **Chorus type**: `Custom (registers below)`, Chorus 1, Chorus 2, Chorus 3, Chorus 4, Feedback Chorus, Flanger, Short Delay, SD Feedback.
  - **Register editor**: the exact words the chip gets (fxa, fxb, dac, lfo and the chorus line), each field broken out by name. editing any word switches the section to manual.
  - there is no "off" preset in the GS macro list - turn the effect down with the register gains instead.
