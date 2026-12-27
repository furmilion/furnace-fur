#!/bin/bash
# build probe_rawla32 against the real DivEngine::sampleFromFileRaw.
# sampleFromFileRaw lives on DivEngine, so unlike the core-only probes
# this one links the configured build tree's objects (minus main.cpp,
# whose reportError the probe stubs). Needs ../../build configured and
# built (the same tree chksla32.py renders with).
set -e
cd "$(dirname "$0")"
python3 - <<'PY'
import shlex, subprocess
from pathlib import Path

here = Path.cwd()                 # test/la32
root = here.parent.parent         # repo root
build = root / "build"
objdir = build / "CMakeFiles" / "furnace.dir"

vals = {}
for line in (objdir / "flags.make").read_text().splitlines():
    if " = " in line:
        k, v = line.split(" = ", 1)
        vals[k] = v

probe_o = str(here / "probe_rawla32.o")
args = (["c++"] + shlex.split(vals["CXX_DEFINES"]) +
        shlex.split(vals["CXX_INCLUDES"]) + shlex.split(vals["CXX_FLAGS"]) +
        ["-I", str(root / "src/engine"), "-I", str(root / "src"),
         "-I", str(root / "extern/fmt/include"),
         "-c", "probe_rawla32.cpp", "-o", probe_o])
subprocess.run(args, cwd=str(here), check=True)

link = shlex.split((objdir / "link.txt").read_text().strip().splitlines()[0])
out = []
skip = False
for a in link:
    if skip:
        skip = False
        continue
    if a == "CMakeFiles/furnace.dir/src/main.cpp.o":
        continue
    if a == "-o":
        out.extend(["-o", str(here / "probe_rawla32")])
        skip = True
        continue
    out.append(a)
idx = next(i for i, a in enumerate(out) if a.startswith("CMakeFiles/furnace.dir/"))
out.insert(idx, probe_o)
subprocess.run(out, cwd=str(build), check=True)
print("built probe_rawla32")
PY
