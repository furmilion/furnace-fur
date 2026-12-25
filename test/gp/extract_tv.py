#!/usr/bin/env python3
# Extracts the GP TV envelope engine (calcTv) and its rate/shape table
# verbatim from the sound core so test/gp/keyon_init.cpp can simulate the
# chip's key-on behaviour against the exact shipped math.
#
# writes tv.inc (the TvShape table + calcTv, to be #included at file scope).
import sys

h=open('../../src/engine/platform/sound/gp/gp_internal.h').read()
a=h.index('\t// Everything calcTv() derives')
b=h.index('constexpr TvShapeTable g_tvShapes;')+len('constexpr TvShapeTable g_tvShapes;')
c=open('../../src/engine/platform/sound/gp/gp.cpp').read()
x=c.index('void GP::calcTv')
y=c.index('\t// ---- voice pass')
body=c[x:y].replace('void GP::calcTv','static void calcTv',1).replace(') const\n',')\n',1)
open('tv.inc','w').write(h[a:b]+'\n'+body)
print(f'tv.inc: {b-a} + {y-x} bytes extracted')
