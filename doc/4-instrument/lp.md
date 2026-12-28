# Roland LP instrument editor

the Roland LP instrument editor has three tabs: Sample, Roland LP and Macros.

each LP channel is a single voice of the chip (32 channels, 32 voices). the chip is a pure sample player: every voice plays a sample from the program ROM through its own volume envelope.

## Roland LP

this tab holds the per-voice volume envelope settings.

### Volume

the volume envelope stages. each stage is a target level (`0` to `255`) and a raw chip rate byte (`00` to `FF`), played in sequence from key-on, with an optional loop region.

- the level is the raw envelope target byte on the chip's exponential curve: below `48` is silence, `255` is full volume.
- the rate is the raw chip rate: `00` holds the current volume forever, `FF` snaps to the level on the next sample, anything else ramps at the chip's measured increment (the caption next to the rate shows the exact stage time at the `32 kHz` chip rate).
- the tracker volume (pattern volume column and the Volume macro) scales the stage targets linearly and can change while the note sounds.

### Release

- **Fade out on note release (`===`)**: runs the release chain when the note is released with `===`. a plain `OFF` cuts the voice dead immediately, whether this is on or not (the same rule as the GP/LA32 chips).

## Sample

the voice always plays the assigned DPCM-encoded sample here (the LP is a pure sample player like the GP, so there is no "use sample" toggle on this tab): pitch comes from the sample's center rate (`261.63 Hz` at note `C-4`), scaled by the note ratio (the sample map's note column applies, as on the other sample platforms). the ROM is a `1 MiB` bank shared by all voices; a sample that does not fit is reported as not loaded and the voice stays silent. loops use the chip's anchor/wrap encoding, so loop start and end can be anywhere; backward/ping-pong loop modes play as forward loops (the sample editor warns). one-shot samples decay to silence at the end.

for the shared sample settings, see [the Sample instrument editor](sample.md).

## Macros

- **Volume**: volume sequence (`0` to `255`, multiplicative).
- **Arpeggio**: pitch sequence.
- **Pitch**: fine pitch.
- **Envelope rate**: envelope rate override (`0` to `255`); while this macro is present it replaces the rate of every stage, including the release chain, manual `2Fxx` ramps and volume rescales.
- **Envelope level**: direct envelope level (`0` to `255`); while this macro is present the volume chain is bypassed and this value is the envelope target (the release chain on `===` still takes over).

hover a macro's name in the list for what it does and when it acts.
