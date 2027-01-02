#!/usr/bin/env python3
# Regression test for the GP sample-playback bugs (2026-12-23):
#
# 1) Wave-ROM bank bug. The chip's wave-ROM address decoder maps the 24-bit
#    fetch address onto eight chip selects (bank=(addr>>19)&7 for 512KiB
#    selects, (addr>>21)&7 for 2MiB selects, config 0x3d bit5). The platform
#    used to upload the whole 16MiB ROM image as a single select-0 ROM, so
#    every fetch at or above 0x80000 (512KiB) read from an unfitted select
#    and returned zeros: a voice playing a sample that crossed the 512KiB
#    boundary froze mid-sample (the DPCM accumulator stopped advancing and
#    the output stuck at a DC value). The fix chops the ROM image into real
#    chip selects (DivPlatformGP::installWaveRom) and sets the bank geometry
#    to match.
#
# 2) DPCM exponent-nibble decode bug. The chip core's exponent-nibble fetch
#    picked the wrong half of the nibble byte and bumped the wave address by
#    one byte for every other block, so every delta was scaled with the wrong
#    block's exponent: sample playback was noise at any note. The fix looks
#    the nibble up per tap at the byte (blockAddr>>5), HIGH half when bit 4
#    of the block address is set - exactly how renderSamples lays the ROM out.
#
# 3) SVF filter instability. The Chamberlin state-variable filter used the
#    coefficients coarse/64 and damp/64, which reach 2.0 at the top of the
#    register range; the recursion is stable only for f*(f+q) <= 2 and f*q < 2,
#    so high cutoff with any damping diverged into full-scale noise. The fix
#    uses the classic [0,1] coefficient range (coarse/128, damp/128), so
#    every cutoff 0..255 x damping 0..127 setting is stable.
#
# This test builds a minimal Roland GP song from scratch with one long 16-bit
# PCM sample (600000 samples, so its stream in the wave ROM necessarily
# crosses 0x80000): a 440 Hz sine with a 2 Hz amplitude tremolo, played at the
# note that yields the sample's center rate. It renders it and checks:
#   - signal energy lasts until the end of the sample (bug 1),
#   - the played pitch and the tremolo rate match the sample (bug 2),
#   - the render is a clean tone, not noise, even with the filter at the
#     most extreme settings cutoff=255, damping=127 (bug 3).
#
#   python3 chkbig.py            (needs build/furnace in the repo root)
import struct, math, wave, subprocess, sys, os, tempfile

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')

N=600000          # sample length (necessarily crosses the 0x80000 ROM boundary)
RATE=44100
NOTE=108          # plays the sample at its center rate (~43950 bytes/s;
                  # measured empirically with a correct decode - the GP pitch
                  # table's center note for a 44100 Hz sample is ~108)
PATLEN=128        # rows; with speed 6 / hz 50 one row = 0.12s -> 15.4s of held note

def cstr(s):
  return s.encode('utf-8')+b'\x00'

def chunk(cid,body):
  return cid+struct.pack('<I',len(body))+body

def build_fur(path):
  # ---- header -------------------------------------------------------------
  hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8  # 32 bytes

  # ---- INF2 ---------------------------------------------------------------
  inf2=b''
  for s in ('chkbig','test','Roland GP','','','','',''):  # 8 strings
    inf2+=cstr(s)
  inf2+=struct.pack('<f',440.0)   # tuning
  inf2+=b'\x01'                   # autoSystem
  inf2+=struct.pack('<f',1.0)     # masterVol
  inf2+=struct.pack('<HH',28,1)   # chans, systemLen
  inf2+=struct.pack('<HH',0x200,28) # Roland GP (file id 0x200), 28 channels
  inf2+=struct.pack('<fff',1.0,0.5,0.0)  # systemVol, systemPan, systemPanFR
  inf2+=struct.pack('<I',0)+b'\x01'      # patchbay count, patchbayAuto
  # elements: subsongs, chip flags, instruments, samples, patterns
  # (offsets are absolute file positions, patched in later)
  inf2+=b'\x01'+struct.pack('<I',1)+struct.pack('<I',0)  # subsong ptr (patch)
  inf2+=b'\x02'+struct.pack('<I',1)+struct.pack('<I',0)  # flags ptr (patch)
  inf2+=b'\x04'+struct.pack('<I',1)+struct.pack('<I',0)  # instrument ptr (patch)
  inf2+=b'\x06'+struct.pack('<I',1)+struct.pack('<I',0)  # sample ptr (patch)
  inf2+=b'\x07'+struct.pack('<I',1)+struct.pack('<I',0)  # pattern ptr (patch)
  inf2+=b'\x00'

  # ---- SNG2 (one subsong) --------------------------------------------------
  sng2=struct.pack('<f',50.0)     # hz
  sng2+=struct.pack('<BB',1,0)    # arpLen, effectDivider
  sng2+=struct.pack('<HH',PATLEN,1) # patLen, ordersLen
  sng2+=struct.pack('<BB',4,16)   # hilightA, hilightB
  sng2+=struct.pack('<HH',150,150) # virtualTempoN/D
  sng2+=struct.pack('<B',1)       # speeds.len
  for i in range(16):
    sng2+=struct.pack('<H',6)     # speed 6 -> 0.12s per row at hz 50
  sng2+=cstr('')+cstr('')         # name, notes
  sng2+=b'\x00'*(28*1)            # orders: channel x order -> pattern 0
  sng2+=bytes([1])*28             # effectCols
  sng2+=bytes([3])*28             # chanShow | chanShowChanOsc
  sng2+=bytes([0])*28             # chanCollapse
  for i in range(28): sng2+=cstr('')   # chanName
  for i in range(28): sng2+=cstr('')   # chanShortName
  for i in range(28): sng2+=struct.pack('<I',0)  # chanColor

  # ---- FLAG ---------------------------------------------------------------
  flag=cstr('clockSel=0\n')

  # ---- INS2: one Roland GP instrument, sample 0, no macros ----------------
  def feat(tag,payload):
    return tag+struct.pack('<H',len(payload))+payload
  def chain(level,rate):
    return bytes([255,255,1,level,rate])
  # cutInit=255 (max cutoff), cutDamp=127 (max damping) - the most extreme
  # filter settings there are: this used to self-oscillate into full-scale
  # noise, now it must stay a clean tone (bug 3). cutHighpass=0 -> lowpass.
  gpfeat=bytes([4,255])+chain(255,0xba)+bytes([0])+chain(0,0x40)+ \
         bytes([255])+chain(255,0xfb)+bytes([127,0,0,0])
  smfeat=struct.pack('<HBB',0,2,0)  # initSample 0, useSample, waveLen
  ins2=struct.pack('<HH',260,0x200)  # engine ver, DIV_INS_GP, 0
  ins2+=feat(b'NA',cstr('big'))
  ins2+=feat(b'SM',smfeat)
  ins2+=feat(b'GP',gpfeat)
  ins2+=b'EN'

  # ---- SMP2: one long 16-bit sample ---------------------------------------
  smp2=cstr('big')
  smp2+=struct.pack('<III',N,RATE,RATE)   # samples, legacyRate, centerRate
  smp2+=bytes([16,0,0,0])                 # depth 16BIT, loopMode, brr, flags
  smp2+=struct.pack('<ii',-1,-1)          # loopStart, loopEnd
  for i in range(4):
    smp2+=struct.pack('<I',0xffffffff)    # renderOn: all sample types, all chips
  # a 440 Hz sine with a slow amplitude tremolo, so any playback freeze is
  # obvious in the per-second RMS
  data=bytearray()
  for i in range(N):
    t=i/RATE
    env=0.5+0.5*math.sin(2*math.pi*2*t)
    v=math.sin(2*math.pi*440*t)*env*20000
    data+=struct.pack('<h',int(v))
  smp2+=bytes(data)

  # ---- PATN: one note, held for the whole pattern -------------------------
  patn=struct.pack('<BBH',0,2,0)   # subsong 0, channel 2, pattern 0
  patn+=cstr('')                   # pattern name
  # row 0: mask 7 = note+ins+vol; NOTE C-5, instrument 0, volume 0x80
  patn+=bytes([7,NOTE,0,0x80])
  patn+=b'\xff'                    # end of pattern

  # ---- assemble with correct absolute offsets -----------------------------
  out=bytearray(hdr)
  inf2_pos=len(out); out+=chunk(b'INF2',inf2)
  # element pointer offsets inside the INF2 body (they sit at fixed offsets
  # from the chunk start - computed below)
  def patch(body_off,val):
    struct.pack_into('<I',out,inf2_pos+8+body_off,val)
  sng2_pos=len(out); out+=chunk(b'SNG2',sng2)
  flag_pos=len(out); out+=chunk(b'FLAG',flag)
  ins2_pos=len(out); out+=chunk(b'INS2',ins2)
  smp2_pos=len(out); out+=chunk(b'SMP2',smp2)
  patn_pos=len(out); out+=chunk(b'PATN',patn)
  # find the element pointer slots in the INF2 body: they follow the
  # patchbay; the layout is deterministic, so search for the marker bytes
  body=bytes(out[inf2_pos+8:inf2_pos+8+len(inf2)])
  def find_ptr(marks):
    i=body.find(marks)
    assert i>=0, 'element marker not found'
    return i+1+4  # skip element type byte + u32 count -> offset field
  patch(find_ptr(b'\x01\x01\x00\x00\x00'),sng2_pos)
  patch(find_ptr(b'\x02\x01\x00\x00\x00'),flag_pos)
  patch(find_ptr(b'\x04\x01\x00\x00\x00'),ins2_pos)
  patch(find_ptr(b'\x06\x01\x00\x00\x00'),smp2_pos)
  patch(find_ptr(b'\x07\x01\x00\x00\x00'),patn_pos)
  open(path,'wb').write(out)
  return len(out)

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  with tempfile.TemporaryDirectory() as td:
    fur=os.path.join(td,'big.fur'); wav=os.path.join(td,'big.wav')
    sz=build_fur(fur)
    print('built %s (%d bytes)'%(fur,sz))
    r=subprocess.run([FURNACE,'-console','-nostatus','-nocontrols','-audio','pipe',
                      '-output',wav,'-outformat','s16','-loops','1',fur],
                     stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL)
    if not os.path.exists(wav):
      print('FAIL: render produced no output'); return 1
    w=wave.open(wav,'rb'); n=w.getnframes(); sr=w.getframerate()
    s=struct.unpack('<%dh'%(n*2),w.readframes(n)); w.close()
    dur=n/sr
    mono=[(s[i*2]+s[i*2+1])//2 for i in range(n)]
    peak=max(abs(x) for x in mono)
    print('rendered %.2fs at %d Hz, peak %d'%(dur,sr,peak))
    if dur<10:
      print('FAIL: render too short'); return 1

    # ---- bug 1: the sample must play to its end ---------------------------
    rms=[]
    for t in range(int(dur)):
      seg=mono[t*sr:(t+1)*sr]
      rms.append(math.sqrt(sum(x*x for x in seg)/len(seg)))
    last=-1
    for t,v in enumerate(rms):
      if v>200: last=t
    print('RMS per second:', ' '.join('%d'%v for v in rms))
    print('last second with signal: %d (render %.2fs)'%(last,dur))
    sDur=N/RATE
    expect=min(sDur,PATLEN*6/50.0)
    print('expected sample duration ~%.2fs'%expect)
    if last<int(expect)-2:
      print('FAIL: signal dies at %ds, expected until ~%.0fs - sample not played fully!'%(last,expect))
      return 1

    # ---- bug 2: the content must be the sample, not noise ----------------
    # played pitch: the 440 Hz sine must land at 440 * playedRate / RATE.
    # measure zero crossings per 100ms over a mid-sample window.
    i0=int(3*sr); i1=int(8*sr)
    seg=mono[i0:i1]
    zc=sum(1 for a,b in zip(seg,seg[1:]) if (a<0)!=(b<0))
    f_meas=zc/((i1-i0)/sr)/2.0
    # NOTE=108 plays at ~center rate, so the tone must be ~440 Hz. Noise
    # gives thousands of crossings and a wrong nibble decode gives garbage.
    print('played tone: %.1f Hz (zero crossings %d over 5s)'%(f_meas,zc))
    if not (420.0<=f_meas<=460.0):
      print('FAIL: played pitch %.1f Hz is not the 440 Hz sample - decode broken!'%f_meas)
      return 1

    # the 2 Hz sample tremolo must show up at 2 Hz * playedRate / RATE
    win=int(0.005*sr)
    env=[math.sqrt(sum(x*x for x in mono[i:i+win])/win) for i in range(i0,i1-win,win)]
    fs_env=sr/win
    m=sum(env)/len(env)
    best=(0,0.0)
    for fi in range(5,61):
      f=fi*0.1
      nc=sum((env[k]-m)*math.cos(2*math.pi*f*k/fs_env) for k in range(len(env)))
      ns=sum((env[k]-m)*math.sin(2*math.pi*f*k/fs_env) for k in range(len(env)))
      a=2*math.sqrt(nc**2+ns**2)/len(env)
      if a>best[0]: best=(a,f)
    print('dominant envelope modulation: %.1f at %.1f Hz'%(best[0],best[1]))
    if not (1.5<=best[1]<=2.5):
      print('FAIL: tremolo rate %.1f Hz is not the expected ~2 Hz - decode broken!'%best[1])
      return 1
    if best[0]<0.1*m:
      print('FAIL: tremolo missing (amplitude %.1f vs mean %.1f) - decode broken!'%(best[0],m))
      return 1

    # ---- bug 3: extreme filter settings must not explode -----------------
    # full-scale noise has RMS ~ 20000+; a clean tone stays well below.
    if rms[len(rms)//2]>15000 or peak>=32767:
      print('FAIL: render at cutoff=255/damping=127 is at the rails (rms %d, peak %d) - filter unstable!'%(rms[len(rms)//2],peak))
      return 1
    # and the tone must still be clean at the very end of the sample
    segEnd=mono[i1:i1+sr//2]
    zcEnd=sum(1 for a,b in zip(segEnd,segEnd[1:]) if (a<0)!=(b<0))
    fEnd=zcEnd/(0.5)/2.0
    print('tone near sample end: %.1f Hz'%fEnd)
    if not (420.0<=fEnd<=460.0):
      print('FAIL: tone near the sample end is %.1f Hz - decode drifts over the sample!'%fEnd)
      return 1

    print('PASS: full length, correct pitch and tremolo, stable filter')
    return 0

if __name__=='__main__':
  raise SystemExit(main())
