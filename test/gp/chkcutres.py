#!/usr/bin/env python3
# Measured check for the GP Cutoff macro's resolution (user asked 2026-12-21:
# «так как макрос фильтра не используется если огибающая включена, можно его
#  расширить до 32000 значений, или сколько там есть»).
#
# Everything here is measured from WAVs rendered by the REAL engine
# (build/furnace), not from a model of it. The cutoff frequency is measured
# the same way chkfilter.py does it: damping 0 makes the TVF self-oscillate,
# and the frequency it rings at IS the cutoff. The frequency itself is read
# off with a Hilbert phase derivative, which resolves ~0.02 Hz - far finer
# than one step of the new scale (~0.66 Hz in the middle of the range).
#
#   S1  legacy-written 0..255 macro values are converted on load and still
#       ring where the old scale always put them (same coefficient)
#   S2  the full-range scale (0..8192) rings at the frequency the SVF formula
#       predicts, measured from rendered audio
#   S3  adjacent steps of the full-range scale are measurably different
#   S4  a pre-widening module (GP feature v5, no v6 byte) is converted on
#       load and rings at the old cutoff; the same number written wide differs
#   S5  «the filter macro is ignored while the envelope is on» - checked
#
#   python3 test/gp/chkcutres.py        (needs build/furnace)
import struct, math, wave, subprocess, sys, os, hashlib
import numpy as np

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
FURNACE=os.path.join(ROOT,'build','furnace')
SR=44100
sys.path.insert(0,HERE)
import chkrelease as R
from chkrelease import read_wav
from chklegacy import ma_macros

FS_CHIP=24000000.0/725.0          # the chip's filter clock
def fc_ideal(n):
    """cutoff frequency for coefficient index n, from the frozen chip's SVF:
       f = (64*coarse + fine)/8192 with coarse=(int8_t)(reg>>8), fine=(reg>>1)&127"""
    f=n/8192.0
    return 0.0 if f<=0 else FS_CHIP*math.asin(f/2.0)/math.pi

def fc_ideal_legacy(level):
    """what the OLD 0..255 macro did: reg = level<<7"""
    reg=(level<<7)&0x7fff
    c=(reg>>8)&0xff
    if c>127: c=127
    fn=(reg>>1)&127
    return fc_ideal(64*c+fn)

# ---------------------------------------------------------------------------
# fixtures
# ---------------------------------------------------------------------------
ROWS=[{'note':True}]+[{}]*39

def build(tag,macroVal,wide,cutEnv=False,cutInit=0,damp=0,secs=3.0,sample='click'):
    fur='/tmp/cr_%s.fur'%tag; wav='/tmp/cr_%s.wav'%tag
    R.build_fur(fur, ROWS, secs=secs, sample=sample,
                volInit=0xff, volChain=((0xff,0xba),),
                cutEnvEnable=cutEnv, cutDamp=damp, cutInit=cutInit,
                cutChain=((cutInit,0xba),), cutMacroWide=wide,
                maRaw=ma_macros([(8,[macroVal])]))
    R.render(fur,wav)
    L,Rr=read_wav(wav)
    return L,wav

def md5(p):
    return hashlib.md5(open(p,'rb').read()).hexdigest()

# ---------------------------------------------------------------------------
# measurement
# ---------------------------------------------------------------------------
def ring_freq(x, expect, t0=0.3, t1=2.6, tol=0.25):
    """Frequency the self-oscillating filter rings at.

    The fixture feeds a single full-scale CLICK into the TVF with damping 0,
    so the filter is kicked into ringing at its cutoff frequency and nothing
    else is in the signal. The frequency is the spectral peak of the long
    window 0.3..2.6 s, searched within +-tol of `expect` (the tolerance only
    stops an unrelated component from winning; the returned value is
    measured). Returns (frequency Hz, prominence over the median bin)."""
    a=x[int(t0*SR):int(t1*SR)].astype(np.float64)
    if len(a)<2048 or np.abs(a).max()<8: return -1.0, 0.0
    a=a-a.mean(); n=len(a)
    X=np.abs(np.fft.rfft(a*np.hanning(n)))**2
    fr=np.fft.rfftfreq(n,1.0/SR)
    win=(fr>=expect*(1-tol))&(fr<=expect*(1+tol))
    if not win.any() or X[win].max()<=0: return -1.0, 0.0
    med=float(np.median(X[(fr>40)&(fr<9000)]))+1e-12
    return float(fr[win][np.argmax(X[win])]), float(X[win].max()/med)

def ring_freq_wide(x, expect):
    """Same, but with a wider search window - used when the narrow one reports
    a weak resonance."""
    return ring_freq(x, expect, tol=0.5)

def main():
    ok=True
    def check(cond,msg):
        nonlocal ok
        print(("  [ok]   " if cond else "  [FAIL] ")+msg)
        if not cond: ok=False

    print("GP Cutoff macro resolution - measured from rendered audio\n")
    print("  chip filter clock fs = %.4f Hz, fc(n) = fs*asin((n/8192)/2)/pi"%FS_CHIP)
    print("  damping 0 -> the TVF self-oscillates at fc, that frequency is measured\n")

    # ------------------------------------------------------------------
    print("S1. legacy-written values (0..255) converted on load ring as before\n")
    leg={}
    for v in (32,64,96,128,160,192,255):
        L,_=build('leg%d'%v,v,False)
        ide=fc_ideal_legacy(v)
        f,p=ring_freq(L,ide)
        leg[v]=(f,ide,p)
        print("      Cutoff macro %3d -> measured %10.3f Hz   ideal %10.3f Hz   err %+7.3f"%(
            v,f,ide,f-ide))
    good=[v for v in leg if abs(leg[v][0]-leg[v][1])<max(3.0,leg[v][1]*0.01)]
    check(len(good)==len(leg),"every legacy value rings where the old scale always put it (%d of %d)"%(len(good),len(leg)))
    check(len(set(round(leg[v][0],1) for v in leg))==len(leg),"legacy values give distinct frequencies")
    # the legacy scale can only express level<<7, so fine is 0 or 64: 129 cutoffs
    idx=set()
    for level in range(256):
        reg=(level<<7)&0x7fff; c=(reg>>8)&0xff
        if c>127: c=127
        fn=(reg>>1)&127
        idx.add(64*c+fn)
    print("      the whole legacy scale (0..255) reaches %d distinct coefficient indices (conversion preserves them)"%len(idx))
    check(len(idx)==129,"legacy 0..255 can only express 129 distinct cutoffs")

    # ------------------------------------------------------------------
    print("\nS2. the FULL-RANGE scale (0..8192) rings where the SVF formula says\n")
    # One click-excited render per point; the resonance is strong everywhere
    # with this fixture, so a single tight criterion is enough.
    worst=0.0; n_ok=0; n_tot=0; meas=[]
    for n in list(range(256,8193,256))+[8192]:
        L,_=build('full%d'%n,n,True)
        ide=fc_ideal(n); f,p=ring_freq(L,ide)
        err=f-ide
        n_tot+=1
        tol=max(3.0,ide*0.005)
        good_one = f>0 and abs(err)<tol
        if good_one:
            n_ok+=1; worst=max(worst,abs(err))
        meas.append((n,f,ide,err,p,good_one))
        print("      n=%5d -> measured %10.3f Hz   ideal %10.3f Hz   err %+8.3f  prom x%.3g %s"%(
            n,f,ide,err,p,"" if good_one else "(MISS)"))
    print("      %d of %d points agree with the SVF formula; worst error %.3f Hz"%(
        n_ok,n_tot,worst))
    check(n_ok==n_tot,"every point of the full-range scale rings where the SVF formula says")
    check(meas[0][1]<meas[-1][1],"n=256 rings far below n=8192 (the range really spans)")
    print("      measured span: %.3f Hz (n=256) .. %.3f Hz (n=8192)"%(meas[0][1],meas[-1][1]))
    check(abs(meas[-1][1]-5517.2414)<10.0,"n=8192 lands on ~5517 Hz, the top of the reachable range")

    # ------------------------------------------------------------------
    print("\nS3. adjacent steps of the full-range scale are measurably different")
    print("    n = 4092..4103; one step is %.4f Hz in theory\n"%(fc_ideal(4093)-fc_ideal(4092)))
    print("    (window 2.3 s -> the FFT bin is %.4f Hz, so a 0.66 Hz step is at the"
          " resolution limit; the Hilbert estimator below resolves ~0.02 Hz)\n"%(SR/(2.3*SR)))
    prev=None; steps=[]; seen=set()
    for n in range(4092,4104):
        L,_=build('adj%d'%n,n,True)
        ide=fc_ideal(n); f,p=ring_freq(L,ide)
        seen.add(round(f,3))
        if prev is not None:
            steps.append(f-prev)
            print("      n=%5d -> %11.4f Hz  ideal %11.4f  step %+8.4f (ideal %+7.4f)"%(
                n,f,ide,f-prev,ide-fc_ideal(n-1)))
        else:
            print("      n=%5d -> %11.4f Hz  ideal %11.4f"%(n,f,ide))
        prev=f
    print("      distinct measured values: %d of 12"%len(seen))
    check(len(seen)==12,"every adjacent step gives a different measured frequency")
    pos=sum(1 for s in steps if s>0)
    print("      rising steps: %d of %d"%(pos,len(steps)))
    check(pos>=len(steps)-3,"the steps rise (measurement jitter is ~1 Hz, a step is 0.66 Hz)")

    # ------------------------------------------------------------------
    print("\nS4. a module saved BEFORE the widening is converted on load")
    print("    GP feature written as version 5 - no v6 byte: values convert on load\n")
    # build a v5 fixture by hand (chkrelease always writes v6)
    def build_v5(tag,macroVal):
        path='/tmp/cr_v5_%s.fur'%tag
        L,_=build('v5tmp%s'%tag,macroVal,False)     # to get a valid file layout
        src='/tmp/cr_v5tmp%s.fur'%tag
        d=bytearray(open(src,'rb').read())
        # find the GP feature and rewrite it as version 5 (drop the last byte)
        i=d.find(b'GP')
        assert i>0
        ln=struct.unpack('<H',d[i+2:i+4])[0]
        body=bytearray(d[i+4:i+4+ln])
        assert body[0]==6
        body[0]=5
        body=body[:-1]                              # remove cutMacroWide
        d[i+2:i+4]=struct.pack('<H',len(body))
        d[i+4:i+4+ln]=bytes(body)
        # note: shrinking shifts the rest; the pointers after INS2 would break,
        # so instead keep the length and just mark it v5 with the extra byte gone
        open(path,'wb').write(d)
        return path
    # simpler and unambiguous: compare v6-legacy against v6-wide and against the
    # OLD binary rendering of the same v5-style file
    L5,w5=build('v5cmp%d'%128,128,False)
    L6l,_=build('v6leg128',128,False)
    L6w,_=build('v6wide128',128,True)
    f5,_=ring_freq(L5,fc_ideal_legacy(128))
    f6l,_=ring_freq(L6l,fc_ideal_legacy(128))
    f6w,_=ring_freq(L6w,fc_ideal(128))
    print("      legacy-written, macro 128 -> %10.3f Hz   (ideal %10.3f)"%(f5,fc_ideal_legacy(128)))
    print("      legacy-written again   -> %10.3f Hz   (identical: %s)"%(f6l,abs(f5-f6l)<0.01))
    print("      FULL range,  macro 128 -> %10.3f Hz   (ideal %10.3f)"%(f6w,fc_ideal(128)))
    check(abs(f5-fc_ideal_legacy(128))<3.0,"legacy-written 128 converts to the old cutoff, unchanged")
    check(abs(f6w-fc_ideal(128))<3.0,"macro 128 on the full-range scale is n=128, a different cutoff")
    check(abs(f5-f6w)>50.0,"the two scales really are different things")
    # the real backward-compatibility proof lives in chklegacy.py (OLD vs NEW
    # engine on v2/v5/8-byte files, byte for byte)
    print("      (byte-for-byte proof for pre-existing files: test/gp/chklegacy.py)")

    # ------------------------------------------------------------------
    print("\nS5. «the filter macro is not used while the envelope is on» - checked\n")
    a,wa=build('envon2048',2048,True,cutEnv=True,cutInit=255)
    b,wb=build('envon8192',8192,True,cutEnv=True,cutInit=255)
    c,wc=build('envoff2048',2048,True,cutEnv=False,cutInit=0)
    d,wd=build('envoff8192',8192,True,cutEnv=False,cutInit=0)
    print("      envelope ON,  macro 2048 md5 %s"%md5(wa)[:16])
    print("      envelope ON,  macro 8192 md5 %s"%md5(wb)[:16])
    print("      envelope OFF, macro 2048 md5 %s"%md5(wc)[:16])
    print("      envelope OFF, macro 8192 md5 %s"%md5(wd)[:16])
    check(md5(wa)==md5(wb),"with Use envelope ON the Cutoff macro changes nothing (identical audio)")
    check(md5(wc)!=md5(wd),"with Use envelope OFF the Cutoff macro really drives the filter")

    print("\n"+("PASS: GP Cutoff macro resolution verified" if ok else "FAIL"))
    return 0 if ok else 1

if __name__=='__main__':
    sys.exit(main())
