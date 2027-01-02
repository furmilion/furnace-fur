#!/bin/bash
# build probe_xp against the ported XP core in src/engine/platform/sound/xp/
cd "$(dirname "$0")"
SRC=../../src/engine/platform/sound/xp
g++ -O2 -std=c++17 -I../../src -o probe_xp probe_xp.cpp \
  $SRC/xp.cpp $SRC/xp_host.cpp $SRC/xp_voice.cpp \
  $SRC/xp_dsp.cpp $SRC/xp_dsp_naive.cpp $SRC/xp_dsp_program.cpp
./probe_xp
