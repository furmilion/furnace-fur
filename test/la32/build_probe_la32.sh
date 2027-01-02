#!/bin/bash
# build probe_la32 against the ported chip core in src/engine/platform/sound/la32/
cd "$(dirname "$0")"
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_la32 probe_la32.cpp ../../src/engine/platform/sound/la32/la32.cpp
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_tvfilter probe_tvfilter.cpp ../../src/engine/platform/sound/la32/la32.cpp
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_switch probe_switch.cpp ../../src/engine/platform/sound/la32/la32.cpp
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_ring probe_ring.cpp ../../src/engine/platform/sound/la32/la32.cpp
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_pan probe_pan.cpp ../../src/engine/platform/sound/la32/la32.cpp
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_pcm probe_pcm.cpp ../../src/engine/platform/sound/la32/la32.cpp
g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_rampword probe_rampword.cpp ../../src/engine/platform/sound/la32/la32.cpp
