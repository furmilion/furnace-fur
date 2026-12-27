// LA32 ramp register word layout, verified against the ported core in
// src/engine/platform/sound/la32/ by watching the 26-bit ramp counter
// (voice.state.rampCounter[1] >> 18 = current level byte) directly:
//
//   word [15:8]  target level, compared against the counter's top 8 bits
//   word [7]     direction: 0 = counter increments, 1 = decrement
//   word [6:0]   rate: step = 8 * 2^(rate/8) counter units per frame
//
// Questions answered here (each prints PASS/FAIL):
//   A. up ramp: counter rises to the [15:8] target, step size matches
//      8 * 2^(rate/8) at rate 0x40 (= 2048 units/frame).
//   B. down bit set with the target above the counter ("pointed away"):
//      the ramp completes at once and the counter snaps to the target.
//   C. down ramp to a lower target: counter decreases to it.
//   D. bit 7 alone flips the travel direction (same target/rate, from
//      below the target: up travels, down snaps).
//   E. rate 0 holds the counter wherever it is.
//   F. the target field is a full byte: target 0xFF is reached (255
//      levels), not 0x7F.
//
//   cd test/la32 && g++ -O2 -std=c++17 -I../../src/engine/platform/sound/la32 -o probe_rampword probe_rampword.cpp ../../src/engine/platform/sound/la32/la32.cpp && ./probe_rampword
#include <cstdint>
#include <cstdio>
#include "la32.h"

using namespace la32Lib;

static void writeWord(LA32& la32, unsigned file, unsigned slot, uint16_t word) {
  uint32_t offset = file * 0x40 + slot * 2;
  la32.write(offset, uint8_t(word & 0xff));
  la32.write(offset + 1, uint8_t(word >> 8));
}

static void setupGroups(LA32& la32) {
  for (unsigned group = 0; group < 4; group++) {
    writeWord(la32, 5, group * 8 + 0, 0x8000);
    writeWord(la32, 5, group * 8 + 1, 0x8000);
    writeWord(la32, 5, group * 8 + 2, 0xfffc);
    writeWord(la32, 5, group * 8 + 5, 0x4000);
    writeWord(la32, 5, group * 8 + 6, 0x4000);
    writeWord(la32, 5, group * 8 + 7, 0x7ffe);
  }
}

static uint16_t rampWord(uint8_t target, bool down, uint8_t rate) {
  return uint16_t((target << 8) | (down ? 0x80 : 0) | (rate & 0x7f));
}

static int lvlB(LA32& la32) {
  return int((la32.voice(0).state.rampCounter[1] >> 18) & 0xff);
}
static uint32_t cntB(LA32& la32) {
  return la32.voice(0).state.rampCounter[1];
}

static int fails = 0;
static void check(const char* name, bool ok, const char* detail) {
  printf("%s %s (%s)\n", ok ? "PASS" : "FAIL", name, detail);
  if (!ok) fails++;
}

// fresh slot 0, inactive one frame (counters zeroed), then active pitch
static void begin(LA32& la32, uint16_t rampB) {
  writeWord(la32, 1, 0, uint16_t(0xff << 8));
  writeWord(la32, 4, 0, uint16_t(7)); // square, pair 0, pan 7
  writeWord(la32, 3, 0, 0xf000);
  writeWord(la32, 0, 0, 0); // ramp A parked at 0
  writeWord(la32, 2, 0, rampB);
  la32.renderSample(); // the inactive frame zeroes the counters
  writeWord(la32, 3, 0, 0x9d1a); // active, ~440 Hz
}

// drive ramp B to level L fast, then hold it there with rate 0
static void preset(LA32& la32, uint8_t L) {
  writeWord(la32, 2, 0, rampWord(L, false, 0x7f));
  for (int i = 0; i < 2000 && lvlB(la32) != L; i++) la32.renderSample();
  writeWord(la32, 2, 0, rampWord(L, false, 0));
  la32.renderSample();
}

int main() {
  char buf[160];

  // A: up ramp, step size at rate 0x40
  {
    LA32 la32; setupGroups(la32);
    begin(la32, rampWord(0x80, false, 0x40));
    for (int i = 0; i < 20; i++) la32.renderSample();
    uint32_t c0 = cntB(la32);
    for (int i = 0; i < 20; i++) la32.renderSample();
    uint32_t c1 = cntB(la32);
    uint32_t perFrame = (c1 - c0) / 20;
    int frames = 0;
    while (lvlB(la32) != 0x80 && frames < 100000) { la32.renderSample(); frames++; }
    frames += 40;
    snprintf(buf, sizeof(buf), "step/frame %u (expect 2048), reached 0x80 after ~%d frames (expect ~16384), lvl %d",
             (unsigned)perFrame, frames, lvlB(la32));
    check("A up ramp: [15:8] target, rate step 8*2^(rate/8)",
          perFrame == 2048 && lvlB(la32) == 0x80 && frames > 16000 && frames < 17000, buf);
  }

  // B: down bit, target above counter -> away -> snap at once
  {
    LA32 la32; setupGroups(la32);
    begin(la32, rampWord(0x80, true, 0x40));
    la32.renderSample();
    snprintf(buf, sizeof(buf), "lvl after 1 active frame %d (expect 128 = snapped)", lvlB(la32));
    check("B down bit away from target snaps immediately", lvlB(la32) == 0x80, buf);
  }

  // C: down ramp to a lower target travels down
  {
    LA32 la32; setupGroups(la32);
    begin(la32, rampWord(0x80, false, 0x7f));
    preset(la32, 0x80);
    writeWord(la32, 2, 0, rampWord(0x00, true, 0x40));
    for (int i = 0; i < 100; i++) la32.renderSample();
    int mid = lvlB(la32);
    int frames = 100;
    while (lvlB(la32) != 0 && frames < 100000) { la32.renderSample(); frames++; }
    snprintf(buf, sizeof(buf), "lvl after 100f %d (expect < 128), reached 0 after ~%d frames (expect ~16384)", mid, frames);
    check("C down ramp decreases to target", mid < 128 && mid > 100 && lvlB(la32) == 0 && frames > 16000 && frames < 17000, buf);
  }

  // D: bit 7 alone flips direction (from 0x20, target 0x40, rate 0x40)
  {
    LA32 la32; setupGroups(la32);
    begin(la32, rampWord(0x20, false, 0x7f));
    preset(la32, 0x20);
    writeWord(la32, 2, 0, rampWord(0x40, false, 0x40)); // up: travels
    for (int i = 0; i < 100; i++) la32.renderSample();
    int upLvl = lvlB(la32);
    LA32 la2; setupGroups(la2);
    begin(la2, rampWord(0x20, false, 0x7f));
    preset(la2, 0x20);
    writeWord(la2, 2, 0, rampWord(0x40, true, 0x40)); // down: away -> snap
    la2.renderSample();
    int dnLvl = lvlB(la2);
    snprintf(buf, sizeof(buf), "bit7=0 lvl after 100f %d (expect still 0x20, travelling), bit7=1 lvl after 1f %d (expect snap 0x40)", upLvl, dnLvl);
    check("D direction is bit 7 only", upLvl == 0x20 && dnLvl == 0x40, buf);
  }

  // E: rate 0 holds
  {
    LA32 la32; setupGroups(la32);
    begin(la32, rampWord(0x40, false, 0x7f));
    preset(la32, 0x40);
    writeWord(la32, 2, 0, rampWord(0xff, false, 0));
    for (int i = 0; i < 5000; i++) la32.renderSample();
    snprintf(buf, sizeof(buf), "lvl after 5000f at rate 0 %d (expect still 0x40)", lvlB(la32));
    check("E rate 0 holds the counter", lvlB(la32) == 0x40, buf);
  }

  // F: target field is the full [15:8] byte (0xFF reached, ~255 levels)
  {
    LA32 la32; setupGroups(la32);
    begin(la32, rampWord(0xff, false, 0x40));
    int frames = 0;
    while (lvlB(la32) != 0xff && frames < 100000) { la32.renderSample(); frames++; }
    snprintf(buf, sizeof(buf), "reached lvl %d after ~%d frames (expect 255 after ~32640)", lvlB(la32), frames);
    check("F target is a full byte [15:8]", lvlB(la32) == 0xff && frames > 32000 && frames < 33500, buf);
  }

  printf(fails ? "FAILED %d\n" : "ALL PASS\n", fails);
  return fails ? 1 : 0;
}
