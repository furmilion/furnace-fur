# Roland LP instrument editor

the Roland LP instrument editor has three tabs: Sample, Roland LP and Macros.

each LP channel is a single voice of the chip (32 channels, 32 voices). the chip is a pure sample player: every voice plays a sample from the program ROM through its own volume envelope.

## Roland LP

this tab holds the per-voice volume envelope settings.

### Volume

the volume envelope stages. each stage is a target level (`0` to `255`) and a chip rate (stored as the raw rate byte, edited with the speed slider below), played in sequence from key-on, with an optional loop region. the graph at the top of the page simulates the chain in the chip's 26-bit volume domain, normalized to full scale.

- the level is the raw envelope target byte on the chip's exponential curve: below `48` is silence, `255` is full volume.
- the speed slider (`0` to `159`) covers the chip's distinct rate behaviors in speed order, because the raw rate byte is not monotonic: `0` holds the current volume forever, `1` to `31` are the unique ultra-slow rates (`0xFE`..`0xE0`), `32` to `158` are the normal range (`0x01`..`0x7F`), and `159` snaps to the level on the next sample. (Raw rates `0x80`..`0xDF` duplicate lower-half speeds exactly, so the slider skips them; the caption next to the slider shows the exact stage time at the `32 kHz` chip rate.)
- the tracker volume (pattern volume column and the Volume macro) scales the stage targets linearly and can change while the note sounds.

### Release

- **Fade out on note release (`===`)**: runs the release chain when the note is released with `===`. a plain `OFF` cuts the voice dead immediately, whether this is on or not (the same rule as the GP/LA32 chips).

## Sample

the voice always plays the assigned DPCM-encoded sample here (the LP is a pure sample player like the GP, so there is no "use sample" toggle on this tab): pitch comes from the sample's center rate (`261.63 Hz` at note `C-4`), scaled by the note ratio (the sample map's note column applies, as on the other sample platforms). the ROM is the chip's full `4 MiB` (16 banks of `256 KiB`) shared by all voices; a sample must fit in a single bank or it is reported as not loaded and the voice stays silent. loops use the chip's anchor/wrap encoding, so loop start and end can be anywhere; backward and ping-pong loop modes are supported via the chip's hardware reverse/alternate traversal (see the LP system doc). one-shot samples decay to silence at the end.

for the shared sample settings, see [the Sample instrument editor](sample.md).

## Macros

- **Volume**: volume sequence (`0` to `255`, multiplicative).
- **Arpeggio**: pitch sequence.
- **Pitch**: fine pitch.
- **Envelope rate**: envelope rate override (`0` to `255`); while this macro is present it replaces the rate of every stage, including the release chain, manual `2Fxx` ramps and volume rescales.
- **Envelope level**: direct envelope level (`0` to `255`); while this macro is present the volume chain is bypassed and this value is the envelope target (the release chain on `===` still takes over).

hover a macro's name in the list for what it does and when it acts.
