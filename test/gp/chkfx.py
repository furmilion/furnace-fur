#!/usr/bin/env python3
"""Check the GP DSP effects hook-up (test/gp).

Usage: python3 chkfx.py fx.wav smoke.wav

fx.wav   = render of a fixture with Send A/B = 255 (mkkeyon.py fx)
smoke.wav = render with sends off (mkkeyon.py smoke)

PASS when:
  * the two renders differ (the sends reach the DSP and it processes them);
  * the fx render is bounded (peak < 0.99 FS, RMS < 0.5 FS): the reverb
    feedbacks must not blow up for the default effect program.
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
  # difference energy in 0.5s windows
  win = 33103
  diffs = []
  for k in range(0, n - win, win):
    d = [a[i] - b[i] for i in range(k, k + win)]
    diffs.append(rms(d))
  drms = rms([a[i] - b[i] for i in range(0, n, 16)])
  ok = True
  print('fx: peak=%d rms=%.1f  (fs=32767)' % (peak, r))
  ok &= peak < 32767 * 0.99
  ok &= r < 32767 * 0.5
  print('fx-smoke diff rms=%.1f  windowed: %s' % (drms, ' '.join('%.0f' % d for d in diffs)))
  ok &= drms > 50.0
  print('CHKFX', 'PASS' if ok else 'FAIL')
  return 0 if ok else 1

if __name__ == '__main__':
  raise SystemExit(main())
