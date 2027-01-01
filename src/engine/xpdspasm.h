#ifndef _XPDSPASM_H
#define _XPDSPASM_H

// Assembler for the Roland XP effects DSP (the programmable DSP of the
// SC-88/XV family): source text -> PRAM/CRAM slot arrays (288 slots,
// 256 run per sample frame). The syntax follows the SCSP DSP assembler
// (src/engine/scspdspasm.cpp on the scsp-integration branch): #COEF and
// #ADRS symbol sections, a #PROG statement section, ' comments, and
// automatic alignment NOP insertion for the datapath latch latencies
// (with warnings). Errors are collected per line ("line N: ..."); on
// any error the output arrays are zeroed and steps is 0.

#include <cstdint>
#include <string>
#include <vector>

struct XPDSPAssembly {
  uint32_t pram[288];
  uint16_t cram[288];
  int steps; // program slots (<=256; the frame budget)
  std::vector<std::string> errors;
  std::vector<std::string> warnings;
  XPDSPAssembly():
    pram{},
    cram{},
    steps(0) {}
};

// Assemble `src` into `out`. Returns true if `out.errors` is empty.
bool xpdspAssemble(const std::string& src, XPDSPAssembly& out);

// The example program shipped with the editor: the stereo echo (the
// same program the generated type-1 effect uses, in assembly form).
extern const char* xpDspExampleEcho;

#endif
