#!/usr/bin/env python3
# Builds GP test songs from demos/amiga/The Amigamen.fur (zlib-compressed).
#
#   python3 mkkeyon.py smoke    -> smoke.fur   (system 0x81 -> 0x200 only)
#   python3 mkkeyon.py 255      -> keyon255.fur (GP envelope feature injected:
#                                  volInit 255 / vol(255,instant),
#                                  cutInit 255 / cut(255,0xF5 slow), no release)
#   python3 mkkeyon.py 0        -> keyon0.fur   (same but cutInit 0)
#   python3 mkkeyon.py pan      -> panLR.fur    (GP feature volInit 32 plus a
#                                  macro feature: panL macro [64], panR macro
#                                  [255], instruments of GP type. The pan
#                                  macros are 0..255 per ear (the pan
#                                  registers are a full byte), so the left
#                                  ear runs at gain 64/128=0.5 and the right
#                                  at 255/128~2.0: expect rms(R)/rms(L) ~4.)
#
# keyon255 vs keyon0 exercises the key-on initial cutoff: the filter must
# start at cutInit (255 = wide open -> loud, 0 = closed -> silent). Before
# the stepEnvelopes restore fix the chip's key-on iteration dropped the cut
# level to ~0 and both renders came out silent.
#
# The .fur layout here: 32B header, chunk walk (4B id + u32 size), each
# instrument its own INS2 chunk (payload: u16 fmtVer, u16 type, feature
# chunks "XX" + u16 len + payload, then "EN"). The INF2 tail carries the
# element pointer lists: [u32 type][u32 count][count x u32 offsets];
# instrument offsets (type 4) point at the INS2 chunk ids. New INS2 chunks
# are appended at EOF and the pointers are rewritten in place - nothing
# else moves.
import struct, zlib, sys, os

SRC=os.path.join(os.path.dirname(__file__),'..','..','demos','amiga','The Amigamen.fur')
OUT=os.path.dirname(__file__)

# GP feature (full v4 layout): version, volInit, vol chain, relEnable, rel
# chain, cutInit, cut chain, cutDamp, cutHighpass (0 = lowpass tap - the
# struct default is highpass, so the fixture must set it explicitly),
# sendA, sendB (v4: DSP effect sends 0..255, unity 128).
def gpFeature(cutInit,volInit=255,volLevel=255,sendA=0,sendB=0):
  def chain(level,rate):
    return bytes([255,255,1,level,rate]) # loopStart, loopEnd, count, point
  payload=(bytes([4,volInit])+chain(volLevel,0xba)+
           bytes([0])+chain(0,0x40)+
           bytes([cutInit])+chain(255,0xfb)+
           bytes([77,0,sendA,sendB]))
  return b'GP'+struct.pack('<H',len(payload))+payload

# macro feature: u16 headerLen=8, then macros and a 0xFF terminator.
# macro = [type][len][loop][rel][mode][open|wordSize][delay][speed] + values.
# type 12 = pan left, 13 = pan right, 14 = phase reset, 15 = Ex4 (Send A),
# 16 = Ex5 (Send B); wordSize 0 = u8 unsigned.
def macN(t,vals,loop=255,rel=255):
  return bytes([t,len(vals),loop,rel,0,0,0,1]+[v&255 for v in vals])
def maFeature(panL,panR):
  payload=struct.pack('<H',8)+macN(12,[panL])+macN(13,[panR])+b'\xff'
  return b'MA'+struct.pack('<H',len(payload))+payload
def maExtra(*macros):
  payload=struct.pack('<H',8)+b''.join(macros)+b'\xff'
  return b'MA'+struct.pack('<H',len(payload))+payload

def rebuildIns(payload,gpChunk,insType=None):
  # payload: u16 fmtVer, u16 type, features... up to "EN"
  if insType is not None:
    payload=payload[:2]+struct.pack('<H',insType)+payload[4:]
  pos=4
  while pos+2<=len(payload):
    tag=payload[pos:pos+2]; pos+=2
    if tag==b'EN':
      break
    if pos+2>len(payload): raise ValueError('truncated feature')
    ln=struct.unpack_from('<H',payload,pos)[0]; pos+=2+ln
  else:
    raise ValueError('no EN terminator')
  enPos=pos-2
  return payload[:enPos]+gpChunk+b'EN'

def main():
  mode=sys.argv[1] if len(sys.argv)>1 else 'smoke'
  data=bytearray(zlib.decompress(open(SRC,'rb').read()))

  # INF2 system table after the strings/numbers: u16 chans, u16 systemLen,
  # u16 sysID, u16 systemChans. The only in-place edit is the sysID byte
  # 0x81 -> 0x200 (Roland GP).
  pat=struct.pack('<HHH',4,1,0x81)
  idx=data.find(pat)
  if idx<0 or data.find(pat,idx+1)>=0:
    raise ValueError('system id marker not found (or ambiguous)')
  data[idx+4]=0x00; data[idx+5]=0x02  # sysID 0x200 as LE u16

  # chunk walk
  chunks=[]
  pos=struct.unpack_from('<I',data,20)[0]
  while pos+8<=len(data):
    cid=bytes(data[pos:pos+4]); size=struct.unpack_from('<I',data,pos+4)[0]
    chunks.append((cid,pos,size))
    pos+=8+size
  insChunks=[c for c in chunks if c[0]==b'INS2']

  if mode!='smoke':
    insType=None
    if mode=='pan':
      # quiet (no clipping) so the per-ear gains show up in the RMS ratio;
      # instruments are GP type so the pan macros run at their 0..255 scale
      gpChunk=gpFeature(255,volInit=32,volLevel=32)+maFeature(64,255)
      insType=68 # DIV_INS_GP
    elif mode=='quiet':
      # baseline for chkfx: quiet GP voices, no send/phase macros
      gpChunk=gpFeature(255,volInit=16,volLevel=16)
      insType=68 # DIV_INS_GP
    elif mode=='fx':
      # quiet voices + instrument DSP sends (chkfx: differs from quiet)
      gpChunk=gpFeature(255,volInit=16,volLevel=16,sendA=64,sendB=64)
      insType=68 # DIV_INS_GP
    elif mode=='macro':
      # single-step Ex4 macro [64] with instrument sends at 0: the FIRST
      # step must reach the DSP (regression: keyOnChip used to zero the
      # sends register after the macro tick and made step 1 a no-op)
      gpChunk=gpFeature(255,volInit=16,volLevel=16)+maExtra(macN(15,[64]))
      insType=68 # DIV_INS_GP
    elif mode=='preset':
      # quiet voices + sends + chip config selects real captured effect
      # types (GS reverb macro 4 = Plate, chorus macro 1 = Chorus 1) -
      # the FLAG chunk gets patched in place so the file layout is kept
      gpChunk=gpFeature(255,volInit=16,volLevel=16,sendA=64,sendB=64)
      insType=68 # DIV_INS_GP
    elif mode=='phase':
      # Phase Reset macro [0,1] looping: every other tick restarts the
      # sample - the render must stutter (differ from quiet)
      gpChunk=gpFeature(255,volInit=16,volLevel=16)+maExtra(macN(14,[0,1],loop=0))
      insType=68 # DIV_INS_GP
    else:
      gpChunk=gpFeature(int(mode))
    # rebuild every instrument, append at EOF
    newOffsets=[]
    for cid,pos,size in insChunks:
      payload=bytes(data[pos+8:pos+8+size])
      newPayload=rebuildIns(payload,gpChunk,insType)
      newOffsets.append(len(data))
      data+=b'INS2'+struct.pack('<I',len(newPayload))+newPayload
    # rewrite the instrument pointer list in the INF2 tail:
    # [u8 element type][u32 count][count x u32 offsets] (type 4 = instruments)
    inf2pos=[c for c in chunks if c[0]==b'INF2'][0][1]
    inf2end=inf2pos+8+struct.unpack_from('<I',data,inf2pos+4)[0]
    pidx=data.find(struct.pack('<BI',4,len(insChunks)),inf2pos,inf2end)
    if pidx<0:
      raise ValueError('instrument pointer list not found')
    old=[struct.unpack_from('<I',data,pidx+5+i*4)[0] for i in range(len(insChunks))]
    if old!=[c[1] for c in insChunks]:
      raise ValueError('instrument pointer list mismatch: %r'%old)
    for i,off in enumerate(newOffsets):
      struct.pack_into('<I',data,pidx+5+i*4,off)

  if mode=='preset':
    # patch the FLAG chunk in place (same byte length so the absolute
    # instrument offsets in the INF2 tail stay valid)
    fpos=data.find(b'FLAG')
    assert fpos>0
    fsize=struct.unpack_from('<I',data,fpos+4)[0]
    text=b'bypassLimits=false\nclockSel=1\nfxReverbType=4\nfxChorusType=1\n'
    pad=fsize-1-len(text)  # payload is NUL-terminated, keep the same size
    assert pad>6, pad
    text+=b'pad='+b'x'*(pad-5)+b'\n'
    assert len(text)==fsize-1
    data[fpos+8:fpos+8+fsize]=text+b'\x00'

  out=os.path.join(OUT,{'smoke':'smoke.fur','pan':'panLR.fur','quiet':'quiet.fur'}.get(mode,f'keyon{mode}.fur'))
  open(out,'wb').write(data)
  print('wrote',out,len(data),'bytes')

if __name__=='__main__':
  main()
