#!/usr/bin/env python3
# Extracts the GP state-variable filter (TVF) math and the chip's arithmetic
# helpers verbatim from the sound core so the measurement tools in this
# directory test the exact shipped equations.
#
# writes svf_helpers.inc (file-scope inline helpers) and svf.inc (the per-step
# filter block, to be #included inside a function body).
import sys

h=open('../../src/engine/platform/sound/gp/gp_internal.h').read()
a=h.index('// 20-bit saturating add with carry-in.')
b=h.index('static constexpr auto& interp_lut')
c=open('../../src/engine/platform/sound/gp/gp.cpp').read()
x=c.index('// ---- state-variable filter')
y=c.index('// ---- voice-end interrupt')
open('svf_helpers.inc','w').write(h[a:b])
open('svf.inc','w').write(c[x:y])
print(f'svf_helpers.inc: {b-a} bytes, svf.inc: {y-x} bytes extracted')
