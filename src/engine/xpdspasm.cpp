/**
 * Furnace Tracker - multi-system chiptune tracker
 * Copyright (C) 2021-2026 tildearrow and contributors
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License along
 * with this program; if not, write to the Free Software Foundation, Inc.,
 * 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

// Line parser with symbol tables (mirrors the SCSP DSP assembler), then
// a scheduling pass that emits slots and inserts alignment NOPs for the
// XP datapath latencies:
//   - a multiply issued at slot k lands in the multiply latch at k+1
//     (and every primary function 1-C slot issues a multiply, so an
//     unconsumed multiply result is clobbered by the next such slot -
//     the assembler errors instead of silently losing it);
//   - an ERAM read lands in the ERAM latch one slot after its access
//     word (indexed reads: two slots after the read word);
//   - an IRAM load lands in the IRAM latch one slot after the load;
//   - slot stores write the pre-slot accumulator, and ERAM write arms
//     capture it - both are satisfied by statement order (a store
//     statement always lands in a later slot than the acc statement
//     that produced its value).
// No DivEngine dep - pure text -> arrays, unit-testable standalone.

#include "xpdspasm.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <map>
#include <sstream>
#include <string>

namespace {

std::string trim(const std::string& s) {
  size_t a = s.find_first_not_of(" \t\r\n");
  if (a == std::string::npos) return "";
  size_t b = s.find_last_not_of(" \t\r\n");
  return s.substr(a, b - a + 1);
}

std::string toUpper(const std::string& s) {
  std::string r = s;
  for (char& c : r) c = (char)std::toupper((unsigned char)c);
  return r;
}

bool startsWithI(const std::string& s, const char* pre) {
  size_t n = std::string(pre).size();
  if (s.size() < n) return false;
  for (size_t i = 0; i < n; i++) {
    if (std::toupper((unsigned char)s[i]) != std::toupper((unsigned char)pre[i])) return false;
  }
  return true;
}

std::string stripComment(const std::string& s) {
  size_t q = s.find_first_of("';");
  if (q != std::string::npos) return s.substr(0, q);
  return s;
}

// <slot word> = ioCtrl<<25 | eram<<16 | store<<14 | memaddr<<6 | op
uint32_t dspWord(int io, int eram, int store, int memaddr, int op) {
  return ((uint32_t)io << 25) | ((uint32_t)(eram & 0x1ff) << 16) |
    ((uint32_t)(store & 3) << 14) | ((uint32_t)(memaddr & 0xff) << 6) | (uint32_t)(op & 0x3f);
}

// ─── numeric helpers ────────────────────────────────────────────────

// Parse an integer token: decimal (signed), 0x.., or &H... Full token
// must be consumed.
bool parseIntToken(const std::string& tokIn, long long& out) {
  std::string tok = trim(tokIn);
  if (tok.empty()) return false;
  char* end = nullptr;
  long long v;
  if (startsWithI(tok, "&H")) {
    v = std::strtoll(tok.c_str() + 2, &end, 16);
  } else if (tok.size() > 2 && tok[0] == '0' && (tok[1] == 'x' || tok[1] == 'X')) {
    v = std::strtoll(tok.c_str() + 2, &end, 16);
  } else {
    v = std::strtoll(tok.c_str(), &end, 10);
  }
  if (end == tok.c_str() || *end != '\0') return false;
  out = v;
  return true;
}

// CRAM coefficient for a multiply fraction f: the core computes
// sat29(input * sext14(cram) * 2^shift / 8192), so value = f*8192 must
// fit as (mantissa << shift) with mantissa in sext14 range.
bool encodeCoefFrac(double f, uint16_t& out) {
  static const int shifts[4] = {0, 1, 2, 4};
  for (int s = 0; s < 4; s++) {
    long m = std::lround(f * 8192.0 / (double)(1 << shifts[s]));
    if (m >= -8192 && m <= 8191) {
      out = (uint16_t)((s << 14) | (m & 0x3fff));
      return true;
    }
  }
  return false;
}

// CRAM immediate for the primary immediate forms (functions D/E/F):
// sext15 field, optionally shifted left 13 by the top bit.
bool encodeImm(long long v, uint16_t& out) {
  if (v >= -16384 && v <= 16383) {
    out = (uint16_t)(v & 0x7fff);
    return true;
  }
  if ((v & 8191) == 0) {
    long long q = v / 8192;
    if (q >= -16384 && q <= 16383) {
      out = (uint16_t)(0x8000 | (q & 0x7fff));
      return true;
    }
  }
  return false;
}

// ─── symbol tables ──────────────────────────────────────────────────

struct Symbols {
  std::map<std::string, uint16_t> coef; // name -> CRAM word
  std::map<std::string, int> adrs;      // name -> ERAM offset

  Symbols() { coef["ZERO"] = 0; }
};

// A coefficient operand: a #COEF symbol, a fraction (0.5), a percent
// (%50), or a raw coefficient value (&Hxxxx = the integer the
// multiplier uses, i.e. fraction*8192). Returns false + message.
bool parseCoefOperand(const std::string& tokIn, const Symbols& syms, uint16_t& out, std::string& err) {
  std::string tok = trim(tokIn);
  auto it = syms.coef.find(tok);
  if (it != syms.coef.end()) {
    out = it->second;
    return true;
  }
  if (startsWithI(tok, "&H")) {
    long long v;
    if (!parseIntToken(tok, v)) { err = "bad coefficient '" + tok + "'"; return false; }
    if (encodeCoefFrac((double)v / 8192.0, out)) return true;
    err = "coefficient '" + tok + "' out of range";
    return false;
  }
  if (!tok.empty() && tok[0] == '%') {
    char* end = nullptr;
    double pct = std::strtod(tok.c_str() + 1, &end);
    if (end == tok.c_str() + 1 || *end != '\0') { err = "bad coefficient '" + tok + "'"; return false; }
    if (encodeCoefFrac(pct / 100.0, out)) return true;
    err = "coefficient '" + tok + "' out of range";
    return false;
  }
  {
    char* end = nullptr;
    double f = std::strtod(tok.c_str(), &end);
    if (end != tok.c_str() && *end == '\0') {
      if (encodeCoefFrac(f, out)) return true;
      err = "coefficient '" + tok + "' out of range";
      return false;
    }
  }
  err = "undefined coefficient '" + tok + "'";
  return false;
}

// An ERAM offset operand: a #ADRS symbol, a number, &H.., or msNNN.
bool parseAdrsOperand(const std::string& tokIn, const Symbols& syms, int& out, std::string& err) {
  std::string tok = trim(tokIn);
  auto it = syms.adrs.find(tok);
  if (it != syms.adrs.end()) {
    out = it->second;
    return true;
  }
  if (tok.size() >= 2 && (tok[0] == 'm' || tok[0] == 'M') && (tok[1] == 's' || tok[1] == 'S')) {
    char* end = nullptr;
    double ms = std::strtod(tok.c_str() + 2, &end);
    if (end == tok.c_str() + 2 || *end != '\0') { err = "bad address '" + tok + "'"; return false; }
    out = (int)std::lround(44100.0 * (ms / 1000.0)) & 0xffff;
    return true;
  }
  long long v;
  if (parseIntToken(tok, v)) {
    out = (int)(v & 0xffff);
    return true;
  }
  err = "undefined address '" + tok + "'";
  return false;
}

// An #ADRS definition right-hand side: terms joined by '+', each a
// number / &H.. / msNNN / previously defined symbol.
bool parseAdrsRhs(const std::string& rhsIn, const Symbols& syms, int& out, std::string& err) {
  long sum = 0;
  size_t pos = 0;
  bool any = false;
  while (pos <= rhsIn.size()) {
    size_t plus = rhsIn.find('+', pos);
    std::string term = trim(rhsIn.substr(pos, plus == std::string::npos ? std::string::npos : plus - pos));
    if (term.empty()) {
      err = "bad address expression '" + rhsIn + "'";
      return false;
    }
    int v;
    if (!parseAdrsOperand(term, syms, v, err)) return false;
    sum += v;
    any = true;
    if (plus == std::string::npos) break;
    pos = plus + 1;
  }
  if (!any) { err = "empty address"; return false; }
  out = (int)(sum & 0xffff);
  return true;
}

// A memory operand for load/store: a memaddr number, a built-in mixer
// cell name, or p<n> (processing cell, 0x40+n), m<n> (mixer cell, n),
// t<n> (IRAM3 cell, 0xc0+n).
bool parseMemOperand(const std::string& tokIn, int& out, std::string& err) {
  std::string tok = trim(tokIn);
  std::string u = toUpper(tok);
  if (u == "DRYL") { out = 0x40; return true; }
  if (u == "DRYR") { out = 0x41; return true; }
  if (u == "WETL") { out = 0x42; return true; }
  if (u == "WETR") { out = 0x43; return true; }
  if (u.size() >= 2 && (u[0] == 'P' || u[0] == 'M' || u[0] == 'T')) {
    long long n;
    if (parseIntToken(u.substr(1), n) && n >= 0 && n <= 63) {
      out = (u[0] == 'P') ? 0x40 + (int)n : (u[0] == 'M') ? (int)n : 0xc0 + (int)n;
      return true;
    }
  }
  long long v;
  if (parseIntToken(tok, v) && v >= 0 && v <= 255) {
    out = (int)v;
    return true;
  }
  err = "bad memory operand '" + tok + "' (use a memaddr number, p0-p63, m0-m63, t0-t63, dryL/dryR/wetL/wetR)";
  return false;
}

// ─── statements ─────────────────────────────────────────────────────

enum AccRead { AR_ACC = 1, AR_IRAM = 2, AR_MUL = 4, AR_ERAM = 8 };

struct Stmt {
  enum Kind { NOP, LOAD, STORE, STOREERAM, MUL, ACCEXPR, ERAMREAD, ERAMWRITE, ERAMREADIDX, EMIT } kind;
  int line = 0;
  int memaddr = 0;     // LOAD/STORE/STOREERAM
  int mulSrc = 0;      // MUL: 0=fb 1=acc 2=iram 3=eram 4=sera 5=serb
  uint16_t cram = 0;   // MUL coefficient / ACCEXPR immediate
  int fn = 0, mode = 0; // ACCEXPR
  int reads = 0;       // ACCEXPR latch reads (AccRead bits)
  int eramOff = 0;     // ERAMREAD/ERAMWRITE
};

// Parse an accumulator expression (spaces removed, uppercased by the
// caller). Fills fn/mode/cram/reads. err on failure.
bool parseAccExpr(const std::string& exprIn, const Symbols& syms, Stmt& st, std::string& err) {
  std::string e = exprIn;
  e.erase(std::remove_if(e.begin(), e.end(), [](char c){ return c == ' ' || c == '\t'; }), e.end());
  e = toUpper(e);

  auto exact = [&](const char* form, int fn, int mode, int reads) {
    if (e == form) {
      st.fn = fn; st.mode = mode; st.reads = reads; st.cram = 0;
      return true;
    }
    return false;
  };
  if (exact("ACC", 1, 0, AR_ACC)) return true;
  if (exact("IRAM", 4, 0, AR_IRAM)) return true;
  if (exact("MUL", 5, 0, AR_MUL)) return true;
  if (exact("-ACC", 6, 0, AR_ACC)) return true;
  if (exact("ACC+IRAM", 2, 0, AR_ACC | AR_IRAM)) return true;
  if (exact("ACC+MUL", 3, 0, AR_ACC | AR_MUL)) return true;
  if (exact("IRAM-ACC", 7, 0, AR_IRAM | AR_ACC)) return true;
  if (exact("MUL-ACC", 8, 0, AR_MUL | AR_ACC)) return true;
  if (exact("IRAM+MUL", 9, 0, AR_IRAM | AR_MUL)) return true;
  if (exact("MIN(ACC,IRAM)", 10, 0, AR_ACC | AR_IRAM)) return true;
  if (exact("MAX(ACC,IRAM)", 11, 0, AR_ACC | AR_IRAM)) return true;
  if (exact("ACC+MUL>>13", 12, 2, AR_ACC | AR_MUL)) return true;
  if (exact("MUL>>13", 12, 3, AR_MUL)) return true;

  // immediate forms
  struct ImmForm { const char* prefix; int fn, mode, reads; };
  static const ImmForm immForms[] = {
    {"-ACC+", 15, 3, AR_ACC},
    {"ACC+", 15, 0, AR_ACC},
    {"IRAM+", 15, 1, AR_IRAM},
    {"MUL+", 15, 2, AR_MUL},
    {"ACC&", 13, 1, AR_ACC},
    {"ACC|", 13, 2, AR_ACC},
    {"ACC^", 13, 3, AR_ACC},
    {"MIN(ACC,", 14, 0, AR_ACC},
    {"MAX(ACC,", 14, 1, AR_ACC},
  };
  for (const ImmForm& f : immForms) {
    std::string pre = f.prefix;
    if (e.rfind(pre, 0) == 0) {
      std::string rest = e.substr(pre.size());
      bool isMinMax = (f.fn == 14);
      if (isMinMax) {
        if (rest.empty() || rest.back() != ')') break;
        rest = rest.substr(0, rest.size() - 1);
      }
      long long v;
      if (!parseIntToken(rest, v)) {
        err = "bad immediate in '" + exprIn + "'";
        return false;
      }
      uint16_t imm;
      if (!encodeImm(v, imm)) {
        err = "immediate out of range in '" + exprIn + "'";
        return false;
      }
      st.fn = f.fn; st.mode = f.mode; st.reads = f.reads; st.cram = imm;
      return true;
    }
  }
  err = "bad accumulator expression '" + exprIn + "'";
  return false;
}

// ─── assembler core ─────────────────────────────────────────────────

struct Assembler {
  Symbols syms;
  std::vector<Stmt> stmts;
  std::vector<std::string> errors;
  int lineNo = 0;

  void err(const std::string& msg) {
    errors.push_back("line " + std::to_string(lineNo) + ": " + msg);
  }

  void parse(const std::string& text);
  void parseProgLine(const std::string& line);
  bool schedule(XPDSPAssembly& out);
};

void Assembler::parse(const std::string& text) {
  std::string section;
  std::istringstream is(text);
  std::string raw;
  bool ended = false;
  while (!ended && std::getline(is, raw)) {
    lineNo++;
    std::string line = trim(stripComment(raw));
    if (line.empty()) continue;
    std::string u = toUpper(line);
    if (u == "#COEF") { section = "COEF"; continue; }
    if (u == "#ADRS") { section = "ADRS"; continue; }
    if (u == "#PROG") { section = "PROG"; continue; }
    if (u == "#END") { ended = true; break; }
    if (u[0] == '#') {
      err("unknown directive '" + line + "'");
      continue;
    }
    if (section == "COEF" || section == "ADRS") {
      size_t eq = line.find('=');
      if (eq == std::string::npos) {
        err(std::string("bad ") + (section == "COEF" ? "coef" : "adrs") + " line: " + line);
        continue;
      }
      std::string name = trim(line.substr(0, eq));
      std::string rhs = trim(line.substr(eq + 1));
      bool nameOk = !name.empty() && (std::isalpha((unsigned char)name[0]) || name[0] == '_');
      for (char c : name) if (!(std::isalnum((unsigned char)c) || c == '_')) nameOk = false;
      if (!nameOk || rhs.empty()) {
        err(std::string("bad ") + (section == "COEF" ? "coef" : "adrs") + " line: " + line);
        continue;
      }
      if (section == "COEF") {
        if (toUpper(name) == "ZERO") { err("ZERO is a reserved coefficient name"); continue; }
        uint16_t cram;
        std::string e2;
        // a #COEF value may itself reference an earlier coefficient
        if (!parseCoefOperand(rhs, syms, cram, e2)) { err(e2); continue; }
        syms.coef[name] = cram;
      } else {
        int off;
        std::string e2;
        if (!parseAdrsRhs(rhs, syms, off, e2)) { err(e2); continue; }
        syms.adrs[name] = off;
      }
      continue;
    }
    if (section == "PROG") {
      parseProgLine(line);
      continue;
    }
    err("line outside of a #COEF/#ADRS/#PROG section: " + line);
  }
}

void Assembler::parseProgLine(const std::string& line) {
  Stmt st;
  st.line = lineNo;
  std::string u = toUpper(line);
  std::string err2;

  auto restAfter = [&](const char* kw) -> std::string {
    return trim(line.substr(std::string(kw).size()));
  };

  if (u == "NOP") {
    st.kind = Stmt::NOP;
  } else if (startsWithI(line, "STOREERAM")) {
    st.kind = Stmt::STOREERAM;
    if (!parseMemOperand(restAfter("storeeram"), st.memaddr, err2)) { err(err2); return; }
  } else if (startsWithI(line, "STORE")) {
    st.kind = Stmt::STORE;
    if (!parseMemOperand(restAfter("store"), st.memaddr, err2)) { err(err2); return; }
  } else if (startsWithI(line, "LOAD")) {
    st.kind = Stmt::LOAD;
    if (!parseMemOperand(restAfter("load"), st.memaddr, err2)) { err(err2); return; }
  } else if (startsWithI(line, "MUL")) {
    st.kind = Stmt::MUL;
    std::string rest = restAfter("mul");
    size_t comma = rest.find(',');
    if (comma == std::string::npos) { err("mul needs '<src>, <coef>'"); return; }
    std::string src = toUpper(trim(rest.substr(0, comma)));
    std::string coefTok = trim(rest.substr(comma + 1));
    static const std::map<std::string, int> srcMap = {
      {"FB", 0}, {"ACC", 1}, {"IRAM", 2}, {"ERAM", 3}, {"SERA", 4}, {"SERB", 5},
    };
    auto it = srcMap.find(src);
    if (it == srcMap.end()) { err("bad mul source '" + src + "' (use fb/acc/iram/eram/sera/serb)"); return; }
    st.mulSrc = it->second;
    if (!parseCoefOperand(coefTok, syms, st.cram, err2)) { err(err2); return; }
  } else if (startsWithI(line, "ACC")) {
    // acc = <expr>
    size_t eq = line.find('=');
    if (eq == std::string::npos || toUpper(trim(line.substr(0, eq))) != "ACC") {
      err("bad accumulator statement '" + line + "' (use acc = <expr>)");
      return;
    }
    st.kind = Stmt::ACCEXPR;
    if (!parseAccExpr(line.substr(eq + 1), syms, st, err2)) { err(err2); return; }
  } else if (startsWithI(line, "ERAM.READIDX")) {
    st.kind = Stmt::ERAMREADIDX;
  } else if (startsWithI(line, "ERAM.READ")) {
    st.kind = Stmt::ERAMREAD;
    if (!parseAdrsOperand(restAfter("eram.read"), syms, st.eramOff, err2)) { err(err2); return; }
  } else if (startsWithI(line, "ERAM.WRITE")) {
    st.kind = Stmt::ERAMWRITE;
    if (!parseAdrsOperand(restAfter("eram.write"), syms, st.eramOff, err2)) { err(err2); return; }
  } else if (u == "EMIT") {
    st.kind = Stmt::EMIT;
  } else {
    err("unknown statement '" + line + "'");
    return;
  }
  stmts.push_back(st);
}

bool Assembler::schedule(XPDSPAssembly& out) {
  int cur = 0; // current slot
  int readyIram = 0, readyMul = 0, readyEram = 0;
  bool mulLive = false;
  int mulLine = 0;
  int nopCount = 0;
  bool truncated = false;
  bool ok = true;

  auto emitSlot = [&](uint32_t w, uint16_t c) {
    if (cur < 256) {
      out.pram[cur] = w;
      out.cram[cur] = c;
    } else {
      truncated = true;
    }
    cur++;
  };
  auto padUntil = [&](int ready) {
    while (cur < ready) {
      emitSlot(0, 0);
      nopCount++;
    }
  };

  for (const Stmt& st : stmts) {
    switch (st.kind) {
      case Stmt::NOP:
        emitSlot(0, 0);
        break;
      case Stmt::LOAD: {
        int slot = cur;
        emitSlot(dspWord(0, 0, 1, st.memaddr, 0), 0);
        (void)slot;
        readyIram = cur; // usable from the next slot on (cur already advanced)
        break;
      }
      case Stmt::STORE:
        emitSlot(dspWord(0, 0, 3, st.memaddr, 0), 0);
        break;
      case Stmt::STOREERAM:
        emitSlot(dspWord(0, 0, 2, st.memaddr, 0), 0);
        break;
      case Stmt::MUL: {
        if (st.mulSrc == 2) padUntil(readyIram);
        else if (st.mulSrc == 3) padUntil(readyEram);
        if (mulLive) {
          out.warnings.push_back("line " + std::to_string(st.line) +
            ": mul result from line " + std::to_string(mulLine) + " overwritten before use");
        }
        int op;
        if (st.mulSrc == 4) op = (0 << 4) | 12;       // serial A node
        else if (st.mulSrc == 5) op = (1 << 4) | 12;  // serial B node
        else op = (st.mulSrc << 4) | 1;               // fb/acc/iram/eram -> latch input
        emitSlot(dspWord(0, 0, 0, 0, op), st.cram);
        mulLive = true;
        mulLine = st.line;
        readyMul = cur; // result usable from the next slot on
        break;
      }
      case Stmt::ACCEXPR: {
        // latch readiness
        bool readsMul = (st.reads & AR_MUL) != 0;
        if (readsMul && !mulLive) {
          out.errors.push_back("line " + std::to_string(st.line) +
            ": mul latch has no live multiply result (issue one with a mul statement first)");
          ok = false;
        }
        if ((st.reads & AR_IRAM) && cur < readyIram) padUntil(readyIram);
        if ((st.reads & AR_ERAM) && cur < readyEram) padUntil(readyEram);
        if (readsMul && cur < readyMul) padUntil(readyMul);
        // functions 1-C issue a multiply with this slot's coefficient:
        // consuming mul is fine, clobbering a live one is an error,
        // functions D-F never touch the multiplier.
        if (st.fn >= 1 && st.fn <= 12) {
          if (!readsMul && mulLive) {
            out.errors.push_back("line " + std::to_string(st.line) +
              ": this statement clobbers the live mul result from line " + std::to_string(mulLine) +
              " (consume it with acc = ... + mul first)");
            ok = false;
          }
          mulLive = false;
        }
        emitSlot(dspWord(0, 0, 0, 0, (st.mode << 4) | st.fn), st.cram);
        break;
      }
      case Stmt::ERAMREAD: {
        emitSlot(dspWord(0, 0x80 | ((st.eramOff >> 9) & 0x7f), 0, 0, 0), 0);
        emitSlot(dspWord(0, st.eramOff & 0x1ff, 0, 0, 0), 0);
        readyEram = cur; // lands at the start of the next slot on
        break;
      }
      case Stmt::ERAMWRITE: {
        emitSlot(dspWord(0, 0x180 | ((st.eramOff >> 9) & 0x7f), 0, 0, 0), 0);
        emitSlot(dspWord(0, st.eramOff & 0x1ff, 0, 0, 0), 0);
        break;
      }
      case Stmt::ERAMREADIDX: {
        emitSlot(dspWord(0, 0, 0, 0, 0x20), 0);
        readyEram = cur + 1; // latency 2 from the read word
        break;
      }
      case Stmt::EMIT:
        emitSlot(dspWord(1, 0, 0, 0, 0), 0);
        break;
    }
  }

  if (nopCount > 0) {
    out.warnings.push_back("inserted " + std::to_string(nopCount) +
      " alignment NOP slot(s) for datapath latencies");
  }
  if (truncated) {
    out.warnings.push_back("program exceeds the 256-slot frame budget - truncated");
  }
  out.steps = cur < 256 ? cur : 256;
  if (!ok) {
    out.steps = 0;
    return false;
  }
  return true;
}

} // namespace

const char* xpDspExampleEcho = R"XP(
' Stereo echo - the example XP DSP program.
'
' Inputs:  dryL/dryR are IRAM cells 0/1 (the voices' sends A/B),
'          wetL/wetR are cells 2/3 (sends C/D).
' Output:  dry + mix*delayed, written back to cells 0/1 and emitted
'          on bus A (L then R). Each side rings in its own ERAM
'          region: ringL at 0, ringR at &H8000, read back `delay`
'          frames later (eramPos steps back one word per frame).
'
' Try it: pattern effect 30xx = 02 selects this program; raise the
' instruments' Send C/D (or 11xx/12xx) to feed it.

#COEF
fb = 0.49
mix = 1.0

#ADRS
ringL = 0
ringR = &H8000
delay = ms100
readL = ringL + delay
readR = ringR + delay

#PROG
' --- left channel
eram.read readL
load wetL
mul eram, fb
acc = iram + mul
eram.write ringL
mul eram, mix
load dryL
acc = iram + mul
store dryL
' --- right channel
eram.read readR
load wetR
mul eram, fb
acc = iram + mul
eram.write ringR
mul eram, mix
load dryR
acc = iram + mul
store dryR
' --- output
emit
emit

#END
)XP";

bool xpdspAssemble(const std::string& src, XPDSPAssembly& out) {
  out = XPDSPAssembly();
  Assembler a;
  a.parse(src);
  out.errors = a.errors;
  if (!a.errors.empty()) {
    out.steps = 0;
    return false;
  }
  bool ok = a.schedule(out);
  if (!ok) {
    // zero the partial output; warnings collected so far are kept
    uint32_t zeroP[288] = {};
    uint16_t zeroC[288] = {};
    for (int i = 0; i < 288; i++) {
      out.pram[i] = zeroP[i];
      out.cram[i] = zeroC[i];
    }
    out.steps = 0;
    return false;
  }
  return true;
}
