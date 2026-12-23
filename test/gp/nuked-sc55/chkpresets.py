#!/usr/bin/env python3
"""Stability check for captured SC-55 effect presets (sc55mon dumps).

Loads every snapshot of a dump into the fxsim DSP mirror and runs an
impulse through it: every preset must decay (no blow-up) and stay bounded.
Usage: python3 chkpresets.py dumps/sc55mk1_cpu200_prg200.csv [more.csv ...]
"""
import sys
import csv
import os

sys.path.insert(0, os.path.join(os.path.dirname(__file__), '..'))
from fxsim import Fx  # noqa: E402

def load(path):
    snaps = {}
    with open(path, newline='') as f:
        for row in csv.reader(f):
            if not row or row[0].startswith('#') or row[0] == 'preset':
                continue
            snaps.setdefault(row[0], {})[(row[1], int(row[2]))] = int(row[3])
    return snaps

def make_fx(snap):
    fx = Fx()
    for r in range(4):
        for w in range(16):
            fx.r2[28 + r][w] = snap.get(('r2_%d' % (28 + r), w), 0) & 0xffff
    for w in range(8):
        fx.r1[31][w] = snap.get(('r1_31', w), 0) & 0xfffff
    return fx

def check(name, snap, n=200000):
    fx = make_fx(snap)
    outs = []
    for i in range(n):
        inp = (60000, 30000) if i == 0 else (0, 0)
        mixret, _ = fx.step(inp)
        outs.append(max(abs(v) for v in mixret))
    peak = max(outs)
    late = max(outs[n * 3 // 4:])
    early = max(outs[n // 20:n // 10]) or 1
    ok = peak < 400000 and late < early / 4
    return ok, peak, early, late

def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    worst = 0
    for path in sys.argv[1:]:
        snaps = load(path)
        print('== %s (%d snapshots)' % (path, len(snaps)))
        fails = 0
        for name in sorted(snaps):
            ok, peak, early, late = check(name, snaps[name])
            if not ok:
                fails += 1
                print('  FAIL %-10s peak=%d early=%d late=%d' % (name, peak, early, late))
        print('  %s (%d failures)' % ('CHKPRESETS PASS' if not fails else 'CHKPRESETS FAIL', fails))
        worst |= fails
    return 1 if worst else 0

if __name__ == '__main__':
    raise SystemExit(main())
