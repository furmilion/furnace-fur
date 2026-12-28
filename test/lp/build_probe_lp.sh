#!/bin/bash
# build probe_lp against the ported LP core in src/engine/platform/sound/lp/
cd "$(dirname "$0")"
g++ -O2 -std=c++14 -I../../src/engine/platform/sound/lp -o probe_lp probe_lp.cpp ../../src/engine/platform/sound/lp/lp.cpp
