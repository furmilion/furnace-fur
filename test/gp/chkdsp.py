#!/usr/bin/env python3
# Measured check for the Roland GP DSP-register tracker effects (19xx/1Axx).
#
#   19xx: select a byte of the DSP effect program's registers (the index map
#         is in src/engine/platform/gp.cpp, writeDspRegByte())
#   1Axx: write the value to that byte
#
# The user asked for raw register access from the pattern ("19xx - слово,
# 1Axx - значение") because a tracker effect carries a single byte while the
# DSP registers are 16-bit, so the index enumerates BYTES, not words:
#
#   00..17 Ram2[28] fxa words 0..11   (even index = bits 7:0, odd = bits 15:8)
#   18..2F Ram2[29] fxb words 0..11
#   30..47 Ram2[30] dac words 0..11
#   48..5F Ram2[31] lfo words 0..11
#   60..68 Ram1[31] chorus line END/LOOP/CUR, 3 bytes each
#   69..FF reserved (no-op)
#
# What is measured here, all from rendered audio (the effects microprogram in
# src/engine/platform/sound/gp/gp_effects.cpp is the reference for what each
# word does):
#
#   * dac word 2 high byte (index 0x35) is the REVERB RETURN gain into the
#     left output: _returns.mix[0] = multi(in, coef>>8)>>5. The chip's
#     multiply is linear in the coefficient, so the reverb tail level must
#     scale LINEARLY with the byte we write. That is a quantitative
#     prediction, and the baseline (no effect) must sit on the same line.
#   * dac word 2 low byte (index 0x34) is the amount fed back into the
#     effect send sums - a different measurable change, proving that the even
#     index really is the low byte and the odd one the high byte.
#   * dac word 9 (index 0x42/0x43) is recomputed by the microprogram on every
#     iteration, so a write to it must NOT survive: the render has to stay
#     bit-identical to the baseline. Same for the reserved indices 0x69..FF.
#   * the latch is chip-wide (the DSP section is shared by all 28 voices), so
#     writing the effect on a different channel must give exactly the same
#     audio as writing it next to the note.
#   * the effects are runtime-only: they are not stored in the module and
#     reset() rewrites the whole effect program from the module's flags, so
#     a 1Axx written late in the first pass must NOT colour the second pass.
#
#   python3 test/gp/chkdsp.py            (needs build/furnace in the repo root)
import struct, math, wave, subprocess, sys, os, tempfile
import numpy as np

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')
SR=44100
sys.path.insert(0,HERE)
from chkfilter import build_fur, read_wav

ROW=0.12          # 6 ticks at hz 50 (chkfilter fixture grid)
FLAGS='clockSel=0\nfxReverbType=8\nfxChorusType=8\nfxReverb=180\n'  # Panning Delay + SD Feedback

def render(fur,wav,loops=1):
  if os.path.exists(wav): os.remove(wav)
  subprocess.run([FURNACE,'-console','-nostatus','-nocontrols','-audio','pipe',
                  '-output',wav,'-outformat','s16','-loops',str(loops),fur],
                 stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
  assert os.path.exists(wav), 'no render: '+fur

def rms_tail(L,R,lo_ms,hi_ms):
  a=int(lo_ms*SR/1000); b=int(hi_ms*SR/1000)
  a=max(a,0); b=min(b,len(L))
  if b<=a: return 0.0
  x=np.asarray(L[a:b],dtype=np.float64); y=np.asarray(R[a:b],dtype=np.float64)
  return float(np.sqrt(np.mean(x*x+y*y)/2.0))

def peak(L):
  return int(max(abs(x) for x in L)) if len(L) else 0

def same_file(p,q):
  return open(p,'rb').read()==open(q,'rb').read()

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  ok=True
  def check(cond,msg):
    nonlocal ok
    if not cond:
      print('FAIL: '+msg); ok=False

  with tempfile.TemporaryDirectory() as td:
    # ---- fixtures -------------------------------------------------------
    def newm(name): return os.path.join(td,name+'.fur'), os.path.join(td,name+'.wav')
    # the click note sits on channel 2 (chkfilter's pattern header); the DSP
    # section is shared by the whole chip, so this is the same as any channel
    def mk(name, rows, extraPats=None, secs=0.5):
      fur,wav=newm(name)
      build_fur(fur,rows,sample='click',secs=secs,
                volInit=255,volChain=((255,0xba),),
                cutInit=255,cutChain=((255,0xfb),),
                cutDamp=127,cutHighpass=0,sendA=255,sendB=0,
                rawFlags=FLAGS,extraPats=extraPats)
      return fur,wav

    # ---- 1: baseline - no DSP effect at all -----------------------------
    fur,wav=mk('base',[{'note':True}]+[{}]*24)
    render(fur,wav); Lb,Rb=read_wav(wav)
    base_tail=rms_tail(Lb,Rb,30,400)
    print('baseline (no DSP effect)     : reverb tail RMS %.2f, click peak %d'%(base_tail,peak(Lb)))
    check(base_tail>1.0,'baseline reverb tail is silent (sendA=255 must feed the reverb)')
    base_fur,base_wav=fur,wav

    # ---- 2: 19xx/1Axx write dac word 2 HIGH byte = reverb return gain ----
    # microprogram: output(r1a[5], r2d[2], 0) -> mix[0] = multi(in, coef>>8)>>5
    # so the tail level must be linear in the byte we write.
    print('19xx 35 / 1Axx vv (dac word 2 high byte = reverb return gain):')
    vals=[0x00,0x10,0x20,0x30,0x40,0x60,0x80]
    meas=[]
    for v in vals:
      fur,wav=mk('w02hi_%02x'%v,[{'note':True,'fx':[(0x19,0x35),(0x1A,v)]}]+[{}]*24)
      render(fur,wav); L,R=read_wav(wav)
      t=rms_tail(L,R,30,400)
      meas.append((v,t))
      print('   write %02X -> tail RMS %8.2f'%(v,t))
    # linearity: tail(v) = k*v + c (the DC-ish part of the tail does not scale)
    xs=np.array([float(v) for v,_ in meas]); ys=np.array([t for _,t in meas])
    A=np.vstack([xs,np.ones_like(xs)]).T
    (k,c),res,_,_=np.linalg.lstsq(A,ys,rcond=None)
    pred=k*xs+c
    rel=float(np.max(np.abs(pred-ys))/max(1e-9,float(np.max(ys))))
    print('   linear fit: tail = %.4f*byte + %.3f  (max relative deviation %.3f)'%(k,c,rel))
    check(k>0.0,'reverb return gain byte must scale the tail UP (slope %.4f)'%k)
    check(rel<0.06,'tail level is not linear in the written byte (deviation %.3f)'%rel)
    # the baseline must sit on that same line at the preset's own value
    if k>0:
      v_base=(base_tail-c)/k
      print('   baseline tail %.2f corresponds to byte %.1f of the preset'%(base_tail,v_base))
      check(-2.0<=v_base<=258.0,'baseline tail %.2f is not on the fitted line (byte %.1f)'%(base_tail,v_base))
    # and it must be clearly different from at least some written values
    check(abs(meas[0][1]-base_tail)>1.0 or abs(meas[-1][1]-base_tail)>1.0,
          'writing the reverb return gain byte changed nothing')
    # The sharpest possible check of the index map: writing the byte the
    # preset ALREADY contains must leave the audio bit-identical to the
    # baseline. Both halves of dac word 2 are verified this way, which pins
    # down "even index = low byte, odd index = high byte" exactly.
    for idx,val,what in ((0x35,0x40,'high'),(0x34,0x00,'low')):
      fur,wav=mk('exact_%02x'%idx,[{'note':True,'fx':[(0x19,idx),(0x1A,val)]}]+[{}]*24)
      render(fur,wav)
      same=same_file(wav,base_wav)
      print('   19xx %02X / 1Axx %02X (%s byte of dac word 2) -> %s'%(
        idx,val,what,'bit-identical to baseline' if same else 'DIFFERS from baseline'))
      check(same,'writing 0x%02X to index 0x%02X should be a no-op (the preset already holds that byte)'%(val,idx))

    # ---- 3: the LOW byte of the same word (index 0x34) does something else -
    print('19xx 34 / 1Axx vv (dac word 2 low byte = send back into the effect bus):')
    low=[]
    for v in (0x00,0x40,0x80):
      fur,wav=mk('w02lo_%02x'%v,[{'note':True,'fx':[(0x19,0x34),(0x1A,v)]}]+[{}]*24)
      render(fur,wav); L,R=read_wav(wav)
      t=rms_tail(L,R,30,400)
      low.append((v,t))
      print('   write %02X -> tail RMS %8.2f'%(v,t))
    check(abs(low[0][1]-low[-1][1])>1.0,'the low byte of dac word 2 changed nothing')
    # low byte and high byte must not be interchangeable
    fur,wav=mk('w02hi_40',[{'note':True,'fx':[(0x19,0x35),(0x1A,0x40)]}]+[{}]*24)
    render(fur,wav); Lh,Rh=read_wav(wav); hi40=rms_tail(Lh,Rh,30,400)
    check(abs(hi40-low[1][1])>1.0,'index 0x34 and 0x35 behave the same - byte order is wrong')

    # ---- 4: dac word 9 is recomputed every iteration -> writes do not stick -
    for idx in (0x42,0x43):
      for v in (0x00,0x7f,0xff):
        fur,wav=mk('vol_%02x_%02x'%(idx,v),[{'note':True,'fx':[(0x19,idx),(0x1A,v)]}]+[{}]*24)
        render(fur,wav)
        if not same_file(wav,base_wav):
          print('   index %02X value %02X -> render DIFFERS from baseline'%(idx,v))
          check(False,'index %02X (dac word 9, recomputed every iteration) changed the audio'%idx)
          break
      else:
        print('   index %02X (dac word 9) -> bit-identical to baseline for all values'%idx)

    # ---- 5: reserved indices are no-ops ----------------------------------
    for idx in (0x69,0x80,0xc0,0xff):
      fur,wav=mk('res_%02x'%idx,[{'note':True,'fx':[(0x19,idx),(0x1A,0x55)]}]+[{}]*24)
      render(fur,wav)
      same=same_file(wav,base_wav)
      print('   index %02X -> %s'%(idx,'bit-identical to baseline' if same else 'DIFFERS'))
      check(same,'reserved index 0x%02X is not a no-op'%idx)

    # ---- 6: the latch is chip-wide - another channel writes the same thing --
    fur,wav=mk('chan2',[{'note':True,'fx':[(0x19,0x35),(0x1A,0x20)]}]+[{}]*24)
    render(fur,wav); La,Ra=read_wav(wav)
    fur,wav=mk('chan5',[{'note':True}]+[{}]*24,
               extraPats=[(5,[{'fx':[(0x19,0x35),(0x1A,0x20)]}]+[{}]*24)])
    render(fur,wav); Lc,Rc=read_wav(wav)
    same=same_file(os.path.join(td,'chan2.wav'),os.path.join(td,'chan5.wav'))
    print('effect on channel 2 vs on channel 5: %s (tail %.2f vs %.2f)'%(
      'bit-identical' if same else 'DIFFERENT',rms_tail(La,Ra,30,400),rms_tail(Lc,Rc,30,400)))
    check(same,'the 19xx latch is not chip-wide: channel 5 differs from channel 2')

    # ---- 7: runtime-only - every pass of the song must sound the same ----
    # The write is placed LATE in the first pass (row 20, t=2.4s, long after
    # the click's reverb tail has died). DivEngine::reset() is NOT called when
    # the song loops (only playSub() resets the dispatches), so without the
    # platform's onSongLoop() the poked byte would leak into the next pass and
    # the module would sound different every time around. All three passes in a
    # multi-loop render must therefore have the SAME reverb tail as the
    # no-write baseline.
    fur,wav=mk('loop',[{'note':True}]+[{}]*19+[{'fx':[(0x19,0x35),(0x1A,0x00)]}]+[{}]*24,secs=0.5)
    render(fur,wav,loops=2); L2,R2=read_wav(wav)
    La=np.asarray(L2,dtype=np.float64); Ra=np.asarray(R2,dtype=np.float64)
    env=np.abs(La)+np.abs(Ra)
    # the click is the loudest transient (the Panning Delay repeats in the
    # right channel are louder than the click itself, so a fixed threshold
    # would latch onto the wrong event - use a fraction of the global peak)
    thr=0.6*float(env.max()); onsets=[]; i=0
    while i<len(env) and len(onsets)<3:
      if env[i]>thr:
        onsets.append(i); i+=int(0.5*SR)
      else:
        i+=1
    check(len(onsets)>=2,'expected at least two clicks in a multi-loop render, found %d'%len(onsets))
    if len(onsets)>=2:
      print('   clicks at %s s (loop period %.4f s)'%(
        ', '.join('%.4f'%(o/SR) for o in onsets),(onsets[1]-onsets[0])/SR))
      tails=[]
      for o in onsets:
        tails.append(rms_tail(list(La),list(Ra),1000.0*o/SR+30,1000.0*o/SR+400))
      print('   reverb tail per pass: %s  (baseline %.3f)'%(
        ', '.join('%.3f'%t for t in tails),base_tail))
      for k,t in enumerate(tails):
        check(abs(t-base_tail)<0.02*base_tail+0.01,
              'pass %d tail %.3f differs from the no-write baseline %.3f - the 1Axx write leaked across the loop'%(
                k+1,t,base_tail))
      check(tails[0]>1.0,'first pass tail is silent - the loop test is inconclusive')
      check(abs(tails[0]-tails[-1])<0.01+0.01*tails[0],
            'first and last pass differ (%.3f vs %.3f)'%(tails[0],tails[-1]))
    # ...and the same module WITHOUT any 19xx/1Axx must also be pass-stable
    fur,wav=mk('loop_ctl',[{'note':True}]+[{}]*24,secs=0.5)
    render(fur,wav,loops=2); Lc,Rc=read_wav(wav)
    Lca=np.asarray(Lc,dtype=np.float64); Rca=np.asarray(Rc,dtype=np.float64)
    env=np.abs(Lca)+np.abs(Rca)
    thr=0.6*float(env.max()); onsets=[]; i=0
    while i<len(env) and len(onsets)<3:
      if env[i]>thr:
        onsets.append(i); i+=int(0.5*SR)
      else:
        i+=1
    if len(onsets)>=2:
      ctl=[rms_tail(list(Lca),list(Rca),1000.0*o/SR+30,1000.0*o/SR+400) for o in onsets]
      print('   control (no DSP effect at all), tails: %s'%(', '.join('%.3f'%t for t in ctl)))
      for t in ctl:
        check(abs(t-base_tail)<0.02*base_tail+0.01,'control pass tail %.3f != baseline %.3f'%(t,base_tail))

    # ---- 8: the same works when the module uses Custom (slider) registers --
    # The preset above is one of three effect-program sources; the write is raw
    # and must work with all of them, and onSongLoop() must restore the bytes
    # the same way. Custom = no fxReverbType/fxChorusType, i.e. the words come
    # from gpFxComputeWords() on the legacy slider values.
    fur,wav=newm('cust_base')
    build_fur(fur,[{'note':True}]+[{}]*24,sample='click',secs=0.5,
              volInit=255,volChain=((255,0xba),),
              cutInit=255,cutChain=((255,0xfb),),cutDamp=127,cutHighpass=0,
              sendA=255,sendB=0,rawFlags='clockSel=0\n')
    render(fur,wav); Lu,Ru=read_wav(wav); cust_base=rms_tail(Lu,Ru,30,400)
    fur,wav=newm('cust_w')
    build_fur(fur,[{'note':True,'fx':[(0x19,0x35),(0x1A,0x00)]}]+[{}]*24,sample='click',secs=0.5,
              volInit=255,volChain=((255,0xba),),
              cutInit=255,cutChain=((255,0xfb),),cutDamp=127,cutHighpass=0,
              sendA=255,sendB=0,rawFlags='clockSel=0\n')
    render(fur,wav); Lv,Rv=read_wav(wav); cust_w=rms_tail(Lv,Rv,30,400)
    print('Custom (slider) mode          : baseline tail %.3f, after 1A00 at index 35 %.3f'%(cust_base,cust_w))
    check(cust_base>1.0,'Custom-mode baseline is silent')
    check(abs(cust_w-cust_base)>1.0,'19xx/1Axx had no effect in Custom (slider) mode')

    # ---- 9: the chorus line registers (60..68) are reachable too -----------
    # Ram1[31] holds the chorus line's three 20-bit ERAM pointers: END at
    # indices 60..62, LOOP at 63..65, CUR at 66..68 (bytes low..high). This
    # needs the chorus actually running, so this fixture sends to bus B only
    # (sendA=0, sendB=255) - with sendB=0 the chorus path is silent and moving
    # its line registers would be inaudible (measured: no change at all).
    #
    # The preset is reverb 8 x chorus 8 = Panning Delay + SD Feedback, whose
    # line words are END=0x03FFB, LOOP=0x03AFB, CUR=0x03AFC (from
    # gp_fx_presets.inc), so writing those exact bytes back must be a no-op
    # while any other value must change the chorus taps.
    def mkch(name, rows):
      fur,wav=newm(name)
      build_fur(fur,rows,sample='click',secs=0.5,
                volInit=255,volChain=((255,0xba),),
                cutInit=255,cutChain=((255,0xfb),),cutDamp=127,cutHighpass=0,
                sendA=0,sendB=255,rawFlags=FLAGS)
      return fur,wav
    cfur,cwav=mkch('chbase',[{'note':True}]+[{}]*24)
    render(cfur,cwav); Lc0,Rc0=read_wav(cwav)
    ch_base=rms_tail(Lc0,Rc0,30,400)
    print('chorus active (sendA=0, sendB=255): baseline tail %.3f'%ch_base)
    check(ch_base>1.0,'the chorus fixture is silent - the line-register test would be meaningless')
    for idx,val,exact,what in (
        (0x64,0x3A,True ,'LOOP middle byte = the preset\'s own 0x3A'),
        (0x64,0x00,False,'LOOP middle byte = 0x00 (breaks the sweep)'),
        (0x67,0x3A,True ,'CUR middle byte = the preset\'s own 0x3A'),
        (0x67,0x10,False,'CUR middle byte = 0x10 (moves the running sweep)'),
        (0x61,0x3F,True ,'END middle byte = the preset\'s own 0x3F'),
        (0x61,0x10,False,'END middle byte = 0x10'),
        (0x63,0xFB,True ,'LOOP low byte = the preset\'s own 0xFB'),
        (0x66,0xFC,True ,'CUR low byte = the preset\'s own 0xFC')):
      fur,wav=mkch('line_%02x_%02x'%(idx,val),[{'note':True,'fx':[(0x19,idx),(0x1A,val)]}]+[{}]*24)
      render(fur,wav); Lx,Rx=read_wav(wav)
      t=rms_tail(Lx,Rx,30,400); same=same_file(wav,cwav)
      print('   19xx %02X / 1Axx %02X (%s) -> tail %8.3f  %s'%(
        idx,val,what,t,'bit-identical' if same else 'differs'))
      if exact:
        check(same,'index 0x%02X value 0x%02X is the preset\'s own byte but the audio changed'%(idx,val))
      else:
        check(not same,'index 0x%02X value 0x%02X should have changed the chorus taps'%(idx,val))

    print(('PASS: GP DSP register effects 19xx/1Axx verified' if ok else 'FAILURES ABOVE'))
  return 0 if ok else 1

if __name__=='__main__':
  sys.exit(main())
