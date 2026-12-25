#!/bin/bash
# build probe_fcesample against the real DivSample code
cd "$(dirname "$0")"
OBJS=$(find ../../build/CMakeFiles/furnace.dir/extern/adpcm ../../build/CMakeFiles/furnace.dir/extern/adpcm-xq-s -name '*.o' 2>/dev/null|tr '\n' ' ')
g++ -O2 -std=c++14 -I. -I../../src/engine -I../../src -I../../extern/fmt/include \
  -o probe_fcesample probe_fcesample.cpp \
  ../../src/engine/sample.cpp ../../src/engine/brrUtils.c ../../src/engine/filter.cpp \
  ../../src/engine/safeWriter.cpp ../../src/engine/safeReader.cpp ../../src/log.cpp \
  ../../src/fileutils.cpp ../../src/utfutils.cpp ../../src/baseutils.cpp \
  $OBJS ../../build/extern/fmt/libfmt.a
