#!/bin/bash
# build probe_release against the REAL shipped GP chip sources (gp.cpp AND
# gp_effects.cpp - the chip's runIteration() calls into the effects unit)
cd "$(dirname "$0")"
g++ -O2 -std=c++14 -I../../src/engine/platform/sound/gp -I../../extern/fmt/include \
  -o probe_release probe_release.cpp \
  ../../src/engine/platform/sound/gp/gp.cpp \
  ../../src/engine/platform/sound/gp/gp_effects.cpp
