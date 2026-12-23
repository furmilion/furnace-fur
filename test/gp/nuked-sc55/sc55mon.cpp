/* sc55mon - headless Nuked-SC55 effect-register monitor.
 *
 * Boots the emulated SC-55 (MCU + GP chip) from a ROM set, switches the
 * reverb/chorus effect types with GS SysEx and snapshots the GP chip's
 * effect registers (Ram2[28..31] = FxA/FxB/Dac/Lfo, Ram1[31] = chorus
 * line) after each change. The dump feeds sc55presets.py which turns it
 * into the preset table for Furnace's GP effect program.
 *
 * Usage:
 *   sc55mon <romdir> [--model mk2|mk1|st|cm300|jv880|scb55|rlp3237|sc155|sc155mk2]
 *           [--settle-ms N] [--boot-ms N] [--out FILE] [--script FILE]
 *
 *   default (no --script): GS reset, then the full matrix
 *   reverb macro 0..7 x chorus macro 0..7, one snapshot per combination
 *   named "revR_chC" (plus "boot").
 *
 *   --script FILE: lines "name  xx xx xx ..." - raw MIDI bytes posted to
 *   the UART, then a settle, then a snapshot under `name`.
 *
 * Output CSV (stdout or --out):
 *   preset,reg,idx,value
 *   reg: r2_28 r2_29 r2_30 r2_31 (idx 0..15), r1_31 (idx 0..7)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "mcu.h"
#include "pcm.h"
#include "submcu.h"
#include "mcu_interrupt.h"
#include "mcu_timer.h"
#include "lcd.h"
#include "SDL_audio.h"

/* internals of Nuked-SC55's mcu.cpp we drive directly (not in headers) */
extern "C++" {
void MCU_Init(void);
void MCU_Reset(void);
void MCU_PatchROM(void);
void MCU_ReadInstruction(void);
void MCU_UpdateUART_RX(void);
void MCU_UpdateUART_TX(void);
void MCU_UpdateAnalog(uint64_t cycles);
int MCU_OpenAudio(int deviceIndex, int pageSize, int pageNum);
void MCU_CloseAudio(void);
void unscramble(uint8_t *src, uint8_t *dst, int len);
extern uint8_t rom1[0x8000];
extern uint8_t rom2[0x80000];
extern uint8_t tempbuf[0x800000];
extern int rom2_mask;
}
#include "utils/files.h"

/* midi.h stubs (upstream provides these from midi_rtmidi.cpp) */
int MIDI_Init(int port) { (void)port; return 1; }
void MIDI_Quit(void) {}

static const int ROM_SET_N_FILES = 6;
static const int ROM1_SIZE = 0x8000;
static const int ROM2_SIZE = 0x80000;
static const int ROMSM_SIZE = 0x1000;

extern const char *rs_name[ROM_SET_COUNT];
extern const char *roms[ROM_SET_COUNT][ROM_SET_N_FILES];

/* ~2M instructions per emulated second (24MHz / 12 cycles) */
static const uint64_t kInstrPerMs = 2000;

struct Preset {
  std::string name;
  uint16_t r2[4][16];
  uint32_t r1[8];
};

/* Physical mask-ROM dumps are address/data-line scrambled (upstream runs
 * unscramble() on them). Logical dumps keep the "ROLAND" signature readable
 * at offset 0 - those must be loaded as-is. */
static bool wave_rom_is_logical(const uint8_t *buf, size_t n) {
  if (n < 32) return false;
  return memcmp(buf, "ROLAND", 6) == 0;
}

static void load_wave(const char *what, FILE *f, uint8_t *dst, int len) {
  if (fread(tempbuf, 1, (size_t)len, f) != (size_t)len) {
    fprintf(stderr, "failed to read %s\n", what);
    exit(1);
  }
  if (wave_rom_is_logical(tempbuf, (size_t)len)) {
    memcpy(dst, tempbuf, (size_t)len);
    fprintf(stderr, "%s: logical dump, unscramble skipped\n", what);
  } else {
    unscramble(tempbuf, dst, len);
    fprintf(stderr, "%s: physical dump, descrambled\n", what);
  }
}

static void run_ms(uint64_t ms) {
  uint64_t n = ms * kInstrPerMs;
  for (uint64_t i = 0; i < n; i++) {
    if (!mcu.ex_ignore)
      MCU_Interrupt_Handle();
    else
      mcu.ex_ignore = 0;
    if (!mcu.sleep)
      MCU_ReadInstruction();
    mcu.cycles += 12;
    PCM_Update(mcu.cycles);
    TIMER_Clock(mcu.cycles);
    if (!mcu_mk1 && !mcu_jv880 && !mcu_scb55)
      SM_Update(mcu.cycles);
    else {
      MCU_UpdateUART_RX();
      MCU_UpdateUART_TX();
    }
    MCU_UpdateAnalog(mcu.cycles);
    if ((i & 0xffff) == 0)
      Shim_PumpAudio(1024);
  }
}

static void post_bytes(const uint8_t *b, size_t n) {
  for (size_t i = 0; i < n; i++)
    MCU_PostUART(b[i]);
}

static void gs_sysex(uint8_t a0, uint8_t a1, uint8_t a2, uint8_t data) {
  int sum = (a0 + a1 + a2 + data) & 0x7f;
  uint8_t cs = (uint8_t)((0x80 - sum) & 0x7f);
  uint8_t msg[11] = {0xF0, 0x41, 0x10, 0x42, 0x12, a0, a1, a2, data, cs, 0xF7};
  post_bytes(msg, sizeof(msg));
}

static Preset snapshot(const char *name) {
  Preset p;
  p.name = name;
  for (int r = 0; r < 4; r++)
    for (int w = 0; w < 16; w++)
      p.r2[r][w] = pcm.ram2[28 + r][w];
  for (int w = 0; w < 8; w++)
    p.r1[w] = pcm.ram1[31][w];
  return p;
}

static void dump(FILE *f, const std::vector<Preset> &presets) {
  fprintf(f, "# sc55mon effect-register dump\n");
  fprintf(f, "preset,reg,idx,value\n");
  for (size_t i = 0; i < presets.size(); i++) {
    const Preset &p = presets[i];
    for (int r = 0; r < 4; r++)
      for (int w = 0; w < 16; w++)
        fprintf(f, "%s,r2_%d,%d,%d\n", p.name.c_str(), 28 + r, w, p.r2[r][w]);
    for (int w = 0; w < 8; w++)
      fprintf(f, "%s,r1_31,%d,%u\n", p.name.c_str(), w, p.r1[w]);
  }
}

int main(int argc, char **argv) {
  std::string romdir;
  std::string outFile;
  std::string scriptFile;
  int model = -1;
  int settleMs = 500;
  int bootMs = 3000;

  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "--model" && i + 1 < argc) {
      std::string m = argv[++i];
      const char *names[] = {"mk2", "st", "mk1", "cm300", "jv880", "scb55", "rlp3237", "sc155", "sc155mk2"};
      model = -1;
      for (int k = 0; k < ROM_SET_COUNT; k++)
        if (m == names[k]) model = k;
      if (model < 0) { fprintf(stderr, "unknown model %s\n", m.c_str()); return 2; }
    } else if (a == "--settle-ms" && i + 1 < argc) {
      settleMs = atoi(argv[++i]);
    } else if (a == "--boot-ms" && i + 1 < argc) {
      bootMs = atoi(argv[++i]);
    } else if (a == "--out" && i + 1 < argc) {
      outFile = argv[++i];
    } else if (a == "--script" && i + 1 < argc) {
      scriptFile = argv[++i];
    } else if (romdir.empty()) {
      romdir = a;
    } else {
      fprintf(stderr, "usage: sc55mon <romdir> [--model m] [--settle-ms n] [--boot-ms n] [--out f] [--script f]\n");
      return 2;
    }
  }
  if (romdir.empty()) {
    fprintf(stderr, "usage: sc55mon <romdir> [--model m] [--settle-ms n] [--boot-ms n] [--out f] [--script f]\n");
    return 2;
  }

  /* pick the ROM set: --model or autodetect like upstream main() */
  if (model < 0) {
    for (int i = 0; i < ROM_SET_COUNT; i++) {
      bool good = true;
      for (int j = 0; j < 5; j++) {
        if (roms[i][j][0] == '\0') continue;
        std::string path = romdir + "/" + roms[i][j];
        FILE *h = Files::utf8_fopen(path.c_str(), "rb");
        if (!h) { good = false; break; }
        fclose(h);
      }
      if (good) { model = i; break; }
    }
    if (model < 0) model = ROM_SET_MK2;
  }
  romset = model;
  fprintf(stderr, "ROM set: %s\n", rs_name[romset]);

  mcu_mk1 = mcu_cm300 = mcu_st = mcu_jv880 = mcu_scb55 = mcu_sc155 = 0;
  switch (romset) {
    case ROM_SET_MK2: break;
    case ROM_SET_SC155MK2: mcu_sc155 = 1; break;
    case ROM_SET_ST: mcu_st = 1; break;
    case ROM_SET_MK1: mcu_mk1 = 1; break;
    case ROM_SET_SC155: mcu_mk1 = 1; mcu_sc155 = 1; break;
    case ROM_SET_CM300: mcu_mk1 = 1; mcu_cm300 = 1; break;
    case ROM_SET_JV880: mcu_jv880 = 1; rom2_mask /= 2; break;
    case ROM_SET_SCB55:
    case ROM_SET_RLP3237: mcu_scb55 = 1; break;
  }

  /* load the ROMs exactly like upstream main() */
  FILE *rf[ROM_SET_N_FILES] = {0};
  bool r_ok = true;
  std::string errors;
  for (int i = 0; i < ROM_SET_N_FILES; i++) {
    if (roms[romset][i][0] == '\0') continue;
    std::string path = romdir + "/" + roms[romset][i];
    rf[i] = Files::utf8_fopen(path.c_str(), "rb");
    bool optional = mcu_jv880 && i >= 4;
    r_ok &= optional || (rf[i] != nullptr);
    if (!rf[i]) {
      if (!errors.empty()) errors += ", ";
      errors += path;
    }
  }
  if (!r_ok) {
    fprintf(stderr, "missing ROM files: %s\n", errors.c_str());
    for (int i = 0; i < ROM_SET_N_FILES; i++) if (rf[i]) fclose(rf[i]);
    return 1;
  }

  memset(&mcu, 0, sizeof(mcu));
  if (fread(rom1, 1, ROM1_SIZE, rf[0]) != ROM1_SIZE) {
    fprintf(stderr, "failed to read ROM1\n"); return 1;
  }
  size_t rom2_read = fread(rom2, 1, ROM2_SIZE, rf[1]);
  if (rom2_read == ROM2_SIZE || rom2_read == ROM2_SIZE / 2)
    rom2_mask = (int)rom2_read - 1;
  else {
    fprintf(stderr, "failed to read ROM2\n"); return 1;
  }

  if (mcu_mk1) {
    load_wave("waverom1", rf[2], waverom1, 0x100000);
    load_wave("waverom2", rf[3], waverom2, 0x100000);
    load_wave("waverom3", rf[4], waverom3, 0x100000);
  } else if (mcu_jv880) {
    load_wave("waverom1", rf[2], waverom1, 0x200000);
    load_wave("waverom2", rf[3], waverom2, 0x200000);
    if (rf[4]) load_wave("waverom_exp", rf[4], waverom_exp, 0x800000);
    else printf("WaveRom EXP not found, skipping it.\n");
    if (rf[5]) load_wave("waverom_card", rf[5], waverom_card, 0x200000);
    else printf("WaveRom PCM not found, skipping it.\n");
  } else {
    load_wave("waverom1", rf[2], waverom1, 0x200000);
    if (rf[3]) load_wave("waverom2/3", rf[3], mcu_scb55 ? waverom3 : waverom2, 0x100000);
    if (rf[4] && fread(sm_rom, 1, ROMSM_SIZE, rf[4]) != ROMSM_SIZE) { fprintf(stderr, "sm_rom\n"); return 1; }
  }
  for (int i = 0; i < ROM_SET_N_FILES; i++) if (rf[i]) fclose(rf[i]);

  /* boot */
  MCU_OpenAudio(0, 4096, 8);
  MCU_Init();
  MCU_PatchROM();
  MCU_Reset();
  SM_Reset();
  PCM_Reset();
  run_ms((uint64_t)bootMs);
  fprintf(stderr, "booted after %d ms (mcu.cycles=%llu)\n", bootMs, (unsigned long long)mcu.cycles);

  std::vector<Preset> presets;
  std::string out = outFile.empty() ? std::string("-") : outFile;

  if (!scriptFile.empty()) {
    FILE *sf = Files::utf8_fopen(scriptFile.c_str(), "rb");
    if (!sf) { fprintf(stderr, "cannot open script %s\n", scriptFile.c_str()); return 1; }
    char line[4096];
    while (fgets(line, sizeof(line), sf)) {
      if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
      char name[256];
      char *tok = strtok(line, " \t\r\n");
      if (!tok) continue;
      snprintf(name, sizeof(name), "%s", tok);
      std::vector<uint8_t> bytes;
      while ((tok = strtok(NULL, " \t\r\n")) != NULL)
        bytes.push_back((uint8_t)strtoul(tok, NULL, 16));
      post_bytes(bytes.data(), bytes.size());
      run_ms((uint64_t)settleMs);
      presets.push_back(snapshot(name));
      fprintf(stderr, "snapshot %s (%d bytes posted)\n", name, (int)bytes.size());
    }
    fclose(sf);
  } else {
    /* GS reset, then reverb macro x chorus macro matrix */
    static const uint8_t gsReset[] = {0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x00, 0x7F, 0x00, 0x41, 0xF7};
    post_bytes(gsReset, sizeof(gsReset));
    run_ms((uint64_t)settleMs);
    presets.push_back(snapshot("boot"));

    for (int rev = 0; rev < 8; rev++) {
      gs_sysex(0x40, 0x01, 0x30, (uint8_t)rev); /* reverb macro */
      run_ms((uint64_t)settleMs);
      for (int ch = 0; ch < 8; ch++) {
        gs_sysex(0x40, 0x01, 0x38, (uint8_t)ch); /* chorus macro */
        run_ms((uint64_t)settleMs);
        char name[32];
        snprintf(name, sizeof(name), "rev%d_ch%d", rev, ch);
        presets.push_back(snapshot(name));
        fprintf(stderr, "snapshot %s\n", name);
      }
    }
  }

  FILE *of = (out == "-") ? stdout : Files::utf8_fopen(out.c_str(), "wb");
  if (!of) { fprintf(stderr, "cannot write %s\n", out.c_str()); return 1; }
  dump(of, presets);
  if (of != stdout) fclose(of);
  fprintf(stderr, "wrote %d snapshots to %s\n", (int)presets.size(), out.c_str());
  return 0;
}
