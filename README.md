# What

This branch adds following stuff:
- Roland GP, 28-voice sample player with built-in DSP, used in SC-55, its variations and JV-880
- Roland XP, 64-voice sample player used in SC-88 series and JV-1080 and JV-2080
- Roland EP (not yet started), 32-voice sample player used in JD-990
- Roland LP, 32-voice sample player used in U-110/U-220, CM-32P, CM-64, R-8M and D-70
- Roland LA32, a 32-voice sample player and subtractive synth used in MT-32, CM-32L, and CM-64

For more detailed info, check [chips.md](chips.md).

## Some basic info on the mentioned sound boxes

### Roland MT-32
Is a pre-GM MIDI sound module, and thus has a pretty differing patch set from GM, although some have made its way there.
Additionally, its patch set is completely reprogrammable, of which games took advantage and put custom designed sounds there.

At the core uses the LA32 chip that provides that rich programmability.

CM-32L is essentially a variant of that box.

### Roland CM-64
Non-GM sound module that basically combines CM-32L and CM-32P in one shell.
Combines LA32 with LP.

### Roland Sound Canvas

The first module in the line of the Sound Canvases was the SC-55.
Nothing much can be said about it, aside of it being a GM/GS synth
with filters, DSP effects and a 3-megabyte sound set. It was armed with GP chip for that.
JV-880 and JD-800 also use it as its sound source.

Later revision, SC-55mkII, used GP4, an enhanced version of GP at a slightly higher clock rate.

SC-88, coming right after SC-55mkII was a moderate upgrade in sound quality
and a giant jump in its sound source's complexity. SC-88 and onwards
at its core use the enhanced XP chip, which provides larger address space, more sounds at once
and a better DSP. This chip was so good it even was used in JV-x080 series, and XV-3080.

### Roland JD-990

JD-990 was a huge upgrade from JD-800, doubling its default wave ROM size
and separating the effects unit into a separate chip, freeing those 4
channels that were stolen for iDSP effects outputs on GP.

## How

Emulation was provided via cores from The Usual Suspects, and NukeYKT.

# Le footero

Here's jumpers to other branches:

[SCSP](https://github.com/furmilion/furnace-fur/tree/scsp-integration) (work stalled)

[YM2609](https://github.com/furmilion/furnace-fur/tree/ym2609) (from [Furnace-B, YM2609 branch](https://github.com/LTVA1/furnace/tree/YM2609), LTVA)

[SGU-1](https://github.com/furmilion/furnace-fur/tree/sgu4furnace) (from [Furnace](https://github.com/X65/furnace/tree/sgu4furnace), smokku, X65) (commits up to 5b07826)

[SGU-1](https://github.com/furmilion/furnace-fur/tree/sgu_new) (from [Furnace](https://github.com/X65/furnace/tree/sgu4furnace), smokku, X65) (post 5b07826)
