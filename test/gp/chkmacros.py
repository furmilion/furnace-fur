#!/usr/bin/env python3
# Measured check for the Roland GP instrument macros (2026-12-24).
#
# Four macros in the GP instrument's Macros tab:
#
#   Cutoff             (alg, 0..255)  - sets the cutoff level directly, 13xx
#   Resonance          (ex2, 0..127)  - raw TVF damping, 14xx bits 6:0
#   Volume Ramp Speed  (ex6, 0..255)  - Vol1 ramp rate, 17xx
#   Volume Ramp Target (ex7, 0..255)  - Vol1 ramp target, 18xx
#
# Each pair is only in charge while the matching envelope is switched off
# (the "Use envelope" checkbox in the instrument's Roland GP tab): with the
# envelope in use it owns those registers and the macro is ignored. That is
# the semantics the user asked for, and every one of the claims below is
# measured from rendered audio:
#
#   S1  Cutoff macro walks the filter (envelope off)  - ring frequency follows
#   S2  Cutoff macro is IGNORED with the envelope on   - frequency stays put
#   S3  envelope off and no macro: cutoff holds cutInit
#   S4  Resonance macro changes the damping (envelope off)
#   S5  Resonance macro is IGNORED with the envelope on
#   S6  Volume Ramp Target macro sets the volume (envelope off)
#   S7  Volume Ramp Speed + Target make a real ramp, Speed alone does not jump
#   S8  Volume Ramp macros are IGNORED with the volume envelope on
#   S9  a pre-v5 instrument (no flag bytes) loads with both envelopes in
#       use, so a Cutoff macro must not touch it - backward compatibility
#
#   python3 test/gp/chkmacros.py            (needs build/furnace)
import struct, math, wave, subprocess, sys, os, tempfile
import numpy as np

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build/furnace')
SR=44100
ROW=0.12  # 6 ticks at 50 Hz

# macro type codes (DivMacroType in instrument.h)
M_ALG=8    # Cutoff
M_EX2=6    # Resonance
M_EX6=17   # Volume Ramp Speed
M_EX7=18   # Volume Ramp Target

def gp_cut_hz(level):
  # fc = fs*asin(((level+1)>>1)/256)/pi, the same formula as insEdit/gp.cpp
  # and test/gp/filter_freq.cpp (validated against the measured ring there)
  fs=33103.44827586207
  g=((level+1)>>1)/256.0
  if g>1.0: g=1.0
  return fs*math.asin(g)/math.pi

def cstr(s):
  return s.encode('utf-8')+b'\x00'

def chunk(cid,body):
  return cid+struct.pack('<I',len(body))+body

def chain_bytes(points):
  if not points:
    return bytes([255,255,0])
  b=bytes([255,255,len(points)&0xff])
  for l,r in points:
    b+=bytes([l&255,r&255])
  return b

def macro_bytes(mtype,vals,speed=1,delay=0,loop=255,rel=255,mode=0,open_=1):
  # open_ bit1..2 = the macro's sequence/ADSR/LFO type; 1 -> sequence
  mn=min(vals); mx=max(vals)
  if mn>=0 and mx<=255: ws=0; enc=bytes([v&255 for v in vals])
  elif mn>=-128 and mx<=127: ws=64; enc=bytes([v&255 for v in vals])
  elif mn>=-32768 and mx<=32767: ws=128; enc=b''.join(struct.pack('<h',v) for v in vals)
  else: ws=192; enc=b''.join(struct.pack('<i',v) for v in vals)
  return bytes([mtype&31,len(vals)&255,loop&255,rel&255,mode&255,
                 (open_&0x3f)|ws,delay&255,speed&255])+enc

def build_fur(path,rows,sample='noise',secs=2.0,
              volInit=255,volChain=((255,0xba),),
              relEnable=0,relChain=(),
              cutInit=255,cutChain=((255,0xba),),
              cutDamp=127,cutHighpass=0,sendA=0,sendB=0,
              volEnvEnable=1,cutEnvEnable=1,gpVersion=5,
              macros=None,loopStart=-1,loopEnd=-1,sampleRate=SR):
  # rows: list of dicts {'note':bool,'fx':[(id,val),...]}; row 0 carries the
  # note+ins+vol when 'note' is true. missing entries are empty rows.
  # macros: {macro type code: dict(vals=[...], speed=, delay=, loop=, rel=)}
  hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8
  inf2=b''
  for s in ('chkmacros','test','Roland GP','','','','',''):
    inf2+=cstr(s)
  inf2+=struct.pack('<f',440.0)+b'\x01'+struct.pack('<f',1.0)
  inf2+=struct.pack('<HH',28,1)+struct.pack('<HH',0x200,28)+struct.pack('<fff',1.0,0.5,0.0)
  inf2+=struct.pack('<I',0)+b'\x01'
  inf2+=b'\x01'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x02'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x04'+struct.pack('<I',1)+struct.pack('<I',0)
  nSmp=1
  inf2+=b'\x06'+struct.pack('<I',nSmp)+b'\x00'*4*nSmp
  nPat=1
  inf2+=b'\x07'+struct.pack('<I',nPat)+b'\x00'*4*nPat+b'\x00'
  sng2=struct.pack('<f',50.0)+struct.pack('<BB',1,0)+struct.pack('<HH',32,1)
  sng2+=struct.pack('<BB',4,16)+struct.pack('<HH',150,150)+struct.pack('<B',1)
  for i in range(16): sng2+=struct.pack('<H',6)
  sng2+=cstr('')+cstr('')+b'\x00'*28
  sng2+=bytes([2])*28+bytes([3])*28+bytes([0])*28  # effectCols=2
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=struct.pack('<I',0)
  flag=cstr('clockSel=0\n')
  def feat(tag,payload): return tag+struct.pack('<H',len(payload))+payload
  gpfeat=bytes([gpVersion,volInit&255])+chain_bytes(volChain)+ \
         bytes([relEnable&1])+chain_bytes(relChain)+ \
         bytes([cutInit&255])+chain_bytes(cutChain)+ \
         bytes([cutDamp&255,cutHighpass&1,sendA&255,sendB&255])
  if gpVersion>=5:
    gpfeat+=bytes([volEnvEnable&1,cutEnvEnable&1])
  # the MA feature chunk: u16 header length (8), then each macro with a
  # non-zero length, then the 0xFF "stop reading" code (see writeFeatureMA)
  mabody=struct.pack('<H',8)
  if macros:
    for mtype in sorted(macros):
      d=macros[mtype]
      if not d.get('vals'): continue
      mabody+=macro_bytes(mtype,d['vals'],d.get('speed',1),d.get('delay',0),
                          d.get('loop',255),d.get('rel',255),d.get('mode',0),d.get('open',1))
  mabody+=bytes([255])
  ins2=struct.pack('<HH',260,0x200)+feat(b'NA',cstr('tone'))+ \
       feat(b'SM',struct.pack('<HBB',0,2,0))+feat(b'GP',gpfeat)+feat(b'MA',mabody)+b'EN'
  N=int(SR*secs)
  data=np.zeros(N,dtype=np.int16)
  if sample=='noise':
    rng=np.random.RandomState(1234)
    data[:]=rng.randint(-20000,20000,N).astype(np.int16)
  elif sample=='saw':
    t=np.arange(N)/SR
    data[:]=(15000*(2*((t*220.0)%1.0)-1)).astype(np.int16)
  elif sample=='click':
    data[0]=30000
  smp2=cstr(sample)+struct.pack('<III',N,sampleRate,sampleRate)+bytes([16,0,0,0])
  smp2+=struct.pack('<ii',loopStart,loopEnd)
  for i in range(4): smp2+=struct.pack('<I',0xffffffff)
  smp2+=data.tobytes()
  NOTE=108
  def build_pat(rows,chan):
    pat=b''; n=0
    for spec in rows:
      note=spec.get('note',False); fx=spec.get('fx',[])
      assert len(fx)<=2
      mask=0; b=b''
      if note: mask|=1
      if n==0: mask|=2|4
      if len(fx)>=1: mask|=8|16
      if len(fx)>=2: mask|=32
      if mask==0:
        pat+=bytes([0]); n+=1; continue
      if mask&32: pat+=bytes([mask,0x0f])
      else: pat+=bytes([mask])
      if mask&1: pat+=bytes([NOTE])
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
  patch(find_ptr(b'\x06'+struct.pack('<I',nSmp)),smp2_pos)
  patch(find_ptr(b'\x07'+struct.pack('<I',nPat)),patn_pos)
  open(path,'wb').write(out)

def render(fur,wav):
  if os.path.exists(wav): os.remove(wav)
  subprocess.run([FURNACE,'-console','-nostatus','-nocontrols','-audio','pipe',
                  '-output',wav,'-outformat','s16','-loops','1',fur],
                 stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
  assert os.path.exists(wav), 'no render'

def read_wav(path):
  w=wave.open(path,'rb'); n=w.getnframes()
  s=np.frombuffer(w.readframes(n),dtype='<i2').astype(np.float64)
  w.close()
  return s[0::2], s[1::2]

def rms(x,t0,t1):
  a=x[int(t0*SR):int(t1*SR)]
  if len(a)==0: return 0.0
  return float(np.sqrt(np.mean(a*a)))

def peak_freq(x,t0,t1,fmin=100.0,fmax=9000.0):
  a=x[int(t0*SR):int(t1*SR)]
  if len(a)<64: return 0.0,0.0
  sp=np.abs(np.fft.rfft(a*np.hanning(len(a))))**2
  fr=np.fft.rfftfreq(len(a),1.0/SR)
  sel=(fr>=fmin)&(fr<=fmax)
  if not sel.any() or sp[sel].sum()<=0: return 0.0,0.0
  i=np.argmax(sp[sel])
  f=fr[sel][i]; p=sp[sel][i]
  med=float(np.median(sp[sel]))+1e-9
  return float(f), float(p/med)

def ring_hz(x,t0,t1):
  # ring frequency from zero crossings (parabolic fit), the same method as
  # test/gp/filter_freq.cpp. Used with a CLICK source: after the click the
  # input is silent, so the self-oscillating filter rings freely at its own
  # cutoff frequency and nothing else pollutes the measurement.
  a=x[int(t0*SR):int(t1*SR)]
  if len(a)<64: return -1.0
  a=a-a.mean()
  c=[]
  for i in range(1,len(a)):
    if a[i-1]<0.0<=a[i]:
      c.append(i-1.0+a[i-1]/(a[i-1]-a[i]))
  if len(c)<3: return -1.0
  return SR/((c[-1]-c[0])/(len(c)-1))

class Mod:
  def __init__(self,td,name,**kw):
    self.fur=os.path.join(td,name+'.fur'); self.wav=os.path.join(td,name+'.wav')
    self.rows=kw.pop('rows'); build_fur(self.fur,self.rows,**kw)
    render(self.fur,self.wav); self.L,self.R=read_wav(self.wav)

# three windows, one per macro step (speed 25 ticks = 0.5 s each)
W=[(0.05,0.45),(0.55,0.95),(1.05,1.45)]

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  ok=True
  def check(cond,msg):
    nonlocal ok
    if not cond:
      print('FAIL: '+msg); ok=False
  NOTE=[{'note':True}]
  # ringing filter: damping 0 + lowpass => a self-oscillation exactly at the
  # cutoff. Measured against the theory in test/gp/filter_freq.cpp: with a
  # click source the zero-crossing ring frequency matches gp_cut_hz(level)
  # to 0.01% (level 64 -> 1320.6 Hz measured vs 1320.6 Hz predicted).
  OSC=dict(cutDamp=0,cutHighpass=0,volInit=255,volChain=((255,0xba),))
  # one window per macro step: speed 25 ticks at 50 Hz = 0.5 s each, so
  # the three values of a 3-step macro are live in [0,0.5) [0.5,1.0) [1.0,1.5).
  # The click is at t=0, so the ring is already established at 0.08 s.
  W=[(0.08,0.45),(0.58,0.95),(1.08,1.45)]

  with tempfile.TemporaryDirectory() as td:
    def M(name,**kw): return Mod(td,name,**kw)
    def rings(m):
      return [ring_hz(m.L,t0,t1) for t0,t1 in W]

    # ---- S1: Cutoff macro walks the filter, envelope OFF ----------------
    print('== S1: Cutoff macro 64/128/192, cutoff envelope OFF (Use envelope off) ==')
    mac={M_ALG:dict(vals=[64,128,192],speed=25)}
    m=M('s1',rows=NOTE,sample='click',cutInit=255,cutEnvEnable=0,macros=mac,**OSC)
    exp=[gp_cut_hz(v) for v in (64,128,192)]
    got=rings(m)
    print('  expected %.1f / %.1f / %.1f Hz   measured %.1f / %.1f / %.1f Hz'%
          (exp[0],exp[1],exp[2],got[0],got[1],got[2]))
    check(all(abs(g-e)/e<0.03 for g,e in zip(got,exp)),
          'S1: the Cutoff macro must move the filter to each value')

    # ---- S2: Cutoff macro IGNORED with the envelope ON -------------------
    print('== S2: same Cutoff macro, cutoff envelope ON (chain holds 255) ==')
    m=M('s2',rows=NOTE,sample='click',cutInit=255,cutChain=((255,0xba),),cutEnvEnable=1,macros=mac,**OSC)
    got=rings(m); expf=gp_cut_hz(255)
    print('  expected %.1f Hz throughout   measured %.1f / %.1f / %.1f Hz'%(expf,got[0],got[1],got[2]))
    check(all(abs(g-expf)/expf<0.03 for g in got),
          'S2: with the envelope on the Cutoff macro must be ignored')

    # ---- S3: envelope OFF and no macro -> cutoff holds cutInit -----------
    print('== S3: cutoff envelope OFF, no Cutoff macro, cutInit 128 ==')
    m=M('s3',rows=NOTE,sample='click',cutInit=128,cutEnvEnable=0,**OSC)
    got=rings(m); expf=gp_cut_hz(128)
    print('  expected %.1f Hz throughout   measured %.1f / %.1f / %.1f Hz'%(expf,got[0],got[1],got[2]))
    check(all(abs(g-expf)/expf<0.03 for g in got),
          'S3: with the envelope off the cutoff must hold cutInit')

    # ---- S4: Resonance macro changes the damping, envelope OFF ----------
    # Measured: with damping 0 the click leaves a sustained ring (RMS ~1800);
    # with damping >= 32 it is fully damped before the window (RMS ~0).
    print('== S4: Resonance macro 0/64/127, cutoff envelope OFF ==')
    mac={M_EX2:dict(vals=[0,64,127],speed=25)}
    m=M('s4',rows=NOTE,sample='click',cutInit=128,cutEnvEnable=0,macros=mac,**OSC)
    got=[rms(m.L,t0,t1) for t0,t1 in W]
    print('  damp 0   -> ring RMS %9.2f   (ring %.1f Hz)'%(got[0],ring_hz(m.L,*W[0])))
    print('  damp 64  -> ring RMS %9.2f'%got[1])
    print('  damp 127 -> ring RMS %9.2f'%got[2])
    check(got[0]>100.0,'S4: with damping 0 the filter must ring after the click')
    check(got[2]<got[0]*0.05,'S4: the Resonance macro must damp the ring away')

    # ---- S5: Resonance macro IGNORED with the envelope ON ----------------
    print('== S5: same Resonance macro, cutoff envelope ON (cutDamp 0) ==')
    m=M('s5',rows=NOTE,sample='click',cutInit=128,cutChain=((128,0xba),),cutEnvEnable=1,macros=mac,**OSC)
    got=[rms(m.L,t0,t1) for t0,t1 in W]
    print('  ring RMS over the three steps: %.2f / %.2f / %.2f'%tuple(got))
    check(all(g>100.0 for g in got),
          'S5: with the envelope on the Resonance macro must be ignored (still ringing)')

    # ---- S6: Volume Ramp Target macro sets the volume --------------------
    # Measured: the saw's RMS is strictly proportional to the volume level
    # (volInit 255/128/64/32/16 -> 2124/1066/533/266/133).
    print('== S6: Volume Ramp Target macro 255/64/16, volume envelope OFF ==')
    mac={M_EX7:dict(vals=[255,64,16],speed=25)}
    m=M('s6',rows=NOTE,sample='saw',volInit=255,volEnvEnable=0,macros=mac,
        cutInit=255,cutChain=((255,0xba),),cutDamp=127,cutHighpass=0)
    got=[rms(m.L,t0,t1) for t0,t1 in W]
    print('  RMS %.2f / %.2f / %.2f'%tuple(got))
    check(got[0]>got[1]*2.5 and got[1]>got[2]*2.5,
          'S6: the Volume Ramp Target macro must set the volume level')

    # ---- S7: Volume Ramp Speed + Target make a real ramp -----------------
    print('== S7: Volume Ramp Speed + Volume Ramp Target, volume envelope OFF ==')
    # volInit 0 (silent), target macro 255 from tick 0, speed macro slow vs instant
    base=dict(rows=NOTE,sample='saw',volInit=0,volEnvEnable=0,
              cutInit=255,cutChain=((255,0xba),),cutDamp=127,cutHighpass=0)
    # measured ramp speeds for this exact setup (RMS in 0.2 s slices, volInit 0
    # -> target 255): 0xBA lands at once (2124), 0xD0 427->2017, 0xE0 120->1127,
    # 0xF0 61->670, 0xFF 31->366, and 0x00 freezes the ramp entirely (silence,
    # the chip's "hold" rate - see test/gp/probe_svfhold.cpp).
    mSlow=M('s7_slow',macros={M_EX7:dict(vals=[255],loop=0,speed=1),
                              M_EX6:dict(vals=[0xFF],loop=0,speed=1)},**base)
    mFast=M('s7_fast',macros={M_EX7:dict(vals=[255],loop=0,speed=1),
                              M_EX6:dict(vals=[0xBA],loop=0,speed=1)},**base)
    mFrozen=M('s7_frozen',macros={M_EX7:dict(vals=[255],loop=0,speed=1),
                                  M_EX6:dict(vals=[0x00],loop=0,speed=1)},**base)
    rSlow=[rms(mSlow.L,t0,t1) for t0,t1 in W]
    rFast=[rms(mFast.L,t0,t1) for t0,t1 in W]
    rFrozen=[rms(mFrozen.L,t0,t1) for t0,t1 in W]
    print('  slow   (0xFF) RMS %.2f / %.2f / %.2f'%tuple(rSlow))
    print('  inst   (0xBA) RMS %.2f / %.2f / %.2f'%tuple(rFast))
    print('  frozen (0x00) RMS %.2f / %.2f / %.2f'%tuple(rFrozen))
    check(rSlow[0]<rSlow[2]*0.6,
          'S7: with a slow Volume Ramp Speed the volume must still be rising')
    check(rFast[0]>rSlow[0]*10,
          'S7: with the instant speed the level must land at once')
    check(max(rFrozen)<1.0,
          'S7: rate 0x00 must freeze the ramp (the chip hold rate)')
    # and with no Speed macro the Target macro sets the level directly
    mOnly=M('s7_targetonly',macros={M_EX7:dict(vals=[255],loop=0,speed=1)},**base)
    rOnly=[rms(mOnly.L,t0,t1) for t0,t1 in W]
    print('  target only   RMS %.2f / %.2f / %.2f'%tuple(rOnly))
    check(abs(rOnly[0]-rFast[0])<=max(1.0,rFast[0]*0.05),
          'S7: without a Speed macro the target must land directly (like 18xx idle)')

    # ---- S8: Volume Ramp macros IGNORED with the volume envelope ON -----
    print('== S8: Volume Ramp Target macro, volume envelope ON (holds 200) ==')
    mac={M_EX7:dict(vals=[16,255,16],speed=25)}
    kw=dict(rows=NOTE,sample='saw',volInit=200,volChain=((200,0xba),),volEnvEnable=1,
            cutInit=255,cutChain=((255,0xba),),cutDamp=127,cutHighpass=0)
    mA=M('s8_env',macros=mac,**kw)
    mB=M('s8_nomac',**kw)
    rA=[rms(mA.L,t0,t1) for t0,t1 in W]; rB=[rms(mB.L,t0,t1) for t0,t1 in W]
    print('  with macro    RMS %.2f / %.2f / %.2f'%tuple(rA))
    print('  without macro RMS %.2f / %.2f / %.2f'%tuple(rB))
    check(all(abs(a-b)<=max(1.0,b*0.02) for a,b in zip(rA,rB)),
          'S8: with the volume envelope on the Volume Ramp macros must be ignored')

    # ---- S9: pre-v5 instrument keeps both envelopes in use --------------
    print('== S9: v4 instrument (no flag bytes) + Cutoff macro -> must be ignored ==')
    m=M('s9',rows=NOTE,sample='click',cutInit=255,cutChain=((255,0xba),),
        cutEnvEnable=0,volEnvEnable=0,gpVersion=4,
        macros={M_ALG:dict(vals=[64,128,192],speed=25)},**OSC)
    got=rings(m); expf=gp_cut_hz(255)
    print('  expected %.1f Hz throughout (envelope still in use)   measured %.1f / %.1f / %.1f Hz'%
          (expf,got[0],got[1],got[2]))
    check(all(abs(g-expf)/expf<0.03 for g in got),
          'S9: an old module must keep its envelope and ignore the macro')

  print()
  print(('PASS: GP instrument macros (Cutoff, Resonance, Volume Ramp Speed/Target) verified'
         if ok else 'FAILURES ABOVE'))
  return 0 if ok else 1

if __name__=='__main__':
  sys.exit(main())
