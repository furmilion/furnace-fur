// Standalone unit tests for the XP DSP assembler (src/engine/xpdspasm.cpp).
// Built via -DBUILD_TESTS=ON (target xpdspasm_test). Pure text->arrays.

#include "../../src/engine/xpdspasm.h"

#include <cstdio>
#include <cstring>
#include <string>

static int fails = 0;

static void check(const char* name, bool ok, const std::string& detail = "") {
  if (ok) {
    std::printf("PASS %s %s\n", name, detail.c_str());
  } else {
    std::printf("FAIL %s %s\n", name, detail.c_str());
    fails++;
  }
}

static bool hasWarning(const XPDSPAssembly& a, const char* needle) {
  for (const std::string& w : a.warnings) {
    if (w.find(needle) != std::string::npos) return true;
  }
  return false;
}

static std::string firstError(const XPDSPAssembly& a) {
  return a.errors.empty() ? std::string("(none)") : a.errors[0];
}

int main() {
  // the shipped echo example assembles clean: 24 slots, no warnings
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble(xpDspExampleEcho, a);
    check("example echo assembles", ok && a.errors.empty(), firstError(a));
    check("example echo steps", a.steps == 24 && a.warnings.empty(),
          "steps=" + std::to_string(a.steps) + " warnings=" + std::to_string(a.warnings.size()));
    // emit slots are the last two, ioCtrl=1
    check("example echo emits", a.pram[22] == (1u << 25) && a.pram[23] == (1u << 25));
    // first ERAM read: delay ms100 = 4410 frames; hi7 = 4410>>9 = 8, arm-read bit7
    check("example echo read offset", a.pram[0] == (uint32_t)((0x80 | 8) << 16),
          "pram0=" + std::to_string(a.pram[0]));
    check("example echo read low", (a.pram[1] >> 16) == (4410 & 0x1ff));
    // fb coefficient slot (mul eram, fb): 0.49 -> round(0.49*8192)=4014 shift 0
    check("example echo fb coeff", a.cram[3] == 4014, "cram=" + std::to_string(a.cram[3]));
    // mix coefficient slot: 1.0 -> value 8192 = 4096<<1
    check("example echo mix coeff", a.cram[7] == ((1 << 14) | 4096), "cram=" + std::to_string(a.cram[7]));
    // left output store: slot 10, store=3 memaddr=0x40
    check("example echo store", a.pram[10] == (uint32_t)((3 << 14) | (0x40 << 6)));
    // right ring write arm: slot 16, eram = 0x180 | (0x8000>>9 & 0x7f)=0x180|64
    check("example echo ringR arm", ((a.pram[16] >> 16) & 0x1ff) == (0x180 | 64),
          "eram=" + std::to_string((a.pram[16] >> 16) & 0x1ff));
  }

  // coefficient forms: percent, fraction, &H raw, negative fraction
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble(
      "#COEF\n"
      "half = %50\n"
      "neg = -0.25\n"
      "raw = &H1000\n"
      "#PROG\n"
      "mul eram, half\n"
      "mul eram, neg\n"
      "mul eram, raw\n", a);
    check("coef forms assemble", ok, firstError(a));
    check("coef percent 50", a.cram[0] == 4096, std::to_string(a.cram[0]));
    check("coef negative", a.cram[1] == (uint16_t)(-2048 & 0x3fff), std::to_string(a.cram[1]));
    check("coef raw &H1000", a.cram[2] == 4096, std::to_string(a.cram[2])); // 0x1000/8192 = 0.5 -> 4096<<0
  }

  // scheduling: indexed read (latency 2) then mul needs an alignment NOP
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble("#PROG\neram.readidx\nmul eram, %100\n", a);
    check("readidx schedule assembles", ok, firstError(a));
    check("readidx inserts NOP", a.steps == 3 && a.pram[1] == 0 && hasWarning(a, "alignment NOP"),
          "steps=" + std::to_string(a.steps));
  }

  // mul clobber is an error, with the line of the victim multiply
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble("#PROG\nmul eram, %50\nacc = iram\n", a);
    check("mul clobber rejected", !ok && a.steps == 0 && !a.errors.empty(), firstError(a));
    check("mul clobber names line", firstError(a).find("line 3") != std::string::npos &&
          firstError(a).find("line 2") != std::string::npos, firstError(a));
  }

  // reading mul without issuing one is an error
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble("#PROG\nacc = iram + mul\n", a);
    check("mul read without issue rejected", !ok, firstError(a));
  }

  // fn>=13 statements do not clobber a live mul
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble(
      "#PROG\n"
      "mul eram, %50\n"
      "acc = acc & 255\n"
      "acc = iram + mul\n", a);
    check("logic ops preserve mul", ok, firstError(a));
  }

  // error cases
  {
    XPDSPAssembly a;
    check("unknown statement", !xpdspAssemble("#PROG\nfrobnicate\n", a));
    check("undefined coef", !xpdspAssemble("#PROG\nmul eram, nosuch\n", a));
    check("undefined adrs", !xpdspAssemble("#ADRS\nx = nosuch\n", a));
    check("outside section", !xpdspAssemble("nop\n", a));
    check("bad immediate", !xpdspAssemble("#PROG\nacc = acc + 100000\n", a));
    check("unknown directive", !xpdspAssemble("#WAT\n", a));
    check("bad mem operand", !xpdspAssemble("#PROG\nload zzz9\n", a));
    check("bad expr", !xpdspAssemble("#PROG\nacc = iram * 2\n", a));
  }

  // truncation at the 256-slot frame budget, with a warning
  {
    std::string src = "#PROG\n";
    for (int i = 0; i < 300; i++) src += "nop\n";
    XPDSPAssembly a;
    bool ok = xpdspAssemble(src, a);
    check("truncation", ok && a.steps == 256 && hasWarning(a, "truncated"),
          "steps=" + std::to_string(a.steps));
  }

  // immediates: small, shifted-large, and logic mask forms
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble(
      "#PROG\n"
      "acc = acc + 12345\n"
      "acc = acc + 819200\n"
      "acc = acc & 255\n", a);
    check("immediates assemble", ok, firstError(a));
    check("imm small", a.cram[0] == 12345, std::to_string(a.cram[0]));
    check("imm shifted", a.cram[1] == (uint16_t)(0x8000 | 100), std::to_string(a.cram[1]));
    // fn13 mode1 (AND): op = (1<<4)|13 = 0x1d
    check("imm logic op", (a.pram[2] & 0x3f) == 0x1d);
  }

  // case-insensitive mnemonics/registers, symbols case-sensitive
  {
    XPDSPAssembly a;
    bool ok = xpdspAssemble("#prog\nLoAd WETL\nACC = IrAm\n", a);
    check("case-insensitive", ok, firstError(a));
    XPDSPAssembly b;
    check("symbol case matters", !xpdspAssemble("#COEF\nFb = 0.5\n#PROG\nmul eram, fb\n", b));
  }

  std::printf("\n%s\n", fails ? "FAILURES" : "ALL PASS");
  return fails ? 1 : 0;
}
