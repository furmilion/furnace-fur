#!/usr/bin/env python3
# Extracts the GP TV-envelope simulation + speed calibration block from the GUI
# editor (src/gui/insEdit/gp.cpp) so the tests in this directory exercise the
# exact shipped code instead of a copy.
#
# usage: python3 extract_speed.py [output-file]   (default: speed.inc)
import sys

src=open('../../src/gui/insEdit/gp.cpp').read()
a=src.index('#define GP_ENV_SIM_POINTS')
b=src.index('// --- multi-stage chain simulation')
out=sys.argv[1] if len(sys.argv)>1 else 'speed.inc'
open(out,'w').write(src[a:b]+'} // namespace\n')
print(f'{out}: {b-a} bytes extracted')
