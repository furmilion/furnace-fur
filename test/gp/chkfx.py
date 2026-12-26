#!/usr/bin/env python3
"""Check a GP fixture render against a baseline render.

Usage: python3 chkfx.py test.wav baseline.wav

PASS when:
  * the two renders DIFFER (the feature under test reached the chip);
  * the test render is bounded (peak < 0.99 FS, RMS < 0.5 FS): nothing
    may blow up for the default effect program.

Typical use (fixtures from mkkeyon.py, all quiet GP voices):
  quiet   - baseline, no send/phase macros
  fx      - instrument Send A/B         vs quiet
  macro   - single-step Ex4 macro [64]  vs quiet (first-step regression)
  phase   - Phase Reset macro [0,1]     vs quiet
"""
import sys, struct, math, wave

def read_wav(path):
  w = wave.open(path, 'rb')
  n = w.getnframes(); ch = w.getnchannels()
  raw = w.readframes(n)
  w.close()
  s = struct.unpack('<%dh' % (n * ch), raw)
  return ch, n, s

def rms(seg):
  if not seg: return 0.0
  return math.sqrt(sum(x * x for x in seg) / len(seg))

def main():
  if len(sys.argv) != 3:
    print(__doc__); return 2
  chA, nA, a = read_wav(sys.argv[1])
  chB, nB, b = read_wav(sys.argv[2])
  if chA != 2 or chB != 2:
    print('want stereo renders'); return 2
  n = min(nA, nB)
  if n < 10000:
    print('renders too short'); return 2
  peak = max(abs(x) for x in a)
  r = rms(a)
  drms = rms([a[i] - b[i] for i in range(0, n, 16)])
  ok = True
  print('test: peak=%d rms=%.1f  (fs=32767)' % (peak, r))
  ok &= peak < 32767 * 0.99
  ok &= r < 32767 * 0.5
  print('test-baseline diff rms=%.1f' % drms)
  ok &= drms > 50.0
  print('CHKFX', 'PASS' if ok else 'FAIL')
  return 0 if ok else 1

if __name__ == '__main__':
  raise SystemExit(main())
