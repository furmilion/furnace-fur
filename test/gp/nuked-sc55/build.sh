#!/bin/sh
# Build the headless Nuked-SC55 effect-register monitor (no SDL required:
# sdl_shim/ provides the small API surface mcu.cpp uses).
set -e
cd "$(dirname "$0")"
mkdir -p build
CXXFLAGS="-O2 -std=c++14 -I sdl_shim -I src -w"
g++ $CXXFLAGS -Dmain=nuked_sc55_app_main -c src/mcu.cpp -o build/mcu.o
for f in src/mcu_interrupt.cpp src/mcu_opcodes.cpp src/mcu_timer.cpp src/pcm.cpp src/submcu.cpp src/utils/files.cpp; do
  g++ $CXXFLAGS -c "$f" -o "build/$(basename "$f" .cpp).o"
done
g++ $CXXFLAGS -c sdl_shim/shim.cpp -o build/shim.o
g++ $CXXFLAGS -c lcd_stub.cpp -o build/lcd_stub.o
g++ $CXXFLAGS -c sc55mon.cpp -o build/sc55mon.o
g++ -o sc55mon build/mcu.o build/mcu_interrupt.o build/mcu_opcodes.o build/mcu_timer.o \
  build/pcm.o build/submcu.o build/files.o build/shim.o build/lcd_stub.o build/sc55mon.o
echo "built $(pwd)/sc55mon"
