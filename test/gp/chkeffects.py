#!/usr/bin/env python3
# Impulse-response check for the Roland GP tracker effects (2026-12-23).
#
#   11xx: Set reverb send level (00 to FF)   (Send A, like SC-55 CC91)
#   12xx: Set chorus send level (00 to FF)   (Send B, like SC-55 CC93)
#
# The effect-column commands must drive the same send registers as the
# instrument's Send A/B sliders and the Ex4/Ex5 macros, and they must work
# on the same row as a note (note-on used to reset the sends from the
# instrument, which would have clobbered a same-row effect) and persist
# across notes (like the SC-55's CC91/CC93, which are part-level
# controllers, not per-tone settings).
#
# Everything is measured from the rendered click's impulse response - the
# effect presets are the ones validated in chkirs.py:
#   * Panning Delay (GS reverb macro 7): repeats alternate L/R at ~108ms
#   * SD Feedback (GS chorus macro 7): 4 taps at ~22/60/84/122ms
#
#   python3 test/gp/chkeffects.py    (needs build/furnace in the repo root)
import struct, math, wave, subprocess, sys, os, tempfile

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')

sys.path.insert(0,HERE)
from chkirs import build_fur as _build_fur_base, cstr, chunk

# chkirs.build_fur with an optional effect column on row 0.
# fx=(id,val): mask 0x1f = note+ins+vol+effect+effect-value
# two=True: a second note (no effect) on row 8 -> the effect must persist.
def build_fur(path, revType, chType, sendA=255, sendB=0, revLevel=180,
              fx=None, two=False, fx2=None):
  hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8
  inf2=b''
  for s in ('chkeffects','test','Roland GP','','','','',''):
    inf2+=cstr(s)
  inf2+=struct.pack('<f',440.0)+b'\x01'+struct.pack('<f',1.0)
  inf2+=struct.pack('<HH',28,1)+struct.pack('<HH',0x200,28)+struct.pack('<fff',1.0,0.5,0.0)
  inf2+=struct.pack('<I',0)+b'\x01'
  inf2+=b'\x01'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x02'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x04'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x06'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x07'+struct.pack('<I',1)+struct.pack('<I',0)+b'\x00'
  sng2=struct.pack('<f',50.0)+struct.pack('<BB',1,0)+struct.pack('<HH',32,1)
  sng2+=struct.pack('<BB',4,16)+struct.pack('<HH',150,150)+struct.pack('<B',1)
  for i in range(16): sng2+=struct.pack('<H',6)
  sng2+=cstr('')+cstr('')+b'\x00'*28
  sng2+=bytes([1])*28+bytes([3])*28+bytes([0])*28
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=struct.pack('<I',0)
  flag=cstr('clockSel=0\nfxReverbType=%d\nfxChorusType=%d\nfxReverb=%d\n'%(revType,chType,revLevel))
  NOTE=108; N=64; RATE=44100
  def feat(tag,payload): return tag+struct.pack('<H',len(payload))+payload
  def chain(level,rate): return bytes([255,255,1,level,rate])
  gpfeat=bytes([4,255])+chain(255,0xba)+bytes([0])+chain(0,0x40)+ \
         bytes([255])+chain(255,0xfb)+bytes([127,0,sendA,sendB])
  smfeat=struct.pack('<HBB',0,2,0)
  ins2=struct.pack('<HH',260,0x200)+feat(b'NA',cstr('click'))+feat(b'SM',smfeat)+feat(b'GP',gpfeat)+b'EN'
  smp2=cstr('click')+struct.pack('<III',N,RATE,RATE)+bytes([16,0,0,0])
  smp2+=struct.pack('<ii',-1,-1)
  for i in range(4): smp2+=struct.pack('<I',0xffffffff)
  data=bytearray(N*2); struct.pack_into('<h',data,0,30000)
  smp2+=bytes(data)
  # pattern rows: [note,ins,vol] or [note,ins,vol,fx,fxval]
  rows=b''
  if fx is None:
    rows+=bytes([7,NOTE,0,0x80])
  else:
    rows+=bytes([0x1f,NOTE,0,0x80,fx[0],fx[1]])
  if two:
    rows+=bytes([128|5])            # 7 empty rows (rows 1..7)
    if fx2 is None:
      rows+=bytes([7,NOTE,0,0x80])  # second note on row 8, no effect
    else:
      rows+=bytes([0x1f,NOTE,0,0x80,fx2[0],fx2[1]])  # second note + effect
  patn=struct.pack('<BBH',0,2,0)+cstr('')+rows+b'\xff'
  out=bytearray(hdr)
  inf2_pos=len(out); out+=chunk(b'INF2',inf2)
  sng2_pos=len(out); out+=chunk(b'SNG2',sng2)
  flag_pos=len(out); out+=chunk(b'FLAG',flag)
  ins2_pos=len(out); out+=chunk(b'INS2',ins2)
  smp2_pos=len(out); out+=chunk(b'SMP2',smp2)
  patn_pos=len(out); out+=chunk(b'PATN',patn)
  body=bytes(out[inf2_pos+8:inf2_pos+8+len(inf2)])
  def find_ptr(marks):
    i=body.find(marks); assert i>=0; return i+1+4
  def patch(off,pos): struct.pack_into('<I',out,inf2_pos+8+off,pos)
  patch(find_ptr(b'\x01\x01\x00\x00\x00'),sng2_pos)
  patch(find_ptr(b'\x02\x01\x00\x00\x00'),flag_pos)
  patch(find_ptr(b'\x04\x01\x00\x00\x00'),ins2_pos)
  patch(find_ptr(b'\x06\x01\x00\x00\x00'),smp2_pos)
  patch(find_ptr(b'\x07\x01\x00\x00\x00'),patn_pos)
  open(path,'wb').write(out)

def render(fur,wav):
  if os.path.exists(wav): os.remove(wav)
  subprocess.run([FURNACE,'-console','-nostatus','-nocontrols','-audio','pipe',
                  '-output',wav,'-outformat','s16','-loops','1',fur],
                 stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
  assert os.path.exists(wav), 'no render'

def read_wav(path):
  w=wave.open(path,'rb'); n=w.getnframes()
  s=struct.unpack('<%dh'%(n*2),w.readframes(n)); w.close()
  return [s[i*2] for i in range(n)], [s[i*2+1] for i in range(n)]

SR=44100

def env(L,R,i0,n):
  win=int(0.002*SR)
  eL=eR=0
  for i in range(i0,min(i0+win,len(L))):
    eL=max(eL,abs(L[i])); eR=max(eR,abs(R[i]))
  return eL,eR

def onsets(L,R,thr=5000,gap_s=0.3):
  # direct clicks only: the click sample is far louder (30000) than any
  # echo (<2000 in these presets), so a high threshold separates them
  win=int(0.002*SR); out=[]; i=0; last=-10**9
  while i+win<len(L):
    eL,eR=env(L,R,i,win)
    if eL>thr or eR>thr:
      t=i/SR
      if t-last>gap_s:
        out.append(i); last=t
      i+=win
    else:
      i+=win
  return out

def echo_level(L,R,onset_ms,lo_ms,hi_ms):
  # max envelope in [onset+lo, onset+hi]
  i0=int((onset_ms+lo_ms)*SR/1000); i1=int((onset_ms+hi_ms)*SR/1000)
  mL=mR=0; win=int(0.002*SR)
  i=i0
  while i<i1 and i+win<len(L):
    eL,eR=env(L,R,i,win)
    mL=max(mL,eL); mR=max(mR,eR)
    i+=win
  return mL,mR

def impulse_response(fur,wav,dur=1.3):
  render(fur,wav)
  L,R=read_wav(wav)
  thr=150
  i0=next((i for i,v in enumerate(L) if abs(v)>thr),0)
  win=int(0.002*SR)
  dL=math.sqrt(sum(x*x for x in L[i0:i0+win])/win)
  dR=math.sqrt(sum(x*x for x in R[i0:i0+win])/win)
  panR=dR/dL if dL>0 else 1.0
  taps=[]; i=i0
  while i+win<len(L) and (i-i0)<int(dur*SR):
    eL=math.sqrt(sum(x*x for x in L[i:i+win])/win)
    eR=math.sqrt(sum(x*x for x in R[i:i+win])/win)
    if eL>thr or eR>thr:
      tms=1000.0*(i-i0)/SR
      if not taps or tms-taps[-1][0]>4.0:
        taps.append([tms,eL,eR])
      else:
        taps[-1][1]=max(taps[-1][1],eL); taps[-1][2]=max(taps[-1][2],eR)
    i+=win
  return L,R,panR,taps

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  with tempfile.TemporaryDirectory() as td:
    ok=True
    def newm(name): return os.path.join(td,name+'.fur'), os.path.join(td,name+'.wav')

    # ---- 1: sanity - no effect, instrument sendA=0 -> no reverb echoes ----
    fur,wav=newm('base0')
    build_fur(fur,8,8,sendA=0,sendB=0,fx=None)
    L,R,panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('no effect, sendA=0        : %d echo(s)'%len(echoes))
    if echoes:
      print('FAIL: baseline has echoes: %s'%echoes); ok=False

    # ---- 2: 11FF on the note row (instrument sendA=0) -> echoes appear ----
    fur,wav=newm('rev_on')
    build_fur(fur,8,8,sendA=0,sendB=0,fx=(0x11,0xFF))
    L,R,panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('effect 11FF on note row   : %d echo(s): %s'%(len(echoes),
          ', '.join('%.1fms L=%.0f R=%.0f'%(t[0],t[1],t[2]) for t in echoes)))
    if len(echoes)<2:
      print('FAIL: 11FF must turn the reverb send on (expected Panning Delay repeats)'); ok=False
    else:
      # Panning Delay: the repeats must alternate between L and R
      alt=True
      for t,eL,eR in echoes[:3]:
        ratio=eR/eL if eL>0 else 99
        if 0.7*panR<=ratio<=1.4*panR:
          alt=False
      if not alt:
        print('FAIL: 11FF repeats are not panned like the Panning Delay preset'); ok=False

    # ---- 3: 1100 on the note row (instrument sendA=255) -> echoes gone ----
    fur,wav=newm('rev_off')
    build_fur(fur,8,8,sendA=255,sendB=0,fx=(0x11,0x00))
    L,R,panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('effect 1100 on note row   : %d echo(s)'%len(echoes))
    if echoes:
      print('FAIL: 1100 must kill the reverb send (instrument default overridden): %s'%echoes); ok=False

    # ---- 4: full byte range - 1180 gives about half the 11FF echo --------
    fur,wav=newm('rev_mid')
    build_fur(fur,8,8,sendA=0,sendB=0,fx=(0x11,0x80))
    L,Rm,panR,tapsm=impulse_response(fur,wav)
    em=[t for t in tapsm if t[0]>4.0]
    fur,wav=newm('rev_max')
    build_fur(fur,8,8,sendA=0,sendB=0,fx=(0x11,0xFF))
    L,Rx,panR,tapsx=impulse_response(fur,wav)
    ex=[t for t in tapsx if t[0]>4.0]
    if em and ex:
      a=max(max(t[1],t[2]) for t in em[:3]); b=max(max(t[1],t[2]) for t in ex[:3])
      ratio=b/a if a>0 else 99
      print('1180 vs 11FF echo peaks  : %.0f vs %.0f (ratio %.2f)'%(a,b,ratio))
      if not (1.4<=ratio<=2.8):
        print('FAIL: 1180 echo should be about half of 11FF (ratio 1.4..2.8)'); ok=False
    else:
      print('FAIL: 1180/11FF echo comparison missing events'); ok=False

    # ---- 5: persistence - 11FF on the first note, second note bare -------
    # Three two-note modules (notes on row 0 and row 8, click at ~0.96s):
    #   a) 11FF on the FIRST note only -> the send must persist to note 2
    #   b) 11FF on BOTH notes          -> positive control (echo at note 2)
    #   c) no effect anywhere          -> negative control (no echo at note 2)
    def second_note_echo(name,fx1,fx2):
      fur,wav=newm(name)
      build_fur(fur,8,8,sendA=0,sendB=0,fx=fx1,two=True,fx2=fx2)
      render(fur,wav); L,R=read_wav(wav)
      ons=onsets(L,R)
      # the song loops in the render (32 rows = 3.84s per pass); use the
      # first two direct clicks, which are note 1 and note 2 of pass 1
      assert len(ons)>=2, '%s: expected >=2 direct clicks, got %s'%(name,['%.3fs'%(i/SR) for i in ons])
      assert 0.8<=ons[1]/SR<=1.1, '%s: second click at %.3fs, expected ~0.96s'%(name,ons[1]/SR)
      return echo_level(L,R,ons[1]*1000.0/SR,80,140)
    ea=second_note_echo('persist_a',(0x11,0xFF),None)
    eb=second_note_echo('persist_b',(0x11,0xFF),(0x11,0xFF))
    ec=second_note_echo('persist_c',None,None)
    print('echo after note2: 11FF@1st=%s 11FF@both=%s none=%s'%(ea,eb,ec))
    if max(eb)<200:
      print('FAIL: positive control has no echo at note 2'); ok=False
    if max(ec)>100:
      print('FAIL: negative control has an echo at note 2 (%s)'%ec); ok=False
    if not (0.5*max(eb)<=max(ea)<=2.0*max(eb)):
      print('FAIL: 11FF on the first note must persist to the second note (%s vs %s)'%(ea,eb)); ok=False

    # ---- 6: 12FF on the note row (instrument sendB=0) -> chorus taps ------
    fur,wav=newm('cho_on')
    build_fur(fur,0,8,sendA=0,sendB=0,revLevel=0,fx=(0x12,0xFF))
    L,R,panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('effect 12FF on note row   : %d event(s): %s'%(len(echoes),
          ', '.join('%.1fms L=%.0f R=%.0f'%(t[0],t[1],t[2]) for t in echoes[:6])))
    if len(echoes)<3:
      print('FAIL: 12FF must turn the chorus send on (expected SD Feedback taps)'); ok=False

    # ---- 7: 1200 on the note row (instrument sendB=255) -> chorus gone ----
    fur,wav=newm('cho_off')
    build_fur(fur,0,8,sendA=0,sendB=255,revLevel=0,fx=(0x12,0x00))
    L,R,panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('effect 1200 on note row   : %d event(s)'%len(echoes))
    if echoes:
      print('FAIL: 1200 must kill the chorus send (instrument default overridden): %s'%echoes); ok=False

    print('PASS: GP send effects 11xx/12xx verified' if ok else 'FAIL')
    return 0 if ok else 1

if __name__=='__main__':
  raise SystemExit(main())
