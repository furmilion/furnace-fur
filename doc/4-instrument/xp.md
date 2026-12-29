# Roland XP instrument editor

the Roland XP instrument editor has three tabs: Sample, Roland XP and Macros.

each XP channel is a single voice of the chip (64 channels, 64 voices). the chip is a pure sample player here: every voice plays a sample from the wave ROM through its own volume envelope (the chip's TVF filter and effects controls are not exposed yet).

## Roland XP

this tab holds the per-voice volume envelope settings.

### Volume

the volume envelope stages. each stage is a target level (`0` to `255`) and a raw chip rate byte (`00` to `FF`), played in sequence from key-on, with an optional loop region.

- the level is a linear target byte: `0` is silence, `255` is full volume.
- the rate is the raw chip rate: `00` holds the current volume forever, `FF` snaps to the level on the next sample, anything else ramps on the chip's exponential curve (99% time ~ `44100 * 2^((32-b)/16)` frames at the `44.1 kHz` chip rate, ~1 s at `0x20`; the caption next to the rate shows the stage time).
- the tracker volume (pattern volume column and the Volume macro) scales the stage targets linearly and can change while the note sounds.

### Release

- **Fade out on note release (`===`)**: runs the release chain when the note is released with `===`. a plain `OFF` cuts the voice dead immediately, whether this is on or not (the same rule as the GP/LA32/LP chips).

## Sample

the voice always plays the assigned sample here (LDPCM-encoded by default, or native FCE-DPCM for samples stored at depth 17) (the XP is a pure sample player like the GP and LP, so there is no "use sample" toggle on this tab): pitch comes from the sample's center rate (the sample plays at its center rate at note `C-4`), scaled by the note ratio (the sample map's note column applies, as on the other sample platforms). the ROM is a `128 MiB` wave ROM (8 chip-selects of 16 MiB) shared by all voices; a sample must fit in one 1 MiB bank window or it is reported as not loaded and the voice stays silent. forward loops can start and end anywhere (wrap bytes keep repeats seamless); backward/ping-pong loop modes play through the chip's hardware reverse/alternate traversal (stored mirrored / bounce-exact, like GP and LP). one-shot samples decay to silence at the end.

for the shared sample settings, see [the Sample instrument editor](sample.md).

## Macros

- **Volume**: volume sequence (`0` to `255`, multiplicative).
- **Arpeggio**: pitch sequence.
- **Pitch**: fine pitch.

hover a macro's name in the list for what it does and when it acts.
