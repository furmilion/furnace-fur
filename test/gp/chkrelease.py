#!/usr/bin/env python3
# Measured check for the GP release envelope / note-off semantics.
#
# The user asked (2026-12-21):
#   «я хочу, чтобы релиз огибающей был только при ===, ноте релиза, а OFF,
#    простой key-off обрезал канал. Также я заметил, что иногда огибающая
#    релиза может издавать щелчки»
#
# In Furnace's pattern note column:
#   OFF  -> disk 180 -> DIV_NOTE_OFF (253) -> DIV_CMD_NOTE_OFF
#   ===  -> disk 181 -> DIV_NOTE_REL (254) -> DIV_CMD_NOTE_OFF_ENV
#   (macro release) -> disk 182 -> DIV_MACRO_REL (255) -> DIV_CMD_ENV_RELEASE
# see src/engine/defines.h:53-55, src/engine/fileOps/fur.cpp:1983-1998 and
# src/engine/playback.cpp:802-855.
#
# This harness renders a note followed by OFF or === and measures
#   * the RMS trajectory after it (does a release envelope actually run,
#     or is the voice cut at once?), and
#   * the sample-to-sample derivative peak around the event (clicks).
#
#   python3 test/gp/chkrelease.py            (needs build/furnace)
#   python3 test/gp/chkrelease.py --explore  (print trajectories only)
import struct, math, wave, subprocess, sys, os
import numpy as np

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')
SR=44100
ROW=0.12          # 6 rows per tick at 50 Hz -> one row lasts 0.12 s
# On DISK in a PATN chunk the note column is encoded differently from the
# in-memory DivPattern values (src/engine/fileOps/fur.cpp:1983-1998 and the
# writer at :2834-2846):
#     disk 180 = OFF   -> DIV_NOTE_OFF (253)  -> DIV_CMD_NOTE_OFF
#     disk 181 = ===   -> DIV_NOTE_REL (254)  -> DIV_CMD_NOTE_OFF_ENV
#     disk 182 = macro release -> DIV_MACRO_REL (255) -> DIV_CMD_ENV_RELEASE
#     disk 183 = raw frequency, < 180 = a real note, >= 184 = empty
NOTE_C4=108       # the note byte chkfilter already uses
NOTE_OFF=180      # "OFF"  in the pattern note column
NOTE_REL=181      # "==="  in the pattern note column (note release)
MACRO_REL=182     # macro release in the pattern note column

def cstr(s):
  return s.encode('utf-8')+b'\x00'

def chunk(cid,body):
  return cid+struct.pack('<I',len(body))+body

def chain_bytes(points,loopStart=255,loopEnd=255):
  if not points:
    return bytes([255,255,0])
  b=bytes([loopStart&255,loopEnd&255,len(points)&0xff])
  for l,r in points:
    b+=bytes([l&255,r&255])
  return b

def build_fur(path, rows, sample='saw', secs=3.0,
              volInit=200, volChain=((200,0xba),),
              relEnable=1, relChain=((0,0xf0),), relLoop=(255,255),
              cutInit=255, cutChain=((255,0xba),),
              cutDamp=127, cutHighpass=0, sendA=0, sendB=0,
              cutMacroWide=False, cutEnvEnable=True, volEnvEnable=True,
              maRaw=None,
              loopStart=-1, loopEnd=-1, sampleRate=SR, pcmData=None,
              relLevelAtEnd=None):
  # rows: list of dicts. 'note' is None, True (a real note), or the raw
  # ON-DISK note byte (180 = OFF, 181 = ===, 182 = macro release).
  # 'fx' is [(id,val),...].
  hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8
  inf2=b''
  for s in ('chkrelease','test','Roland GP','','','','',''):
    inf2+=cstr(s)
  inf2+=struct.pack('<f',440.0)+b'\x01'+struct.pack('<f',1.0)
  inf2+=struct.pack('<HH',28,1)+struct.pack('<HH',0x200,28)+struct.pack('<fff',1.0,0.5,0.0)
  inf2+=struct.pack('<I',0)+b'\x01'
  inf2+=b'\x01'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x02'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x04'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x06'+struct.pack('<I',1)+b'\x00'*4
  inf2+=b'\x07'+struct.pack('<I',1)+b'\x00'*4+b'\x00'
  sng2=struct.pack('<f',50.0)+struct.pack('<BB',1,0)+struct.pack('<HH',32,1)
  sng2+=struct.pack('<BB',4,16)+struct.pack('<HH',150,150)+struct.pack('<B',1)
  for i in range(16): sng2+=struct.pack('<H',6)
  sng2+=cstr('')+cstr('')+b'\x00'*28
  sng2+=bytes([2])*28+bytes([3])*28+bytes([0])*28
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=struct.pack('<I',0)
  flag=cstr('clockSel=0\n')
  def feat(tag,payload): return tag+struct.pack('<H',len(payload))+payload
  # GP feature, v5 (see DivInstrument::writeFeatureGP):
  # ver, volInit, vol chain, relEnable, rel chain, cutInit, cut chain,
  # cutDamp, cutHighpass, sendA, sendB, volEnvEnable, cutEnvEnable
  gpfeat=(bytes([6,volInit&255])+chain_bytes(volChain)+
          bytes([1 if relEnable else 0])+chain_bytes(relChain,relLoop[0],relLoop[1])+
          bytes([cutInit&255])+chain_bytes(cutChain)+
          bytes([cutDamp&255,cutHighpass&1,sendA&255,sendB&255])+
          bytes([1 if volEnvEnable else 0,1 if cutEnvEnable else 0])+
          bytes([1 if cutMacroWide else 0]))
  machunk = (b'MA'+struct.pack('<H',len(maRaw))+maRaw) if maRaw else b'' 
  smfeat=struct.pack('<HBB',0,2,0)
  ins2=struct.pack('<HH',260,0x200)+feat(b'NA',cstr('tone'))+feat(b'SM',smfeat)+feat(b'GP',gpfeat)+machunk+b'EN'
  N=int(SR*secs)
  if pcmData is not None:
    data=np.asarray(pcmData,dtype=np.int16); N=len(data)
  smp2=cstr('pcm')+struct.pack('<III',N,sampleRate,sampleRate)+bytes([16,0,0,0])
  smp2+=struct.pack('<ii',loopStart,loopEnd)
  for i in range(4): smp2+=struct.pack('<I',0xffffffff)
  if pcmData is not None:
    pass
  elif sample=='noise':
    rng=np.random.RandomState(1234)
    data=rng.randint(-20000,20000,N).astype(np.int16)
  elif sample=='click':
    data=np.zeros(N,dtype=np.int16); data[0]=30000
  elif sample=='saw':
    t=np.arange(N)/SR
    data=(15000*(2*((t*220.0)%1.0)-1)).astype(np.int16)
  elif sample=='dc':
    data=np.full(N,12000,dtype=np.int16)
  smp2+=data.tobytes()
  def build_pat(rows,chan):
   pat=b''; n=0
   for spec in rows:
    note=spec.get('note',None); fx=spec.get('fx',[])
    assert len(fx)<=2
    mask=0
    if note is not None: mask|=1
    if n==0: mask|=2|4
    if len(fx)>=1: mask|=8|16
    if len(fx)>=2: mask|=32
    if mask==0:
      pat+=bytes([0]); n+=1; continue
    if mask&32: pat+=bytes([mask,0x0f])
    else: pat+=bytes([mask])
    if mask&1:
      nv=NOTE_C4 if note is True else int(note)
      pat+=bytes([nv&255])
    if mask&2: pat+=bytes([0])
    if mask&4: pat+=bytes([0x80])
    if mask&8: pat+=bytes([fx[0][0]])
    if mask&16: pat+=bytes([fx[0][1]])
    if mask&32:
      if len(fx)>=2: pat+=bytes([fx[1][0],fx[1][1]])
      else: pat+=bytes([0,0])
    n+=1
   return struct.pack('<BBH',0,chan,0)+cstr('')+pat+b'\xff'
  patn=build_pat(rows,2)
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
  patch(find_ptr(b'\x06'+struct.pack('<I',1)),smp2_pos)
  patch(find_ptr(b'\x07'+struct.pack('<I',1)),patn_pos)
  open(path,'wb').write(out)

def render(fur,wav,env=None):
  if os.path.exists(wav): os.remove(wav)
  subprocess.run([FURNACE,'-console','-nostatus','-nocontrols','-audio','pipe',
                  '-output',wav,'-outformat','s16','-loops','1',fur],
                 stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,env=env)
  assert os.path.exists(wav), 'no render'

def read_wav(path):
  w=wave.open(path,'rb'); n=w.getnframes()
  s=np.frombuffer(w.readframes(n),dtype='<i2').astype(np.float64)
  w.close()
  return s[0::2], s[1::2]

def rms(x,t0,t1):
  a=int(t0*SR); b=int(t1*SR)
  if b<=a: return 0.0
  seg=x[a:b]
  if len(seg)==0: return 0.0
  return float(np.sqrt(np.mean(seg*seg)))

def render_case(tag, rows, **kw):
  fur=os.path.join('/tmp','rel_%s.fur'%tag)
  wav=os.path.join('/tmp','rel_%s.wav'%tag)
  build_fur(fur,rows,**kw)
  render(fur,wav)
  L,R=read_wav(wav)
  return L,R

# --- click detector ---------------------------------------------------------
# A click is a discontinuity: the sample-to-sample jump far exceeds what the
# waveform itself does. For a 220 Hz saw the legitimate jump is constant
# (the saw's own reset step) so a release-envelope click shows up as a jump
# clearly LARGER than the saw step, or (on a noise source) as a spike well
# above the local derivative statistics.
def click_scan(x, t0, t1, around=0.004):
  """max |dx| inside [t0,t1] and the 99.9th percentile |dx| of the
     surrounding steady part, so 'how much bigger than normal' is visible."""
  a=int(t0*SR); b=int(t1*SR)
  dx=np.abs(np.diff(x))
  seg=dx[a:b]
  if len(seg)==0: return 0.0,0.0,0.0
  steady=dx[int(0.15*SR):max(int(0.16*SR),a-int(around*SR))]
  ref=float(np.percentile(steady,99.9)) if len(steady)>10 else 0.0
  i=int(np.argmax(seg))
  return float(seg[i]), ref, (a+i)/SR

# ---------------------------------------------------------------------------
# The two things the user asked about, as assertions.
# ---------------------------------------------------------------------------
def sine_pcm(secs,freq=220.0,amp=15000.0):
  N=int(SR*secs); t=np.arange(N)/SR
  return (amp*np.sin(2*math.pi*freq*t)).astype(np.int16)

def steady_peak(seg):
  return float(np.abs(seg[int(0.20*SR):int(0.40*SR)]).max())

def worst_jump(seg):
  d=np.abs(np.diff(seg[int(0.40*SR):int(3.60*SR)]))
  return float(d.max()) if len(d) else 0.0

# tvShape()'s exponential flag, reimplemented so the report can say WHY a rate
# behaves the way it does (src/engine/platform/sound/gp/gp_internal.h:135)
def is_exponential_rate(rate,nfs=1):
  w1=(rate&0xf0)==0
  w2=w1 or (rate&0x10)!=0
  w3=(nfs!=0) and ((rate&0x80)==0 or ((rate&0x40)==0 and ((not w2) or (rate&0x20)==0)))
  return 1 if w3 else 0

def shift_linear(rate):
  return (10-(rate&15))&15

def main():
  explore='--explore' in sys.argv
  ok=True
  def check(cond,msg):
    nonlocal ok
    print(("  [ok]   " if cond else "  [FAIL] ")+msg)
    if not cond: ok=False

  print("GP release envelope / note-off semantics - measured from rendered audio\n")

  # -------------------------------------------------------------------
  print("S1. the release envelope must not click (user: \x22иногда огибающая")
  print("    релиза может издавать щелчки\x22)")
  print("    a 220 Hz sine, amp 15000, volInit 200, OFF at row 4, sweep of ALL")
  print("    256 release rate bytes. A GLITCH is a jump bigger than the signal's")
  print("    own steady peak amplitude - a clean volume cut can never exceed it.")
  pcm=sine_pcm(3.0)
  glitches=[]; worstRatio=0.0; worstRate=-1
  for rate in range(256):
    L,_=render_case('s1_%d'%rate, [{'note':True}]+[{}]*3+[{'note':NOTE_OFF}]+[{}]*14,
                     pcmData=pcm, sampleRate=SR, relChain=((0,rate),), volInit=200)
    seg=L[:int(3.84*SR)]          # the song is 32 rows; -loops 1 renders it twice
    pk=steady_peak(seg); m=worst_jump(seg)
    ratio=(m/pk) if pk else 0.0
    if ratio>1.02: glitches.append((rate,pk,m,ratio))
    if ratio>worstRatio: worstRatio=ratio; worstRate=rate
  print("    rates that glitch: %d of 256   (worst jump/peak ratio %.3f at rate 0x%02X)"%(
        len(glitches),worstRatio,worstRate))
  for r,a,m,q in glitches[:10]:
    print("      rate 0x%02X: peak=%.0f max|dx|=%.0f ratio=%.3f"%(r,a,m,q))
  check(len(glitches)==0,"no release rate byte produces a glitch")

  # the instant / near-instant rates are a clean hard cut, not a glitch
  sus=[r for r in range(256) if is_exponential_rate(r)==0 and shift_linear(r)<=2]
  print("    the %d rates that are linear and near-instant (shiftLinear<=2) are"%len(sus))
  print("    a deliberate hard cut; each must stay within the signal's own peak:")
  bad=[]
  for rate in sus:
    L,_=render_case('s1b_%d'%rate, [{'note':True}]+[{}]*3+[{'note':NOTE_OFF}]+[{}]*14,
                     pcmData=pcm, sampleRate=SR, relChain=((0,rate),), volInit=200)
    seg=L[:int(3.84*SR)]
    pk=steady_peak(seg); m=worst_jump(seg)
    if pk and m/pk>1.02: bad.append((rate,pk,m))
  check(not bad,"every instant-cut rate stays within the signal's own peak amplitude")

  # -------------------------------------------------------------------
  print("")
  print("S2. release envelope ONLY on ===, and OFF hard-cuts the channel")
  print("    (user: \x22я хочу, чтобы релиз огибающей был только при ===, ноте")
  print("     релиза, а OFF, простой key-off обрезал канал\x22)")
  EVROW=4; tEv=EVROW*ROW
  def ev_rows(ev): return [{'note':True}]+[{}]*(EVROW-1)+[{'note':ev}]+[{}]*14
  def tail_ratio(L,ref,dt): return rms(L,tEv+dt,tEv+dt+0.06)/max(ref,1e-9)
  def run(tag,ev,**kw):
    L,_=render_case('s2_'+tag, ev_rows(ev), sample='saw', **kw)
    return L, rms(L,0.20,0.44)
  print("    saw sample, volInit 200, note on row 0, event on row 4 (t=%.2f s),"%tEv)
  print("    relEnable=1 with a slow release chain [(0,0xF0)]:")
  L,ref=run('off_slow',NOTE_OFF,relEnable=1,relChain=((0,0xf0),))
  print("      OFF  : +60ms=%.4f  +500ms=%.4f  +1400ms=%.4f"%(tail_ratio(L,ref,0.0),tail_ratio(L,ref,0.5),tail_ratio(L,ref,1.4)))
  check(tail_ratio(L,ref,0.5)<0.001 and tail_ratio(L,ref,1.4)<0.001,
        "OFF cuts the channel: silent within 500 ms")
  L,ref=run('rel_slow',NOTE_REL,relEnable=1,relChain=((0,0xf0),))
  print("      ===  : +60ms=%.4f  +500ms=%.4f  +1400ms=%.4f"%(tail_ratio(L,ref,0.0),tail_ratio(L,ref,0.5),tail_ratio(L,ref,1.4)))
  check(tail_ratio(L,ref,0.0)>0.5 and tail_ratio(L,ref,1.4)>0.05,
        "=== runs the release envelope: still sounding 1.4 s later")
  check(tail_ratio(L,ref,1.4)<tail_ratio(L,ref,0.0),
        "=== release actually decays over time")
  print("    OFF must cut regardless of the release settings:")
  for tag,kw in (('off_norel',dict(relEnable=0,relChain=())),
                 ('off_fastrel',dict(relEnable=1,relChain=((0,0xba),)))):
    L,ref=run(tag,NOTE_OFF,**kw)
    print("      %-12s +500ms=%.4f"%(tag,tail_ratio(L,ref,0.5)))
    check(tail_ratio(L,ref,0.5)<0.001,"OFF cuts the channel (%s)"%tag)
  print("    === with no release chain configured falls back to a hard cut:")
  L,ref=run('rel_norel',NOTE_REL,relEnable=0,relChain=())
  print("      ===  + relEnable=0 : +500ms=%.4f"%tail_ratio(L,ref,0.5))
  check(tail_ratio(L,ref,0.5)<0.001,"=== with relEnable=0 falls back to a hard cut")

  print("\n"+("PASS: GP release envelope and note-off verified" if ok else "FAIL"))
  return 0 if ok else 1

if __name__=='__main__':
  sys.exit(main())
