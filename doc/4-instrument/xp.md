# Roland XP instrument editor

the Roland XP instrument editor has three tabs: Sample, Roland XP and Macros.

each XP channel is a single voice of the chip (64 channels, 64 voices). the chip is a pure sample player here: every voice plays a sample from the wave ROM through its own volume envelope and TVF filter, both driven by hardware ramp chains (the effects DSP controls are not exposed yet).

## Roland XP

this tab holds the per-voice envelope settings: the volume chain (plus its release chain), the optional amp modulator, pitch, filter cutoff and filter damping chains. all chains are stage lists of (level, rate, curve) triples played in sequence from key-on, with an optional loop region, and each page shows a simulated graph of the chain (like the GP editor's). the rate byte works the same everywhere (`00` holds, `FF` snaps, anything else ramps - the caption next to the rate shows the approximate stage time for the stage's curve). the level meaning differs per chain (see below).

- the **Curve** row picks the chip ramp curve for the stage: **Exponential** (fast start, slow settle), **Linear** (constant speed), and on the volume/release chains also **Trunk** (accelerating decay to silence - the level is ignored, the decay always goes to zero; this is the firmware's release shape). hold (`00`) and snap (`FF`) rates ignore the curve. the filter damping chain has no curve row: its ramp is exponential-only in hardware.

### Volume

the volume envelope stages. each stage is a target level (`0` to `255`) and a raw chip rate byte (`00` to `FF`), played in sequence from key-on, with an optional loop region.

- the level is a linear target byte: `0` is silence, `255` is full volume.
- the rate is the raw chip rate: `00` holds the current volume forever, `FF` snaps to the level on the next sample, anything else ramps on the chip's exponential curve (99% time ~ `44100 * 2^((32-b)/16)` frames at the `44.1 kHz` chip rate, ~1 s at `0x20`; the caption next to the rate shows the stage time).
- the tracker volume (pattern volume column and the Volume macro) scales the stage targets linearly and can change while the note sounds.
- **Wave gain**: a coarse gain step applied to the raw sample before the envelopes and the filter: `x1` (plain level, the default), `x2`, `x4` or `x8`. it applies from key-on and at once on instrument change; watch for clipping into the filter at the higher steps.
- **Send C** / **Send D**: how much of this voice enters the effects DSP's wet inputs (cells 2/3), `0` to `255` (`0` sends nothing - the default). they reach the DSP programs selected by the `30xx`-`33xx` pattern effects (bypass ignores them; the echo reads them as its input), applied on instrument change and at the first note; the `11xx`/`12xx` pattern effects then override per channel and persist across notes.

### Amp mod

- **Amp modulator**: enables the second amplitude envelope chain (off by default - the modulator is then held at unity and does nothing). it runs from key-on like the pitch/filter chains and is combined with the volume envelope; the graph's dashed line is the modulator's start level (full for Product, zero for Sum). the level meaning depends on the stage's curve:
  - **Exponential (Product)**: the modulator multiplies the volume envelope. level `255` passes the volume untouched (unity), `0` is silence - chain and loop these stages for tremolo shapes.
  - **Sum**: the modulator is added to the volume envelope instead (level `255` adds about as much again as the full volume envelope). the mode switches from the stage that carries it.
  - the ramp itself is always the chip's exponential curve (the slow rate table); there is no linear modulator ramp.

### Release

- **Fade out on note release (`===`)**: runs the release chain when the note is released with `===`. a plain `OFF` cuts the voice dead immediately, whether this is on or not (the same rule as the GP/LA32/LP chips).

### Pitch

- **Pitch envelope**: enables the pitch offset chain (off by default - pitch is then static per note and pattern pitch effects write the register directly). the level is a pitch offset from the played note: `128` is the note itself, each step is 1/64 octave (`255` = +2 octaves, `0` = -2 octaves). while the chain runs, pattern pitch effects (slides, vibrato) still move the base note and the offset rides on top. loop the chain for vibrato-like motion.

### Filter

both TVF chains live on this one tab, side by side so both stay visible (the cutoff graph's right edge shows the approximate cutoff frequency):

- **Filter mode**: picks which output of the TVF filter feeds the voice - Low-pass (the classic behavior, the default), Band-pass (only the band around the cutoff passes), High-pass (everything above the cutoff passes), or HP-LP (high-pass minus low-pass: both sides of the cutoff pass, with emphasis at the cutoff itself). the mode is not part of the envelopes: it applies from key-on and at once on instrument change, and the cutoff/damping chains sweep the same way in every mode.
- **Filter structure**: none (single voice, the default), or pairs this channel (A) with the next channel's voice (B): cascaded filters (optionally with a booster gain between/before them) or ring modulation in several tapping variants (raw inputs, after A's filter, both filtered, with/without B dry). only even channels can own a pair; the odd partner channel plays its own instrument/sample/pitch/envelopes (including its filter mode, which it drives itself), and its volume envelope scales the whole pair.
- **Booster**: the between-filter gain (x1-x8) for the two cascade-with-boost structures.
- **Initial cutoff / Initial damping**: the TVF levels the voice starts from at key-on. with the respective envelope off they are the constant filter setting; with it on, the sweep starts here instead of the parked position. the defaults are the old parked values (cutoff `255` = fully open, damping `72`).
- **Filter cutoff envelope**: enables the TVF cutoff chain (off by default - the cutoff then holds the initial level, fully open unless set otherwise). the level is an exponential cutoff byte: `255` is fully open, `0` is closed.
- **Filter damping envelope**: enables the TVF damping (resonance) chain (off by default - the damping then holds the initial level, `72` unless set otherwise). the level is linear: `72` is the default initial level, `0` is ringing resonance at the cutoff, `255` is heavily damped.

## Sample

the voice always plays the assigned sample here (LDPCM-encoded by default, or native FCE-DPCM for samples stored at depth 17) (the XP is a pure sample player like the GP and LP, so there is no "use sample" toggle on this tab): pitch comes from the sample's center rate (the sample plays at its center rate at note `C-4`), scaled by the note ratio (the sample map's note column applies, as on the other sample platforms). the ROM is a `128 MiB` wave ROM (8 chip-selects of 16 MiB) shared by all voices; a sample must fit in one 1 MiB bank window or it is reported as not loaded and the voice stays silent. forward loops can start and end anywhere (wrap bytes keep repeats seamless); backward/ping-pong loop modes play through the chip's hardware reverse/alternate traversal (stored mirrored / bounce-exact, like GP and LP). one-shot samples decay to silence at the end.

for the shared sample settings, see [the Sample instrument editor](sample.md).

## Macros

- **Volume**: volume sequence (`0` to `255`, multiplicative).
- **Arpeggio**: pitch sequence.
- **Pitch**: fine pitch.
- **TVF cutoff** (Ex1): absolute cutoff level (`0` to `255`). owns the filter only while the TVF-F chain is empty - with a chain running, the chain wins.
- **TVF damping** (Ex2): absolute damping level (`0` to `255`); same chain rule for the TVF-Q chain.
- **Wave gain** (Ex3): coarse wave gain step (`0` to `3` = x1/x2/x4/x8), live.
- **Send C** / **Send D** (Ex4/Ex5): effects DSP send levels (`0` to `255`), live; they latch like pattern sends.
- **Phase Reset**: value `1` restarts the sample from the top (and zeroes the sub-cell fraction) without re-triggering the envelopes.

hover a macro's name in the list for what it does and when it acts.
