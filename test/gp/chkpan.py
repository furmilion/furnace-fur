#!/usr/bin/env python3
# Per-ear RMS check for the GP pan-macro fixtures (mkkeyon.py pan).
#
#   python3 chkpan.py panLR.wav [t0 t1]
#
# The pan macros are 0..255 per ear (full-byte pan registers): panL macro 64
# means gain 64/128=0.5 on the left ear, panR macro 255 means gain ~2.0 on
# the right, so rms(R)/rms(L) should come out ~4. The old 0..127 macro
# mapping put both ears at full scale (ratio ~1).
import sys, struct, wave, math

def main():
  path=sys.argv[1]
  t0=float(sys.argv[2]) if len(sys.argv)>2 else 1.0
  t1=float(sys.argv[3]) if len(sys.argv)>3 else 3.0
  w=wave.open(path,'rb')
  if w.getnchannels()!=2:
    raise SystemExit('want stereo wav')
  rate=w.getframerate()
  w.setpos(int(t0*rate))
  n=int((t1-t0)*rate)
  frames=w.readframes(n)
  w.close()
  sl=sr=0
  for i in range(0,len(frames),4):
    l,r=struct.unpack_from('<hh',frames,i)
    sl+=l*l; sr+=r*r
  nsamp=len(frames)//4
  rl=math.sqrt(sl/nsamp); rr=math.sqrt(sr/nsamp)
  ratio=rr/rl if rl>0 else float('inf')
  print('window %.2f-%.2fs rmsL=%.1f rmsR=%.1f R/L=%.3f'%(t0,t1,rl,rr,ratio))
  # panLR fixture: expect ratio ~4.0 (left 0.5, right ~1.98)
  ok=3.5<=ratio<=4.5
  print('PASS' if ok else 'FAIL (expected R/L 3.5..4.5)')
  sys.exit(0 if ok else 1)

if __name__=='__main__':
  main()
