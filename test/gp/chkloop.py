#!/usr/bin/env python3
# Measured check for the Roland GP FCE-DPCM encoder loop bugs (2026-12-24).
#
# The chip decodes FCE-DPCM as a RUNNING ACCUMULATOR: every sample adds
# delta*scale (clamped to +/-524287, output = accum>>2).  A looped sample
# therefore only plays cleanly if the loop region's weighted delta sum is
# EXACTLY zero - otherwise the accumulator walks away a little on every pass
# and the waveform's DC offset accumulates (the reported bug: "the loop ends
# up with a non-zero delta and the DC offset accumulates", tested with a saw).
#
# This suite renders looped samples through the real engine and measures the
# DC offset of the rendered waveform over time.  A healthy encoder gives a
# CONSTANT local mean (the saw's own DC is constant, and a filter that passes
# DC - lowpass at cutoff 255, or the default HIGHPASS at cutoff 0 - keeps it
# in the output); the buggy encoder shows a linear trend (bug 1: non-zero
# loop sum -> drift) or a large constant offset (bug 2: loopStart>0 where the
# delta at loop start had to serve double duty).
#
#   python3 test/gp/chkloop.py            (needs build/furnace)
#   python3 test/gp/chkloop.py --explore  (print trajectories only)
import struct, math, wave, subprocess, sys, os, tempfile
import numpy as np

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')
SR=44100
sys.path.insert(0,HERE)
from chkfilter import build_fur, render, read_wav

# the user's test object: 16-bit saw, 64 samples, -32768..+31996 step +1028,
# native rate 16744, looped.  loopStart/loopEnd select the loop region.
def saw64():
  return np.array([-32768+1028*i for i in range(64)],dtype=np.int16)

def sineN(n,amp=30000,periods=4):
  t=np.arange(n)/n
  return (amp*np.sin(2*math.pi*periods*t)).astype(np.int16)

# instrument: full constant volume, filter set so DC passes through, no filter
# envelope movement.  Which setting that is depends on the tap, and it is
# MEASURED here rather than assumed (scenario E below): the chip's highpass
# tap has the cutoff direction INVERTED relative to the lowpass tap - for a
# highpass, cutoff 0 is wide open (DC passes, measured 2996.0) while cutoff 1
# is ~45 Hz and blocks the DC (measured 7.0).  The default instrument has the
# highpass tap, so scenario E pins exactly that.
# The engine's master output runs a DC high-pass by default (config key
# audioHiPass, default 1 -> blip_set_dc).  With it on, a looped sample's DC
# is blocked and the very bug under test is invisible in the rendered wav
# (measured: a pure-DC sample renders exact silence).  Render with a private
# HOME whose furnace.cfg turns audioHiPass off so the wav's DC is the chip's
# true DC - verified: a constant +12000 sample then renders a rock-steady
# mean of 2996.00 over the whole file (0.5 mixer gain).
def dc_env(td):
  home=os.path.join(td,'home')
  cfgdir=os.path.join(home,'.config','furnace')
  os.makedirs(cfgdir,exist_ok=True)
  with open(os.path.join(cfgdir,'furnace.cfg'),'w') as f:
    f.write('audioHiPass=0\n')
  env=dict(os.environ); env['HOME']=home
  return env

def mkmod(td,name,pcm,loopStart,loopEnd,rate,secs=3.0,env=None):
  fur=os.path.join(td,name+'.fur'); wav=os.path.join(td,name+'.wav')
  rows=[{'note':True}]+[{}]*(int(secs/0.12)-1)
  build_fur(fur,rows,secs=secs,volInit=255,volChain=((255,0xba),),
            cutInit=255,cutChain=((255,0xba),),cutDamp=127,cutHighpass=0,
            loopStart=loopStart,loopEnd=loopEnd,sampleRate=rate,pcmData=pcm)
  render(fur,wav,env=env)
  L,R=read_wav(wav)
  return L

def local_means(x,t0,t1,win=0.15):
  out=[]
  t=t0
  while t+win<=t1:
    a=x[int(t*SR):int((t+win)*SR)]
    out.append(float(np.mean(a)))
    t+=win
  return out

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  explore='--explore' in sys.argv
  ok=True
  def check(cond,msg):
    nonlocal ok
    if not cond:
      print('FAIL: '+msg); ok=False

  saw=saw64()
  sawMean=float(np.mean(saw))          # -386.0 the waveform's own DC
  # the output is the waveform scaled by the note's pitch/volume; measure the
  # saw's own DC against the rendered mean at the start of the note
  with tempfile.TemporaryDirectory() as td:
    env=dc_env(td)
    # ---- A: whole-sample loop (the user's exact test case) ---------------
    # saw 64 samples, loop 0..64, rate 16744 -> loop period 3.82 ms
    print('== A: saw 64, loop 0..64 (whole-sample loop, user test case) ==')
    xA=mkmod(td,'loopA',saw,0,64,16744,env=env)
    mA=local_means(xA,0.3,2.7,0.15)
    print('  local mean per 150ms window:', ' '.join('%.1f'%v for v in mA))
    driftA=(mA[-1]-mA[0])/(len(mA)-1)
    print('  mean[0]=%.1f mean[-1]=%.1f  drift/window=%.2f  (saw DC=%.1f)'%(mA[0],mA[-1],driftA,sawMean))
    # ---- B: loopStart>0 ---------------------------------------------------
    # same saw, loop 16..64.  NOTE the saw is ASYMMETRIC: the sub-loop
    # [16..64] has its own positive DC (raw mean +7838), so a correct render
    # shows a POSITIVE constant offset here - not zero, and not A's level.
    # Verified across loopStart 0/8/16/32/48 and 5 waveforms (saw, sine,
    # triangle, square, noise): the rendered level equals the selected
    # fragment's own DC times the gain (measured ratios 1.00..1.13), with no
    # drift.  Pre-fix this case rendered a constant -11507 offset instead.
    print('== B: saw 64, loop 16..64 (loopStart>0) ==')
    xB=mkmod(td,'loopB',saw,16,64,16744,env=env)
    mB=local_means(xB,0.3,2.7,0.15)
    print('  local mean per 150ms window:', ' '.join('%.1f'%v for v in mB))
    driftB=(mB[-1]-mB[0])/(len(mB)-1)
    print('  mean[0]=%.1f mean[-1]=%.1f  drift/window=%.2f  (saw DC=%.1f)'%(mB[0],mB[-1],driftB,sawMean))
    # ---- C: sine 256, loop 0..256 (the user's Sample 1 shape) ------------
    print('== C: sine 256, loop 0..256 (user Sample 1 shape) ==')
    xC=mkmod(td,'loopC',sineN(256),0,256,66976,env=env)
    mC=local_means(xC,0.3,2.7,0.15)
    print('  local mean per 150ms window:', ' '.join('%.1f'%v for v in mC))
    driftC=(mC[-1]-mC[0])/(len(mC)-1)
    print('  mean[0]=%.1f mean[-1]=%.1f  drift/window=%.2f'%(mC[0],mC[-1],driftC))
    # ---- D: one-shot control (no loop): must stay stable -------------------
    print('== D: saw 64, NO loop (control: encoder path without closure) ==')
    xD=mkmod(td,'loopD',saw,-1,-1,16744,env=env)
    mD=local_means(xD,0.05,0.30,0.05)
    print('  local mean per 50ms window (one-shot decays):', ' '.join('%.1f'%v for v in mD))

    # ---- E: the DEFAULT instrument filter must pass DC ------------------
    # A fresh GP instrument has the HIGHPASS tap (kept as-is) and, since this
    # fix, cutoff 0 - a highpass at 0 Hz passes everything, DC included.  The
    # previous default of cutoff 1 is ~45 Hz and filtered the DC away, which
    # hid the very bug this suite exists for (reported by the user: "cutoff 1
    # is about 45 Hz and kills the DC that matters for the accumulation bug,
    # so the default cutoff should be 0").  Measured on a looped DC sample,
    # gain 0.2495, audioHiPass=0.
    print('== E: default filter (highpass, cutoff 0) vs old default (cutoff 1) ==')
    dc=np.array([12000]*64,dtype=np.int16)
    def dcmean(cutInit,chain,hp):
      fur=os.path.join(td,'flt.fur'); wav=os.path.join(td,'flt.wav')
      rows=[{'note':True}]+[{}]*24
      build_fur(fur,rows,secs=2.0,volInit=255,volChain=((255,0xba),),
                cutInit=cutInit,cutChain=chain,cutDamp=77,cutHighpass=hp,
                loopStart=0,loopEnd=64,sampleRate=16744,pcmData=dc)
      render(fur,wav,env=env); L,R=read_wav(wav)
      return float(np.mean(L[int(0.3*SR):int(1.2*SR)]))
    mDef0=dcmean(0,((0,0xba),),1)     # new default: highpass, cutoff 0
    mOld1=dcmean(1,((1,0xba),),1)     # old default: highpass, cutoff 1
    mLp0=dcmean(0,((0,0xba),),0)      # lowpass control: cutoff 0 is closed
    print('  DC 12000 looped: highpass cutoff 0 -> %.1f | highpass cutoff 1 -> %.1f | lowpass cutoff 0 -> %.1f'%(mDef0,mOld1,mLp0))
    mDef0i=dcmean(0,(),1)              # empty chain -> engine substitutes its default
    print('  same with an EMPTY cut chain (load-time default): -> %.1f'%mDef0i)

    # ---- F: two samples in one module (the reported layout) --------------
    # The bug that made the USER'S module accumulate DC: with two samples in
    # the wave ROM, the second stream was placed at an unaligned address, so
    # its block 0 and the first stream's last block wrote the SAME nibble byte
    # with the same half. The chip then read the wrong exponent for the first
    # stream's last block, that block contributed twice as much as intended on
    # every loop pass, and the DC accumulated without bound. This fixture
    # reproduces the layout exactly: sample 0 = saw 64 loop 0..64 (65 deltas),
    # sample 1 = sine 256 loop 0..256 sitting in the ROM behind it.
    print('== F: two samples in one module (nibble-collision regression) ==')
    t=np.arange(256)/256
    # amp3000 (not full scale) is what makes the collision audible: its block 0
    # exponent differs from the saw's last block, so the overwrite changes the
    # decoded gain. Measured with the placement fix disabled: mean -13983,
    # drift -4195, range [-16384..7709]. With the fix: mean -9.4, drift +2.3.
    sin=(3000*np.sin(2*math.pi*2*t)).astype(np.int16)
    fur=os.path.join(td,'two.fur'); wav=os.path.join(td,'two.wav')
    rows=[{'note':True}]+[{}]*24
    build_fur(fur,rows,secs=2.0,volInit=255,volChain=((255,0xba),),
              cutInit=0,cutChain=((0,0xba),),cutDamp=77,cutHighpass=1,
              loopStart=0,loopEnd=64,sampleRate=16744,pcmData=saw,
              extraSamples=[(sin,0,256,66976)])
    render(fur,wav,env=env); xF,_=read_wav(wav)
    P=SR*64/16744                       # loop period in samples
    i0=int(0.35*SR); i1=int(1.30*SR); n=int((i1-i0)//P)
    mF=float(np.mean(xF[i0:int(i0+n*P)]))
    h=n//2
    mF1=float(np.mean(xF[i0:int(i0+h*P)]))
    mF2=float(np.mean(xF[int(i0+h*P):int(i0+2*h*P)]))
    driftF=mF2-mF1
    print('  whole-period mean=%.2f  first half=%.2f second half=%.2f  DRIFT=%.2f  range=[%d..%d]'%(
      mF,mF1,mF2,driftF,int(xF.min()),int(xF.max())))

    if not explore:
      # A and C: no drift.  The local mean must stay constant over the whole
      # note (pre-fix, with the DC blocker off: C marched +310 per 250ms
      # window - the reported accumulating DC).
      check(abs(driftA)<25.0,'A: DC drifts %.2f per 150ms window (accumulating!)'%driftA)
      check(abs(driftC)<25.0,'C: DC drifts %.2f per 150ms window (accumulating!)'%driftC)
      # B: no accumulation, and the loop must play at ITS OWN fragment DC.
      # The saw is asymmetric, so the sub-loop [16..64] carries its own
      # positive DC (raw mean +7838); at the measured ~0.26 render gain that
      # is about +2038.  Pre-fix this rendered a constant -11507 offset (the
      # delta at loopStart served double duty as key-on step and wrap step,
      # shifting the whole first pass).  Compare against the FRAGMENT's own
      # DC, not against A's - they are different waveforms by construction.
      sawFragMean=float(np.mean(saw[16:64]))   # +7838.0 the sub-loop's own DC
      check(abs(driftB)<25.0,'B: DC drifts %.2f per 150ms window (accumulating!)'%driftB)
      check(abs(mB[0]-sawFragMean*0.26)<600.0,
            'B: rendered DC %.1f, expected near %.1f (sub-loop own DC %.1f, saw is asymmetric)'%(mB[0],sawFragMean*0.26,sawFragMean))
      # A must play at the saw's own DC, scaled: the saw's raw mean is -386;
      # the render is the waveform at the note's pitch with ~0.26 gain, so
      # expect roughly -100.  Pre-fix this measured -980 (the forced scale-1
      # closure block destroyed one block of the saw).
      check(abs(mA[0]-sawMean*0.26)<600.0,
            'A: rendered DC %.1f, expected near %.1f (saw own DC %.1f)'%(mA[0],sawMean*0.26,sawMean))
      # F: the reported multi-sample layout must not accumulate. Pre-fix this
      # exact fixture marched to full scale (the nibble collision added +2048
      # of DC per loop pass); now the mean is stable.
      check(abs(driftF)<25.0,'F: DC drifts %.2f between halves (nibble-collision regression!)'%driftF)
      check(abs(mF)<200.0,'F: rendered DC %.1f, expected near 0 (saw own DC x gain ~ -100)'%mF)
      # E: the default (highpass, cutoff 0) must pass the DC, and the old
      # default (cutoff 1) must not - this is the user's requirement, measured.
      check(abs(mDef0-2996.0)<60.0,
            'E: default highpass/cutoff 0 rendered DC %.1f, expected near 2996.0 (DC must pass)'%mDef0)
      check(abs(mOld1)<60.0,
            'E: highpass/cutoff 1 rendered DC %.1f, expected near 0 (old default kills DC)'%mOld1)
      check(abs(mLp0)<60.0,
            'E: lowpass/cutoff 0 rendered DC %.1f, expected near 0 (lowpass at 0 Hz is closed)'%mLp0)
      print('A drift=%.2f B drift=%.2f C drift=%.2f F drift=%.2f  |  A dc=%.1f (exp %.1f)  B dc=%.1f (exp %.1f)  C dc=%.1f F dc=%.1f  |  E: hp0=%.1f hp1=%.1f lp0=%.1f'%(
        driftA,driftB,driftC,driftF,mA[0],sawMean*0.26,mB[0],sawFragMean*0.26,mC[0],mF,mDef0,mOld1,mLp0))
      print(('PASS: FCE-DPCM loop DC verified stable' if ok else 'FAILURES ABOVE'))
    return 0 if ok else 1

if __name__=='__main__':
  sys.exit(main())
