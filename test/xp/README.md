# Roland XP tests

- `probe_xp.cpp` — core-only check of the vendored gearmulator XP
  core (`src/engine/platform/sound/xp/`, GPL-3.0): programs one voice
  in LDPCM mode (the LP byte law; XP's native FCE-DPCM needs the
  packed exponent cache), launches it through the release mask
  (write 0x3900, commit on read), loads a 2-slot DSP passthrough
  program (ioCtrl=1 emits mixer-bank words 0/1 on bus A), and
  measures the pitched tone on the serial output. Verifies the
  pitch register law (octave per +0x4000 of the top nibble, ~4 cells
  per frame at 0x3FFFF).

  ```
  cd test/xp && ./build_probe_xp.sh
  ```

- `chkxp.py` — headless render checks for the Furnace XP platform
  wrapper: pitch law (86.13/172.27/344.53 Hz at notes 96/108/120),
  attack/release timing against the XP log-ramp law (rate `0x20`:
  T99 ~0.86 s), OFF hard cut, `===` release decay, one-shot decay to
  silence, sample-map freq column, pattern-volume scaling. ALL PASS.

  ```
  python3 test/xp/chkxp.py
  ```

## XP core survey (what the silicon can do; glaze roadmap notes)

The vendored core is a measured-on-hardware model of the SC-88 XP
chip (see the comments in `xp_voice.cpp`/`xp.cpp`). The platform
wrapper currently uses a small subset; the rest is parked as
noted. This section records the full capability map so the glaze
steps below can be implemented without re-deriving it.

### Voice path

`wave source -> interpolation -> TVF filter -> TVA -> mixer sends
-> DSP -> serial buses A-D` (`XP::prepareSample` in
`xp_dsp.cpp`'s sibling `xp.cpp`, `stepVoiceSource` in
`xp_voice.cpp`). Per voice (`VoiceState` in `xp.h`): sample
current/loop/end pointers, 8-cell circular fetch FIFO, DPCM
accumulator (18 bit, `pred << 6` in t-units), packed phase,
playbackStateConfig, five destination/ramp/current triples,
filter config, TVF coefficient, combined amp, three ramp step
registers, TVA gain, filter bp/lp/output state, four mixer sends.

- **Interpolation**: shared 384x12 table with GP/LP
  (`../gp/pcmInterpolation.h`); 4 taps over decoded deltas around
  the accumulator; output shifted by the playbackStateConfig gain
  field (`(cfg >> 3) & 3`): `>> (3 - gain)` — a coarse per-voice
  wave gain of x1/x2/x4/x8 from the instrument (feature v7;
  0 = x1).
- **TVA**: `combinedAmp` from `combineAmp` (product law by
  default: `((amp >> 3) * (ampMod >> 4)) >> 8`; sum law when
  ampModRamp bit 0x04000 set); gain smoothing
  `gain += ((target - gain) * 2 + 7) >> 4` per frame, target
  `combined >> 4`; `applyTva` saturates at 24 bit.

### The five ramps

One per family — pitch, TVF-F (cutoff), TVF-Q (resonance),
amp-mod, amp — each with destination, control (interval field
bits 12-13, curve bits 14-15, hold bit 0x20000, rate bits 0-11)
and current registers. Serviced from `stepVoiceRamps`
(`xp.cpp`): the playback counter picks one ramp family per frame
(pitch on counter 6, amp-mod 0, TVF-Q 2, TVF-F 4, amp on odd
counters), so slow families service every 8 frames at interval 0,
amp every 2 frames. Frames per service by interval:
slow families {8, 64, 256, 1024}, amp {2, 16, 64, 256}
(the wrapper's rate table already uses the amp row).

Curves (control bits 14-15):

- `0` log: closes `rate/8192` of the remaining distance per
  service (`stepLogRamp`), quantum 1 (pitch, TVF-F, amp-mod,
  amp) or 4 (TVF-Q, which also shifts its destination <<2).
- `1` linear: velocity step computed once at the first service
  (`calculateLinearRampStep`, stored in the family's step
  register); constant-velocity approach with +/-1 parity
  dither. This is the hardware portamento / filter-envelope
  curve. Reaching the target takes ~`4096/rate` services
  regardless of distance.
- `2` trunk (amp only): an inertial curve with an accumulator
  in ampStep that decelerates by `rate` per service above the
  destination and accelerates toward the -1 sentinel below it;
  a curve-2 write reads back as curve 3. Firmware uses it for
  percussive amp envelopes. Other families treat nonzero curves
  as log steps (only curve==1 is linear there).

Ramp terminals raise IRQ reasons (`IrqReason`: tvfQ 0, tvfF 1,
pitch 2, ampMod 3, amp 4) when `waveControl.irqEnable` is set —
firmware sequences envelopes off these; the wrapper polls
currents instead (equivalent). Destination bit 0 is the ramp
acknowledge flag: cleared by the host write, set by the chip
when a linear ramp takes its step.

### TVF filter

Chamberlin state-variable (`stepVoiceFilter`, `xp.cpp`): the
F coefficient is decoded from tvfFCurrent at the TVF-F service
slot (`decodeTvfCoefficient`, mantissa table
`round(0x4000 * 2^(i/256))`, Q19; products use the top 16 bits,
low nibble dropped); Q current is the damping (quantum 4).
Modes (`filterConfig.modeMask`): 0 = LP, 1 = BP, 2 = HP,
3 = HP-LP. The wrapper exposes the mode per instrument (feature
v4 byte, Filter tab combo) and writes it into
`filterConfig_2000` at key-on (and on instrument change);
structures stay single-voice. The initial cutoff/damping
levels (feature v5 bytes) park the F/Q ramps at key-on: the
constant filter setting without chains, the sweep start with
them (defaults 255/72 = the old parked positions). Beware:
coefficients near the maximum self-oscillate
(measured in the probe — the parked-open values F=0x3b113,
Q=0x48000 are stable).

**Paired voices**: an even voice with `filterConfig.pairRole`
set and structure field 1-9 chains its filter with the next
voice's (`stepPairedVoiceFilter`): cascaded filters in various
orders, a booster stage (`boosterMask`, x1/x2/x4/x8 into 16-bit
saturation) and ring-modulator variants (`pairedSecondMode`
for the partner tap). The wrapper exposes these per instrument
(feature v6 bytes: structure, booster - Filter tab combo;
`pairRole` set on even voices). The partner voice is the next
channel's, with its own instrument/envelopes - including its
filter mode, which the wrapper embeds into the owner's config
word from the partner channel's instrument; the pair output
lands in the owner's voice slot, scaled by the partner's TVA
gain.
This is how hardware stereo patches share one filter path. The
wrapper never sets pairRole (structure 0 = single voice).

### Wave playback

Formats latched at launch from `waveControl`:
`ldpcmFormat` (0x200, the wrapper's default — LP byte law <<6;
depth-17 samples instead launch native FCE with both bits clear),
`fceDpcmExponent0OrProducerLive` (0x80), default FCE-DPCM:
16-bit words (signed mantissa byte + exponent nibble) with a
64-byte-block exponent cache read from the ROM
(`readExponentCache`). The 16-bit wave bus
(`waveRomConfig[cs] & 1`) changes fetching to whole-word
refills by FIFO level. Chip-select (`waveControl` bits 4-6)
picks one of 8 ROMs (`mapWaveRom` each, 1 MiB voice address
space each); `bankMask` (bits 0-3) plus the aperture/voice bank
shifts select banks within a CS on the SC-8850 wiring
(aperture encoding 0/4/8/C vs voice 0/1/2/3).

`waveControl.reverse` plays the sample backwards;
`alternateLoop` toggles direction at the loop point (hardware
ping-pong). With DPCM formats the deltas integrate in the
played order, so backwards playback sounds like the chip (not
like a reversed waveform) — the wrapper degrades backward and
ping-pong sample loops to forward and warns in the editor.
`waveEngineHalt` freezes the producer (filter/TVA keep running
on the held phase sample); mute bits park the voice.

### Mixer

Four sends per voice (`mixer_3a00[4]`): destination
`word & 0x3f` (IRAM cell 0-63), level `word >> 6` (Q9),
contribution `output * level >> 9` into the ping-pong IRAM
bank the DSP is not reading. Deposits saturate per-send at
24 bit with a replay for cells that clipped mid-sum
(`DspMixerSummary`). Wrapper today: A->0, B->1 at 512, C/D off.

### DSP

A full programmable DSP (`xp_dsp_program.h`,
`xp_dsp_naive.cpp` — the naive interpreter we vendor; upstream
also has JITs we stub out). Memories: 288 PRAM words (28-bit,
256 executable) each with a parallel 16-bit CRAM word; IRAM1/2
the mixer's 64 ping-pong cells; IRAM3 parameter cells (top
partition, count from `serialAudioConfig[1]`) whose host writes
are smoothed by hardware ramps (`stepIram3Ramps`); ERAM 65536
words of delay memory. Slot ops: primary functions 1-F
(multiply-add ALU forms over accumulator/IRAM/ERAM reads with a
CRAM coefficient or immediate), parallel op 0x30 (CRAM word is
the instruction, factor multiply), indexed ERAM read 0x20,
branch 0x10. Serial in/out on 4 buses (ioCtrl in PRAM bits:
1 = next bank word out, 2 = B/C/D rotation, 4-7 = OUTP pins);
`dspControl` bit2 run, bit1 serial-in, bits0-1 == 3 serial-out.

Firmware loads reverb/chorus/delay programs here; none of that
data is in gearmulator (it is SC-88 firmware), so effects in
this platform mean writing our own programs against the op
encoding in `xp_dsp_program.cpp` and verifying impulse
responses with a probe. The wrapper assembles its own programs
(`loadDspProgram`): a 2-slot ioCtrl=1 bypass passthrough, and a
stereo ERAM echo (type/time/feedback/mix via pattern effects
30xx-33xx, loads zero the delay memory). Voice sends C/D deposit
into cells 2/3 (instrument Send C/D feature v8, pattern 11xx/12xx
per channel, GP-style persistence).

Also: `highestVoice` caps the active voice count — the frame
budget is `voices * 4` DSP slots (768 master clocks at 64
voices), the hardware's polyphony accounting. The wrapper
leaves it at 63.

### Wrapper state (what is parked today)

- pitch: optional pitch-offset chain (feature v2) ramps the pitch
  destination on the log curve from the `writePitch` base; with no
  chain, pitch is static per note (held ramp) and
  slides/vibrato/porta stay software, sample-map via
  `sampleNoteDelta`.
- TVF: optional cutoff/Q chains (feature v2) ramp from the parked
  open position (F 0x3b113, Q 0x48000); mode 0 (low-pass) only.
- ampMod: optional second amplitude chain (feature v7) on the
  slow rate table; curve byte 1 = Sum combine law (ramp bit
  0x04000), else Product. parked at XP_AMP_MOD (0x1fff0, unity)
  with no chain; a Sum-first chain parks at zero.
- amp: hardware ramp in use (stage chains sequenced by polling
  ampCurrent; rate byte table inverts the log law). The pitch/TVF
  chains poll their currents the same way, on the slow rate table
  (services every 8/64/256/1024 frames). Stages pick a curve
  (feature v3 per-point curve byte): exponential, linear (step
  captured at the first service after the write), and on amp the
  trunk velocity mode (armed by poking the curve-3 readback form
  plus the entry-pending flag, exactly like the host write path;
  arrival tested on current>>1). TVF-Q steps logarithmically
  whatever the curve bits say (no step register).
- mixer: A->0/B->1 unity; C/D zero. waveControl: LDPCM or native
  FCE-DPCM format, bank/CS from the packer, gain from the
  instrument (feature v7). DSP:
  passthrough. Loops: hardware reverse/alternate bits.

### Glaze roadmap (priority order, for later steps)

1. ~~Amp-mod as a second modulator chain~~ (done, feature v7).
2. ~~Wave gain steps in the instrument~~ (done, feature v7).
3. ~~DSP echo + sends C/D~~ (done, feature v8 for the sends).
   ~~In-Furnace XP DSP assembler + editor~~ (done: `xpdspasm`
   text->PRAM/CRAM with latency scheduling and alignment NOPs,
   Window -> XP DSP editor, source persisted in the song flags,
   `30xx=02` selects it; the built-in echo ships as the example
   source. Unit tests `xpdspasm_test`, core equivalence probe
   `probe_xpdsp.cpp`, harness end-to-end in `chkxp.py`.)
   next: ERAM reverb/chorus example programs + IRAM3 parameter ramps.
4. ~~Paired-voice structures~~ (done, feature v6, incl. ring modulation).
