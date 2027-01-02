#!/usr/bin/env python3
# Measured check for the Roland GP filter/volume tracker effects (2026-12-24).
#
#   13xx: Set filter cutoff level (00 to FF)      -> TVfCutoffLevel = xx<<7
#   14xx: Set filter damping (bits 6:0) and type (bit 7) -> Control
#   15xx: Set filter ramp speed                   -> TVfCutoff rate byte
#   16xx: Set filter ramp target                  -> TVfCutoff target byte
#   17xx: Set volume ramp speed (Vol1 envelope)   -> TVfVolume1 rate byte
#   18xx: Set volume ramp target (Vol1 envelope)  -> TVfVolume1 target byte
#   1Bxx/1Cxx: Filter cutoff slide up/down        -> level +- xx per tick
#
# Semantics under test (chosen by the user):
#   * 13xx sets the cutoff directly and stops any running sweep.
#   * 14xx is raw damping (0 = self-oscillation, 127 = heavy damping, like
#     the instrument's Damping slider) plus the lowpass/highpass tap bit.
#   * 16xx changes the target of a RUNNING ramp (the instrument's cutoff
#     envelope, an armed or a manual sweep) and sets the cutoff directly
#     when no ramp is running. 15xx sets the ramp speed and arms the ramp
#     from idle so the next 16xx sweeps instead of jumping.
#   * 17xx/18xx mirror 15xx/16xx for the Vol1 volume envelope.
#   * Every effect lasts until the next note: key-on re-applies the
#     instrument's filter and envelopes.
#
# Everything is measured from rendered noise/click samples (spectral
# energy per time window, RMS trajectories, peak frequencies).
#
#   python3 test/gp/chkfilter.py            (needs build/furnace)
#   python3 test/gp/chkfilter.py --explore  (print trajectories only)
import struct, math, wave, subprocess, sys, os, tempfile
import numpy as np

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')
SR=44100
ROW=0.12  # 6 ticks at hz 50

# approximate TVF cutoff for a level byte (same formula as insEdit/gp.cpp
# and test/gp/filter_freq.cpp): fc = fs*asin(((level+1)>>1)/256)/pi
def gp_cut_hz(level):
  fs=33103.44827586207
  g=((level+1)>>1)/256.0
  if g>1.0: g=1.0
  return fs*math.asin(g)/math.pi

def cstr(s):
  return s.encode('utf-8')+b'\x00'

def chunk(cid,body):
  return cid+struct.pack('<I',len(body))+body

def chain_bytes(points):
  # points: list of (level,rate); empty list -> no stages
  if not points:
    return bytes([255,255,0])
  b=bytes([255,255,len(points)&0xff])
  for l,r in points:
    b+=bytes([l&255,r&255])
  return b

def build_fur(path, rows, sample='noise', secs=2.0,
              volInit=200, volChain=((255,0xba),),
              cutInit=255, cutChain=(),
              cutDamp=127, cutHighpass=0, sendA=0, sendB=0,
              loopStart=-1, loopEnd=-1, sampleRate=SR, pcmData=None,
              gpRaw=None, smRaw=None, extraSamples=None,
              rawFlags=None, extraPats=None):
  # rows: list of dicts {'note':bool,'fx':[(id,val),...]}; row 0 carries the
  # note+ins+vol when 'note' is true. missing entries are empty rows.
  hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8
  inf2=b''
  for s in ('chkfilter','test','Roland GP','','','','',''):
    inf2+=cstr(s)
  inf2+=struct.pack('<f',440.0)+b'\x01'+struct.pack('<f',1.0)
  inf2+=struct.pack('<HH',28,1)+struct.pack('<HH',0x200,28)+struct.pack('<fff',1.0,0.5,0.0)
  inf2+=struct.pack('<I',0)+b'\x01'
  inf2+=b'\x01'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x02'+struct.pack('<I',1)+struct.pack('<I',0)
  inf2+=b'\x04'+struct.pack('<I',1)+struct.pack('<I',0)
  nSmp=1+(len(extraSamples) if extraSamples else 0)
  inf2+=b'\x06'+struct.pack('<I',nSmp)+b'\x00'*4*nSmp
  nPat=1+(len(extraPats) if extraPats else 0)
  inf2+=b'\x07'+struct.pack('<I',nPat)+b'\x00'*4*nPat+b'\x00'
  sng2=struct.pack('<f',50.0)+struct.pack('<BB',1,0)+struct.pack('<HH',32,1)
  sng2+=struct.pack('<BB',4,16)+struct.pack('<HH',150,150)+struct.pack('<B',1)
  for i in range(16): sng2+=struct.pack('<H',6)
  sng2+=cstr('')+cstr('')+b'\x00'*28
  sng2+=bytes([2])*28+bytes([3])*28+bytes([0])*28  # effectCols=2
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=cstr('')
  for i in range(28): sng2+=struct.pack('<I',0)
  flag=cstr(rawFlags if rawFlags is not None else 'clockSel=0\n')
  def feat(tag,payload): return tag+struct.pack('<H',len(payload))+payload
  gpfeat=bytes([4,volInit&255])+chain_bytes(volChain)+bytes([0])+chain_bytes(())+ \
         bytes([cutInit&255])+chain_bytes(cutChain)+ \
         bytes([cutDamp&255,cutHighpass&1,sendA&255,sendB&255])
  if gpRaw is not None: gpfeat=bytes(gpRaw)
  smfeat=struct.pack('<HBB',0,2,0) if smRaw is None else bytes(smRaw)
  ins2=struct.pack('<HH',260,0x200)+feat(b'NA',cstr('tone'))+feat(b'SM',smfeat)+feat(b'GP',gpfeat)+b'EN'
  N=int(SR*secs)
  if pcmData is not None:
    data=np.asarray(pcmData,dtype=np.int16); N=len(data)
    smp2=cstr('pcm')+struct.pack('<III',N,sampleRate,sampleRate)+bytes([16,0,0,0])
  else:
    data=np.zeros(N,dtype=np.int16)
    smp2=cstr(sample)+struct.pack('<III',N,sampleRate,sampleRate)+bytes([16,0,0,0])
  smp2+=struct.pack('<ii',loopStart,loopEnd)
  for i in range(4): smp2+=struct.pack('<I',0xffffffff)
  if pcmData is not None:
    pass
  elif sample=='noise':
    rng=np.random.RandomState(1234)
    data[:]=rng.randint(-20000,20000,N).astype(np.int16)
  elif sample=='click':
    data[0]=30000
  elif sample=='saw':
    t=np.arange(N)/SR
    data[:]=(15000*(2*((t*220.0)%1.0)-1)).astype(np.int16)
  smp2+=data.tobytes()
  # extraSamples: list of (pcm ndarray, loopStart, loopEnd, sampleRate) appended
  # as further SMP2 chunks - used to reproduce multi-sample wave-ROM layouts
  # (the exponent-nibble collision bug needs at least two samples).
  extra=b''
  if extraSamples:
    for k,(epcm,els,ele,erate) in enumerate(extraSamples):
      ed=np.asarray(epcm,dtype=np.int16)
      e=cstr('pcm%d'%k)+struct.pack('<III',len(ed),erate,erate)+bytes([16,0,0,0])
      e+=struct.pack('<ii',els,ele)
      for i in range(4): e+=struct.pack('<I',0xffffffff)
      e+=ed.tobytes()
      extra+=chunk(b'SMP2',e)
  NOTE=108
  def build_pat(rows, chan):
   pat=b''
   n=0
   for spec in rows:
    note=spec.get('note',False); fx=spec.get('fx',[])
    assert len(fx)<=2
    mask=0; b=b''
    if note: mask|=1
    if n==0: mask|=2|4  # ins + vol column on the first row
    if len(fx)>=1: mask|=8|16
    if len(fx)>=2: mask|=32
    if mask==0:
      pat+=bytes([0]); n+=1; continue
    if mask&32:
      pat+=bytes([mask,0x0f])  # effectMask: fx0+fxval0+fx1+fxval1
    else:
      pat+=bytes([mask])
    if mask&1: pat+=bytes([NOTE])
    if mask&2: pat+=bytes([0])       # instrument 0
    if mask&4: pat+=bytes([0x80])    # volume column 0x80 (fixed)
    if mask&8: pat+=bytes([fx[0][0]])
    if mask&16: pat+=bytes([fx[0][1]])
    if mask&32:
      if len(fx)>=2:
        pat+=bytes([fx[1][0],fx[1][1]])
      else:
        pat+=bytes([0,0])
    n+=1
   return struct.pack('<BBH',0,chan,0)+cstr('')+pat+b'\xff'
  patn=build_pat(rows,2)
  extraPatn=[]
  if extraPats:
    for chan,prows in extraPats:
      extraPatn.append(build_pat(prows,chan))
  out=bytearray(hdr)
  inf2_pos=len(out); out+=chunk(b'INF2',inf2)
  sng2_pos=len(out); out+=chunk(b'SNG2',sng2)
  flag_pos=len(out); out+=chunk(b'FLAG',flag)
  ins2_pos=len(out); out+=chunk(b'INS2',ins2)
  smp2_pos=len(out); out+=chunk(b'SMP2',smp2)
  extra_pos=[]
  if extraSamples:
    for k,(epcm,els,ele,erate) in enumerate(extraSamples):
      ed=np.asarray(epcm,dtype=np.int16)
      e=cstr('pcm%d'%k)+struct.pack('<III',len(ed),erate,erate)+bytes([16,0,0,0])
      e+=struct.pack('<ii',els,ele)
      for i in range(4): e+=struct.pack('<I',0xffffffff)
      e+=ed.tobytes()
      extra_pos.append(len(out))
      out+=chunk(b'SMP2',e)
  patn_pos=len(out); out+=chunk(b'PATN',patn)
  extraPatn_pos=[]
  for ep in extraPatn:
    extraPatn_pos.append(len(out))
    out+=chunk(b'PATN',ep)
  body=bytes(out[inf2_pos+8:inf2_pos+8+len(inf2)])
  def find_ptr(marks):
    i=body.find(marks); assert i>=0; return i+1+4
  def patch(off,pos): struct.pack_into('<I',out,inf2_pos+8+off,pos)
  patch(find_ptr(b'\x01\x01\x00\x00\x00'),sng2_pos)
  patch(find_ptr(b'\x02\x01\x00\x00\x00'),flag_pos)
  patch(find_ptr(b'\x04\x01\x00\x00\x00'),ins2_pos)
  so=find_ptr(b'\x06'+struct.pack('<I',nSmp))
  patch(so,smp2_pos)
  for k,ep in enumerate(extra_pos):
    patch(so+4+4*k,ep)
  po=find_ptr(b'\x07'+struct.pack('<I',nPat))
  patch(po,patn_pos)
  for k,ep in enumerate(extraPatn_pos):
    patch(po+4+4*k,ep)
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
  a=x[int(t0*SR):int(t1*SR)]
  if len(a)==0: return 0.0
  return float(np.sqrt(np.mean(a*a)))

def hf_power(x,t0,t1,fmin=3000.0):
  a=x[int(t0*SR):int(t1*SR)]
  if len(a)<64: return 0.0
  sp=np.abs(np.fft.rfft(a*np.hanning(len(a))))**2
  fr=np.fft.rfftfreq(len(a),1.0/SR)
  return float(sp[fr>=fmin].sum())

def centroid(x,t0,t1):
  a=x[int(t0*SR):int(t1*SR)]
  if len(a)<64: return 0.0
  sp=np.abs(np.fft.rfft(a*np.hanning(len(a))))**2
  fr=np.fft.rfftfreq(len(a),1.0/SR)
  tot=sp.sum()
  if tot<=0: return 0.0
  return float((sp*fr).sum()/tot)

def peak_freq(x,t0,t1,fmin=100.0,fmax=8000.0):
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

class Mod:
  def __init__(self,td,name,**kw):
    self.fur=os.path.join(td,name+'.fur'); self.wav=os.path.join(td,name+'.wav')
    self.rows=kw.pop('rows'); build_fur(self.fur,self.rows,**kw)
    render(self.fur,self.wav); self.L,self.R=read_wav(self.wav)

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  ok=True
  def check(cond,msg):
    nonlocal ok
    if not cond:
      print('FAIL: '+msg); ok=False
  # chip rate bytes, measured sweep durations (Vol1 0x20->0xFF): 0xD0 ~0.4s,
  # 0xC0 ~0.1s, 0x80/0x90 instant-ish, 0xBA instant, 0xE0..0xFF crawl for
  # seconds, 0x00 freezes the shaped branch entirely (chip behavior).
  SLOW=0xD0; FAST=0x80
  # NOTE: the engine never keeps empty chains - readFeatureGP substitutes
  # defaults (vol 127/0xBA, cut 1/0xBA) for an empty point list, so every
  # instrument below uses an explicit 1-point chain at the wanted level
  # (instant rate 0xBA: the level settles there and holds).
  with tempfile.TemporaryDirectory() as td:
    def M(name,**kw): return Mod(td,name,**kw)
    DARK=dict(cutInit=0x20,cutChain=((0x20,0xba),),cutDamp=127,volInit=0xff,volChain=((0xff,0xba),))
    OPEN=dict(cutInit=255,cutChain=((255,0xba),),cutDamp=127,volInit=0xff,volChain=((0xff,0xba),))
    QUIET=dict(volInit=0x20,volChain=((0x20,0xba),),cutInit=255,cutChain=((255,0xba),),cutDamp=127)

    # ---- S1: 13xx cutoff level ------------------------------------------
    print('== S1: 13xx cutoff level (noise, instrument open) ==')
    mA=M('s1_00',rows=[{'note':True},{'fx':[(0x13,0x00)]}],**OPEN)
    mB=M('s1_80',rows=[{'note':True},{'fx':[(0x13,0x80)]}],**OPEN)
    mC=M('s1_ff',rows=[{'note':True},{'fx':[(0x13,0xff)]}],**OPEN)
    hA=hf_power(mA.L,0.3,1.0); hB=hf_power(mB.L,0.3,1.0); hC=hf_power(mC.L,0.3,1.0)
    print('  HF energy 1300=%.3g  1380=%.3g  13FF=%.3g'%(hA,hB,hC))
    check(hC>hB>hA and hC>hA*5,'13xx must open the filter monotonically')

    # ---- S2: 14xx filter type (bit 7) ------------------------------------
    print('== S2: 14xx type bit (LP vs HP, cutoff 0x80, damping 0x40) ==')
    mLP=M('s2_lp',rows=[{'note':True},{'fx':[(0x13,0x80)]},{'fx':[(0x14,0x40)]}],**OPEN)
    mHP=M('s2_hp',rows=[{'note':True},{'fx':[(0x13,0x80)]},{'fx':[(0x14,0xC0)]}],**OPEN)
    cLP=centroid(mLP.L,0.4,1.0); cHP=centroid(mHP.L,0.4,1.0)
    print('  centroid LP=%.0f Hz  HP=%.0f Hz'%(cLP,cHP))
    check(cHP>cLP*2,'14xx bit7 must switch lowpass/highpass')

    # ---- S3: 14xx damping (self-osc vs damped) + 13xx Hz mapping ---------
    print('== S3: 14xx damping 0 vs 0x7F at cutoff 0x80 ==')
    mOsc=M('s3_osc',rows=[{'note':True},{'fx':[(0x13,0x80)]},{'fx':[(0x14,0x00)]}],**OPEN)
    mDmp=M('s3_dmp',rows=[{'note':True},{'fx':[(0x13,0x80)]},{'fx':[(0x14,0x7F)]}],**OPEN)
    fOsc,pOsc=peak_freq(mOsc.L,0.5,1.2); fDmp,pDmp=peak_freq(mDmp.L,0.5,1.2)
    expect=gp_cut_hz(0x80)
    print('  damp 0x00: peak %.1f Hz x%.0f   damp 0x7F: peak %.1f Hz x%.0f  (expect fc~%.0f Hz)'%
          (fOsc,pOsc,fDmp,pDmp,expect))
    check(pOsc>50,'damping 0 must self-oscillate into a sharp peak')
    check(pDmp<pOsc/10,'damping 0x7F must damp the resonance')
    check(abs(fOsc-expect)<expect*0.25,'13xx level 0x80 must ring at the expected cutoff frequency')

    # ---- S4: 16xx idle -> direct set -------------------------------------
    print('== S4: 16xx with no ramp running sets the cutoff directly ==')
    mDir=M('s4_dir',rows=[{'note':True},{'fx':[(0x16,0xff)]}],**DARK)
    mCtl=M('s4_ctl',rows=[{'note':True}],**DARK)
    hDir=hf_power(mDir.L,0.14,0.24); hCtl=hf_power(mCtl.L,0.14,0.24)
    print('  HF after direct 16FF=%.3g  control(no effect)=%.3g'%(hDir,hCtl))
    check(hDir>hCtl*5,'16FF from idle must jump the cutoff immediately')

    # ---- S5: 15xx arm + 16xx target -> sweep ------------------------------
    print('== S5: 15xx/16xx filter sweep (slow vs fast rate) ==')
    mSl=M('s5_slow',rows=[{'note':True},{'fx':[(0x15,SLOW)]},{'fx':[(0x16,0xff)]}],**DARK)
    mFa=M('s5_fast',rows=[{'note':True},{'fx':[(0x15,FAST)]},{'fx':[(0x16,0xff)]}],**DARK)
    wins=[(0.26,0.32),(0.42,0.48),(0.62,0.68),(0.95,1.05)]
    trS=[hf_power(mSl.L,a,b) for a,b in wins]
    trF=[hf_power(mFa.L,a,b) for a,b in wins]
    print('  slow %s: %s'%(['%.2f'%a for a,b in wins],['%.3g'%v for v in trS]))
    print('  fast %s: %s'%(['%.2f'%a for a,b in wins],['%.3g'%v for v in trF]))
    check(trS[0]<trF[0]/2,'a slow sweep must still be dark early on, unlike a fast one')
    check(all(trS[i]<=trS[i+1]*1.3 for i in range(3)),'the slow sweep must brighten over time')
    check(trS[-1]>trS[0]*2,'the slow sweep must reach a brighter cutoff')

    # ---- S6: 16xx retargets the running instrument envelope ---------------
    print('== S6: 16xx retargets a running instrument cutoff envelope ==')
    # slow instrument envelope sweeping 0x20 -> 0xFF; retarget to 0x40 mid-way
    base=dict(cutInit=0x20,cutChain=((0xff,SLOW),),cutDamp=127,volInit=0xff,volChain=((0xff,0xba),))
    mEnv=M('s6_env',rows=[{'note':True}],**base)
    mRet=M('s6_ret',rows=[{'note':True},{},{},{'fx':[(0x16,0x40)]}],**base)  # retarget at t=0.36
    hEnv=hf_power(mEnv.L,0.7,1.0); hRet=hf_power(mRet.L,0.7,1.0)
    print('  HF (no retarget)=%.3g  HF (16 40 at 0.36s)=%.3g'%(hEnv,hRet))
    check(hEnv>hRet*2,'16xx must retarget the running envelope (filter closes to 0x40)')

    # ---- S7: until_note - the next note re-applies the instrument filter --
    print('== S7: until_note - second note restores the instrument filter ==')
    mN=M('s7',rows=[{'note':True},{'fx':[(0x13,0xff)]},{},{},{'note':True}],**DARK)
    hBright=hf_power(mN.L,0.2,0.4); hDark=hf_power(mN.L,0.6,0.9)
    print('  HF after 13FF=%.3g  HF after second note=%.3g'%(hBright,hDark))
    check(hBright>hDark*3,'the next note must re-apply the instrument filter (dark again)')

    # ---- S8: 18xx idle -> direct Vol1 set ---------------------------------
    print('== S8: 18xx sets the volume level directly from idle (Vol1) ==')
    mV1=M('s8_dir',rows=[{'note':True},{'fx':[(0x18,0xff)]}],**QUIET)
    mV0=M('s8_ctl',rows=[{'note':True}],**QUIET)
    rDir=rms(mV1.L,0.2,0.4); rCtl=rms(mV0.L,0.2,0.4)
    print('  RMS after 18FF=%.1f  control=%.1f'%(rDir,rCtl))
    check(rDir>rCtl*5,'18FF from idle must jump the Vol1 level immediately')

    # ---- S9: 17xx arm + 18xx target -> volume sweep ------------------------
    print('== S9: 17xx/18xx volume sweep (slow vs fast) ==')
    mVS=M('s9_slow',rows=[{'note':True},{'fx':[(0x17,SLOW)]},{'fx':[(0x18,0xff)]}],**QUIET)
    mVF=M('s9_fast',rows=[{'note':True},{'fx':[(0x17,FAST)]},{'fx':[(0x18,0xff)]}],**QUIET)
    trS=[rms(mVS.L,a,b) for a,b in wins]
    trF=[rms(mVF.L,a,b) for a,b in wins]
    print('  slow %s: %s'%(['%.2f'%a for a,b in wins],['%.0f'%v for v in trS]))
    print('  fast %s: %s'%(['%.2f'%a for a,b in wins],['%.0f'%v for v in trF]))
    check(trS[0]<trF[0]/2,'a slow volume sweep must start quieter than a fast one')
    check(all(trS[i]<=trS[i+1]*1.3 for i in range(3)),'the volume sweep must rise over time')
    check(trS[-1]>trS[0]*3,'the volume sweep must reach a much louder level')

    # ---- S10: until_note for the volume ramp --------------------------------
    print('== S10: until_note - second note restores the instrument volume ==')
    mVN=M('s10',rows=[{'note':True},{'fx':[(0x18,0xff)]},{},{},{'note':True}],**QUIET)
    rLoud=rms(mVN.L,0.2,0.4); rQuiet=rms(mVN.L,0.6,0.9)
    print('  RMS after 18FF=%.1f  RMS after second note=%.1f'%(rLoud,rQuiet))
    check(rLoud>rQuiet*3,'the next note must re-apply the instrument volume (quiet again)')

    # ---- S11: arming from idle must be inaudible ----------------------------
    print('== S11: 15xx/17xx arming from idle must not change the sound ==')
    mAC=M('s11_ctl',rows=[{'note':True}],**DARK)
    mA5=M('s11_15',rows=[{'note':True},{'fx':[(0x15,SLOW)]}],**DARK)
    mA7=M('s11_17',rows=[{'note':True},{'fx':[(0x17,SLOW)]}],**QUIET)
    mQC=M('s11_qctl',rows=[{'note':True}],**QUIET)
    hC0=hf_power(mAC.L,0.3,0.8); hC5=hf_power(mA5.L,0.3,0.8)
    rQ0=rms(mQC.L,0.3,0.8); rQ7=rms(mA7.L,0.3,0.8)
    print('  HF control=%.3g  after 15C0=%.3g   RMS control=%.1f  after 17C0=%.1f'%(hC0,hC5,rQ0,rQ7))
    check(abs(hC5-hC0)<hC0*0.2,'15xx arming must not change the filter')
    check(abs(rQ7-rQ0)<rQ0*0.2,'17xx arming must not change the volume')

    # ---- S12: a sweep can run up and back down ------------------------------
    print('== S12: filter and volume sweeps can run up and back down ==')
    mUpDn=M('s12_f',rows=[{'note':True},{'fx':[(0x15,FAST)]},{'fx':[(0x16,0xff)]},
                        {},{},{'fx':[(0x15,SLOW)]},{'fx':[(0x16,0x00)]},{},{},{},{},{}],**DARK)
    hUp=hf_power(mUpDn.L,0.3,0.4); hDn=hf_power(mUpDn.L,1.8,1.95)
    print('  HF after up-sweep=%.3g  HF after down-sweep=%.3g'%(hUp,hDn))
    check(hUp>1e11 and hDn<hUp/20,'the filter sweep must open and then close again')
    mVUpDn=M('s12_v',rows=[{'note':True},{'fx':[(0x17,FAST)]},{'fx':[(0x18,0xff)]},
                        {},{},{'fx':[(0x17,SLOW)]},{'fx':[(0x18,0x40)]},{},{},{},{},{}],**QUIET)
    rUp=rms(mVUpDn.L,0.3,0.4); rDn=rms(mVUpDn.L,1.8,1.95)
    print('  RMS after up-sweep=%.1f  RMS after down-sweep=%.1f'%(rUp,rDn))
    check(rUp>1000 and rDn<rUp/2,'the volume sweep must rise and then fall again')

    # ---- S13: 1Bxx cutoff slide up + stop with xx=00 -----------------------
    print('== S13: 1Bxx cutoff slide up, stopped mid-way by 1B00 ==')
    # +4/tick = +24/row from the dark 0x20 start; unstopped it saturates
    mUp=M('s13_up',rows=[{'note':True},{'fx':[(0x1B,0x04)]}]+[{}]*12,**DARK)
    mStop=M('s13_stop',rows=[{'note':True},{'fx':[(0x1B,0x04)]},{'fx':[(0x1B,0x00)]}]+[{}]*11,**DARK)
    mCtl=M('s13_ctl',rows=[{'note':True}]+[{}]*13,**DARK)
    hUpE=hf_power(mUp.L,0.18,0.3); hUpL=hf_power(mUp.L,1.25,1.55)
    hStM=hf_power(mStop.L,0.42,0.66); hStL=hf_power(mStop.L,1.25,1.55)
    hCtL=hf_power(mCtl.L,1.25,1.55)
    print('  slide-up early=%.3g late=%.3g  stopped mid=%.3g late=%.3g  dark ctl=%.3g'%(
      hUpE,hUpL,hStM,hStL,hCtL))
    check(hUpL>hUpE*5,'1Bxx must keep opening the filter over time')
    check(hStL<hUpL/3 and hStL>hCtL*3,'1B00 must stop the slide mid-way (partly open, not saturated)')
    check(0.4<hStL/max(hStM,1e-30)<2.5,'a stopped slide must hold its level')

    # ---- S14: 1Cxx slide down + next note resets ---------------------------
    print('== S14: 1Cxx cutoff slide down; next note resets ==')
    mDn=M('s14_dn',rows=[{'note':True},{'fx':[(0x1C,0x04)]}]+[{}]*12,**OPEN)
    mRs=M('s14_rst',rows=[{'note':True},{'fx':[(0x1C,0x08)]}]+[{}]*6+[{'note':True}]+[{}]*5,**OPEN)
    hDnE=hf_power(mDn.L,0.18,0.3); hDnL=hf_power(mDn.L,1.25,1.55)
    hPre=hf_power(mRs.L,0.72,0.9); hPost=hf_power(mRs.L,1.15,1.4)
    print('  slide-down early=%.3g late=%.3g  before re-note=%.3g after=%.3g'%(
      hDnE,hDnL,hPre,hPost))
    check(hDnL<hDnE/4,'1Cxx must keep closing the filter over time')
    check(hPost>hPre*3,'the next note must stop the slide and re-apply the instrument filter')

    print('PASS: GP filter/volume effects 13xx-18xx + 1Bxx/1Cxx slides verified' if ok else 'FAIL')
    return 0 if ok else 1

if __name__=='__main__':
  raise SystemExit(main())
