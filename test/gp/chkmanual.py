#!/usr/bin/env python3
# Manual effect-register mode of the GP chip config (2026-12-23).
#
# The chip config exposes every coefficient of the effects microprogram
# (fxWordsA/B/C/L + fxWordsLine in the FLAG chunk, edited in the GUI as hex
# grids). These checks prove the words really reach the chip:
#
#  1) manual words == the Panning Delay preset's captured words -> the
#     render is BIT-IDENTICAL to selecting the Panning Delay preset
#  2) manual words == the words computed from the legacy sliders -> the
#     render is BIT-IDENTICAL to a module with no effect flags at all
#  3) zeroing the reverb out gains in the manual words removes the echoes
#     even with the reverb send at maximum (the edit is live)
#
#   python3 test/gp/chkmanual.py   (needs build/furnace in the repo root)
import os, re, sys, tempfile, hashlib

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
sys.path.insert(0,HERE)
import chkirs

INC=os.path.join(ROOT,'src','engine','platform','sound','gp','gp_fx_presets.inc')

def preset_words(rev,ch):
  """Parse the captured (rev,ch) register words out of gp_fx_presets.inc."""
  text=open(INC).read()
  rstart=text.find('{ // reverb %d ('%rev)
  assert rstart>=0, 'reverb %d not found in the .inc'%rev
  block=text[rstart:]
  cstart=block.find('{ // chorus %d ('%ch)
  assert cstart>=0, 'chorus %d not found under reverb %d'%(ch,rev)
  # the entry ends at the line END/LOOP/CUR row
  cend=block.find('} // line',cstart)
  assert cend>=0
  entry=block[cstart:cend+40]
  words={}
  for name in ('fxa','fxb','dac','lfo'):
    m=re.search(r'\{([^}]*)\}, // '+name,entry)
    assert m, name
    words[name]=[int(v,16) for v in re.findall(r'0x[0-9a-fA-F]+',m.group(1))][:12]
  lm=re.search(r'\{(0x[0-9a-fA-F]+), (0x[0-9a-fA-F]+), (0x[0-9a-fA-F]+)\} // line',entry)
  assert lm
  words['line']=[int(v,16) for v in lm.groups()]
  return words

def legacy_words():
  """The words gpFxComputeWords() produces for the default slider values
  (fxTime=180 fxDamp=64 fxReverb=180 fxChorusRate=400 fxChorusDepth=128
  fxChorusLevel=160) - a Python mirror of the engine formulas."""
  fxa=[0,512,896,1216,1472,3100,3450,3700,7000,8620,2400,2700]
  fxb=[4000,5600,5250,5450,9600,11240,6400,6700,7500,12000,0,0]
  time,damp,rev,cRate,cDepth,cLevel=180,64,180,400,128,160
  cDepth*=5
  fb=16+(time*32)//255
  f0=(damp*24)//127
  fi=32+(damp*20)//127
  rv=(rev*127)//255
  cv=(cLevel*127)//255
  dac=[(64<<8)|0xBA,(fi<<8)|(64-fi),rv<<8,rv<<8,(64<<8)|48,48,
       (fb<<8)|2,(f0<<8)|1,(f0<<8)|1,64<<7,0,0]
  lfo=[cRate,(48<<8)|16,cv<<8,cv<<8,cv<<8,cv<<8,0,31|0x20|0x40,0,0,0,0]
  centre=12000+1200
  return {'fxa':fxa,'fxb':fxb,'dac':dac,'lfo':lfo,'line':[centre+cDepth,centre-cDepth,centre]}

def manual_flags(w):
  f='clockSel=0\nfxManual=1\n'
  for key,name in (('fxWordsA','fxa'),('fxWordsB','fxb'),('fxWordsC','dac'),('fxWordsL','lfo')):
    f+='%s=%s\n'%(key,','.join(str(v) for v in w[name]))
  f+='fxWordsLine=%s\n'%','.join(str(v) for v in w['line'])
  return f

def wav_md5(path):
  return hashlib.md5(open(path,'rb').read()).hexdigest()

def main():
  if not os.path.exists(chkirs.FURNACE):
    print('build/furnace not found - build it first'); return 1
  ok=True
  with tempfile.TemporaryDirectory() as td:
    # ---- 1) manual words == Panning Delay preset ------------------------
    w=preset_words(7,7)
    fur=os.path.join(td,'pre.fur'); wav=os.path.join(td,'pre.wav')
    chkirs.build_fur(fur,0,0,rawFlags='clockSel=0\nfxReverbType=8\nfxChorusType=8\n')
    chkirs.render(fur,wav)
    fur=os.path.join(td,'man.fur'); wav2=os.path.join(td,'man.wav')
    chkirs.build_fur(fur,0,0,rawFlags=manual_flags(w))
    chkirs.render(fur,wav2)
    if wav_md5(wav)==wav_md5(wav2):
      print('PASS 1: manual registers reproduce the Panning Delay preset bit-exactly')
    else:
      print('FAIL 1: manual registers differ from the preset selection'); ok=False

    # ---- 2) manual words == legacy slider defaults ----------------------
    w=legacy_words()
    fur=os.path.join(td,'leg.fur'); wav=os.path.join(td,'leg.wav')
    chkirs.build_fur(fur,0,0,rawFlags='clockSel=0\n')
    chkirs.render(fur,wav)
    fur=os.path.join(td,'man2.fur'); wav2=os.path.join(td,'man2.wav')
    chkirs.build_fur(fur,0,0,rawFlags=manual_flags(w))
    chkirs.render(fur,wav2)
    if wav_md5(wav)==wav_md5(wav2):
      print('PASS 2: manual registers reproduce the legacy slider defaults bit-exactly')
    else:
      print('FAIL 2: manual registers differ from the legacy defaults'); ok=False

    # ---- 3) an edited coefficient is live -------------------------------
    w=preset_words(7,7)
    w['dac'][2]=0; w['dac'][3]=0   # reverb out L/R gains -> 0
    fur=os.path.join(td,'mute.fur'); wav=os.path.join(td,'mute.wav')
    chkirs.build_fur(fur,0,0,sendA=255,sendB=0,rawFlags=manual_flags(w))
    panR,taps=chkirs.impulse_response(fur,wav)
    echoes=[t for t in taps if t[0]>4.0]
    if not echoes:
      print('PASS 3: zeroed reverb out gains silence the echoes (edit is live)')
    else:
      print('FAIL 3: echoes still present with zeroed out gains: %s'%echoes); ok=False

  print('PASS: manual effect-register mode verified' if ok else 'FAIL')
  return 0 if ok else 1

if __name__=='__main__':
  raise SystemExit(main())
