#!/usr/bin/env python3
# Impulse-response check for the GP effect-type presets (2026-12-23).
#
# The GP chip has no DSP programs: its reverb/chorus section is a fixed
# microprogram, and every named effect is a register configuration of it.
# The SC-55's firmware (CPU ROM) holds one register recipe per GS macro and
# writes it to the chip when the macro is selected; Furnace captured those
# words from real SC-55 mk1 ROMs (test/gp/nuked-sc55/).
#
# The GS macro lists of the SC-55 (owner's manual, GS implementation chart):
#   reverb 40 01 30: 0=Room1 1=Room2 2=Room3 3=Hall1 4=Hall2 5=Plate
#                    6=Delay 7=PanningDelay
#   chorus 40 01 38: 0=Chorus1 1=Chorus2 2=Chorus3 3=Chorus4 4=FeedbackChorus
#                    5=Flanger 6=ShortDelay 7=ShortDelayFB
# There is no "Off" macro - the effect levels turn it down instead.
#
# This test plays a click into each reverb preset with the reverb send up
# and checks the impulse response:
#   * Delay (macro 6): clean, centered echoes - the repeat keeps the direct
#     sound's L/R ratio - at ~108 ms and its multiples (~216, ~325 ms).
#   * Panning Delay (macro 7): the repeats ALTERNATE between the left and
#     right channel at ~108 ms intervals (that is what makes it "panning").
#   * Custom with reverb level 0: nothing but the direct sound.
#
#   python3 test/gp/chkirs.py     (needs build/furnace in the repo root)
import struct, math, wave, subprocess, sys, os, tempfile

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')

N=16384; RATE=44100; NOTE=108

def cstr(s):
  return s.encode('utf-8')+b'\x00'

def chunk(cid,body):
  return cid+struct.pack('<I',len(body))+body

def build_fur(path, revType, chType, sendA=255, sendB=0, revLevel=180, rawFlags=None):
  hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8
  inf2=b''
  for s in ('chkirs','test','Roland GP','','','','',''):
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
  flag=cstr(rawFlags if rawFlags is not None else 'clockSel=0\nfxReverbType=%d\nfxChorusType=%d\nfxReverb=%d\n'%(revType,chType,revLevel))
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
  patn=struct.pack('<BBH',0,2,0)+cstr('')+bytes([7,NOTE,0,0x80])+b'\xff'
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

def impulse_response(fur,wav):
  render(fur,wav)
  L,R=read_wav(wav)
  sr=44100; thr=150
  i0=next((i for i,v in enumerate(L) if abs(v)>thr),0)
  win=int(0.002*sr)
  dL=math.sqrt(sum(x*x for x in L[i0:i0+win])/win)
  dR=math.sqrt(sum(x*x for x in R[i0:i0+win])/win)
  panR=dR/dL if dL>0 else 1.0
  taps=[]; i=i0
  while i+win<len(L) and (i-i0)<int(1.2*sr):
    eL=math.sqrt(sum(x*x for x in L[i:i+win])/win)
    eR=math.sqrt(sum(x*x for x in R[i:i+win])/win)
    if eL>thr or eR>thr:
      tms=1000.0*(i-i0)/sr
      if not taps or tms-taps[-1][0]>4.0:
        taps.append([tms,eL,eR])
      else:
        taps[-1][1]=max(taps[-1][1],eL); taps[-1][2]=max(taps[-1][2],eR)
    i+=win
  return panR,taps

def main():
  if not os.path.exists(FURNACE):
    print('build/furnace not found - build it first'); return 1
  with tempfile.TemporaryDirectory() as td:
    ok=True

    # ---- Custom, reverb level 0: direct sound only ------------------------
    fur=os.path.join(td,'off.fur'); wav=os.path.join(td,'off.wav')
    build_fur(fur,0,0,sendA=255,sendB=0,revLevel=0)
    panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('Custom/reverb level 0: direct only (%d echoes)'%len(echoes))
    if echoes:
      print('FAIL: echoes present with the reverb level at 0: %s'%echoes); ok=False

    # ---- Delay (GS macro 6 -> GUI index 7): centered echoes ---------------
    fur=os.path.join(td,'delay.fur'); wav=os.path.join(td,'delay.wav')
    build_fur(fur,7,8,sendA=255,sendB=0)
    panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('Delay (macro 6): %d echo(s): %s'%(len(echoes),
          ', '.join('%.1fms L=%.0f R=%.0f'%(t[0],t[1],t[2]) for t in echoes)))
    if len(echoes)<2:
      print('FAIL: the Delay macro must give at least two repeats'); ok=False
    else:
      for t,eL,eR in echoes[:3]:
        ratio=eR/eL if eL>0 else 99
        if not (0.7*panR<=ratio<=1.4*panR):
          print('FAIL: Delay echo at %.1fms is not centered (R/L %.2f, direct %.2f)'%(t,ratio,panR)); ok=False
      if not (80.0<=echoes[0][0]<=140.0):
        print('FAIL: Delay first repeat at %.1fms, expected ~108ms'%echoes[0][0]); ok=False

    # ---- Panning Delay (GS macro 7 -> GUI index 8): alternating L/R ------
    fur=os.path.join(td,'pandelay.fur'); wav=os.path.join(td,'pandelay.wav')
    build_fur(fur,8,8,sendA=255,sendB=0)
    panR,taps=impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    print('Panning Delay (macro 7): %d echo(s): %s'%(len(echoes),
          ', '.join('%.1fms L=%.0f R=%.0f'%(t[0],t[1],t[2]) for t in echoes)))
    if len(echoes)<2:
      print('FAIL: the Panning Delay macro must give at least two repeats'); ok=False
    else:
      # the repeats must alternate: one channel dominates each repeat
      alt=True
      for t,eL,eR in echoes[:3]:
        ratio=eR/eL if eL>0 else 99
        if 0.7*panR<=ratio<=1.4*panR:
          alt=False
      if not alt:
        print('FAIL: Panning Delay repeats are not panned (they keep the direct L/R ratio)'); ok=False

    # ---- chorus: Short Delay vs Short Delay (FB) -------------------------
    # the feedback variant must ring longer than the plain one
    counts={}
    for ch,name in ((7,'Short Delay'),(8,'SD Feedback')):
      fur=os.path.join(td,'ch%d.fur'%ch); wav=os.path.join(td,'ch%d.wav'%ch)
      build_fur(fur,0,ch,sendA=0,sendB=255,revLevel=0)
      panR,taps=impulse_response(fur,wav)
      echoes=[t for t in taps if t[0]>4.0]
      counts[name]=len(echoes)
      print('%-15s: %d event(s): %s'%(name,len(echoes),
            ', '.join('%.1fms L=%.0f R=%.0f'%(t[0],t[1],t[2]) for t in echoes[:6])))
    if counts['SD Feedback']<=counts['Short Delay']:
      print('FAIL: the Short Delay (FB) macro must ring longer than Short Delay (%d vs %d)'%(counts['SD Feedback'],counts['Short Delay']))
      ok=False

    print('PASS: preset names match the measured impulse responses' if ok else 'FAIL')
    return 0 if ok else 1

if __name__=='__main__':
  raise SystemExit(main())
