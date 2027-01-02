# Roland PCM/LA chips

## What is it?

Roland is a well-known japanese sound hardware manufacturer.
They made a wide variety of sound hardware, including the legendary
Sound Canvas series of GM/GS MIDI tone generators, MT-32 LA tone generator,
and JV- and XV-series of synthesizers, like JV-2080 and XV-5080.

This document will contain some basic info about the tone
generator chips and ICs used in these metal boxes.

## Chips

### Fujitsu MB87136A // LA32

Ooooh, this baby can do some *thiick* sound just with its saws and squares.
Present in LA synthesizers, like MT-32, D-50 and D-550.
D-70, despite the name ("Super LA"), is NOT an LA synth.

Features:
- 1 megabyte of addressable memory, with proprietary 16-bit log format.
- 32 voices
- 3 wave shapes: pulse, sawtooth, sample.
- Resonant pseudo low-pass filter for pulse and sawtooth
- 8 pan levels with no center. pain lmao
- Every 4 voices polarity inverts
- Even-numbered voices can ring modulate with a previous one
- 2 hardware ramps, one for filter cutoff and one for amplitude
- Sample can be 2048 samples long at minimum and must be a power of two
- Sample position in ROM must be divisible by its size

### Fujitsu MB87419 + MB87420 // LP

What D-70 uses. This is the most boring chip out there.
Uses proprietary LDPCM codec.

Features:
- 32 voices
- Singular ramp for volume
- Mono
- 4 megabytes of space addressable

D-70 has is paired with a TVF chip for filters, chip itself, unfortunately, has none.
This is it. 

### TC24SC201AF-002 / GP and TC6116AF / GP4

Generic 28-voice DPCM sampler chip with onboard DSP and filtering unit.
Powers early GS modules, like SC-55, SC-55mk2 and SC-55st, to name a few.
Also present in JV-880 synthesizer unit.

Features:
- 28 sample voices
- 16 megabytes of addressable space for samples
- Only supports proprietary FCE-DPCM codec
- Includes an on-chip DSP for reverb and chorus processing
- On-chip resonant high-pass/low-pass filter
- 3 hardware ramps per channel: 2 for volume, 1 for filter cutoff
- Custom 4-point interpolation
- Reverse playback and ping-pong looping support

The codec used in this and many more of Roland chips can comfortably compress samples with up to ~24 bits of dynamic range,
however any synths that use it generally only wander around 16 bits.

### XP

No less generic but way more advanced and 64-voice DPCM sampler chip.
This absolute chonky boi packs in a built-in *programmable* DSP for
more than just chorus and reverb, and a slightly different filtering unit.

Features:
- 64 sample voices
- ***One hundred twenty eight*** megabytes of addressable space. Still in banks of 1 megabyte.
- Supports both FCE- and LDPCM
- On-chip programmable DSP
- On-chip resonant low-pass/band-pass/high-pass/band-stop filter with ring crossmodulation and amplifiers
- 5 hardware ramps per voice: 2 for volume, 1 for filter cutoff, 1 for filter resonance and 1 for pitch (with +-2 octave range)
- Same interpolation as in GP
- Reverse and ping-pong looping support

### GP

TODO
