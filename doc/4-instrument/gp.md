# Roland GP instrument editor

the Roland GP instrument editor has three tabs: Roland GP, Sample and Macros.

## Roland GP

this tab holds the per-voice TV envelope settings of the Toshiba TC24SC201AF.

### Volume

- **Initial**: the level the volume envelope starts from (`0` to `255`; `255` is full volume).
- **Use envelope**: when off the volume envelope chain is not run at all - the volume simply holds the **Initial** level, and the **Volume Ramp Speed** and **Volume Ramp Target** macros drive the ramp instead.
- **Envelope stages**: the level/rate pairs the volume envelope walks through. each stage is a target level (`0` to `255`) and a raw chip rate byte (`00` to `FF`).
  - rate `BA` is instant, `FF` is the slowest, `00` freezes the ramp.
- **Fade out on note-off**: runs the release chain when the note is released with `===`. a plain `OFF` cuts the channel immediately, whether this is on or not.

### Filter

- **Initial**: the cutoff level the filter envelope starts from (`0` to `255`). the caption next to the slider shows the approximate cutoff frequency in Hz.
- **Use envelope**: when off the filter envelope chain is not run at all - the cutoff simply holds the **Initial** level, and the **Cutoff** and **Resonance** macros drive the filter instead.
- **Envelope stages**: the level/rate pairs the filter envelope walks through, in the same form as the volume envelope.
- **Damping**: TVF damping feedback (`1/Q`), raw `0` to `127`.
  - `0`: no damping - the filter self-oscillates at the cutoff frequency.
  - `32`: Q 4 (strong resonance), `64`: Q 2, `127`: Q 1 (heavy damping).
- **Highpass tap**: off = lowpass output, on = highpass output.

## Sample

for sample settings, see [the Sample instrument editor](sample.md).

GP plays its samples from the wave ROM and has no wavetable mode.

## Macros

- **Volume**: volume sequence.
- **Arpeggio**: pitch sequence.
- **Panning (left)** and **Panning (right)**: output level per ear (`0` to `255`).
- **Pitch**: fine pitch.
- **Phase Reset**: trigger restart of sample.
- **Send A (reverb)**: reverb send level, `0` to `255` (unity `128`). bus A of the DSP effects unit. the `11xx` pattern effect does the same.
- **Send B (chorus)**: chorus send level, `0` to `255` (unity `128`). bus B of the DSP effects unit. the `12xx` pattern effect does the same.
- **Cutoff**: TVF cutoff. the value is the filter's coefficient index, `0` to `8192`, which reaches 8193 distinct cutoff frequencies, from `0 Hz` to about `5517 Hz`. acts only while the filter's **Use envelope** is off. hover a step to see the frequency it sets.
  - macros saved by older versions used a `0` to `255` level byte instead. those are converted automatically when the module is loaded (see below), so there is no scale setting to worry about.
- **Resonance**: TVF damping, raw `0` to `127` - lower is **more** resonance. `0` self-oscillates, `127` is heavy damping. this is the whole range of the chip's damping field. acts only while the filter's **Use envelope** is off. the `14xx` pattern effect does the same.
- **Volume Ramp Speed**: speed byte of the volume envelope ramp, `0` to `255`. `BA` = instant, `FF` = slowest, `00` = frozen. write it before **Volume Ramp Target** in the same row - the speed arms the ramp and the target then sweeps to it. acts only while the volume's **Use envelope** is off. the `17xx` pattern effect does the same.
- **Volume Ramp Target**: target level of the volume envelope ramp, `0` to `255`. with a speed set it sweeps there, without one it jumps. acts only while the volume's **Use envelope** is off. the `18xx` pattern effect does the same.

hover a macro's name in the list for what it does and when it acts.

### why Cutoff goes to 8192, and what happens to old modules

the filter block of this chip does not take a frequency. its 15-bit cutoff level register decodes into a coarse part and a fine part, and the filter's coefficient is `f = (64*coarse + fine)/8192`. the register can express 8256 different cutoffs, but the chip clamps the level register at `target<<7`, and the target field is 8 bits, so **8193 distinct cutoffs (`n` = `0` to `8192`, `0 Hz` to about `5517 Hz`) is the real maximum**. writing the coefficient index directly needs the envelope rate byte set to `00` (hold), which is why the macro can only be used while the filter envelope is switched off.

the original `0` to `255` Cutoff macro wrote `level<<7` into that register, which throws the fine part away and lands on only 129 distinct frequencies. values in that old form are converted automatically on load: a level `L` becomes the index `((L+1)>>1)*64`, which has exactly the same filter coefficient, hence the same cutoff frequency. adjacent old pairs (`1`/`2`, `3`/`4`, ...) already shared one frequency and become the same value; even levels keep the identical register word, odd levels take their even neighbour's (the same coefficient, written the other way round). after loading, the instrument is a full-range instrument like any new one - saving the module writes the converted values.
