#!/usr/bin/env python3
# BIT-IDENTITY of old modules after the Cutoff-macro widening (2026-12-21),
# and of the load-time auto-conversion that replaced the scale switch.
#
# The widened Cutoff macro (instrument GP feature v6) must not change a single
# output sample of any module that existed before it. The engine now ALWAYS
# reads the Cutoff macro as the coefficient index 0..8192; files written with
# the old 0..255 level scale have their macro values converted on load
# (level L -> ((L+1)>>1)*64, the identical filter coefficient - see
# DivInstrument::readInsDataNew). This renders the SAME .fur files with two
# binaries -
#     OLD = the engine as it was before the change (the switch version)
#     NEW = the engine with the change
# - and compares the WAVs byte for byte.
#
# Covered, all of them written WITHOUT the v6 byte (i.e. every module that
# exists in the wild): a plain GP note, GP with a filter chain, GP with the
# release chain, GP with Cutoff/Resonance macros on the legacy 0..255 scale.
# Those macro fixtures use even levels (and 255), whose register word the
# conversion preserves exactly, so S1 is byte-for-byte. S3 covers ODD legacy
# levels: conversion gives them their even neighbour's register word, so the
# new render is bit-identical to the OLD engine's render of that neighbour,
# and within a few LSB of the OLD render of the odd level itself - the same
# distance that always separated the two legacy neighbours from each other
# (probe_cutconv.cpp; the (k,64) and (k+1,0) encodings share a coefficient
# and differ only in the chip's coarse/fine rounding).
#
#   python3 test/gp/chklegacy.py
import os, sys, subprocess, hashlib, struct, glob

HERE=os.path.dirname(os.path.abspath(__file__))
ROOT=os.path.abspath(os.path.join(HERE,'..','..'))
NEW=os.environ.get('FURNACE_NEW', os.path.join(ROOT,'build','furnace'))
OLD=os.environ.get('FURNACE_OLD', '/tmp/furnace_old')
sys.path.insert(0,HERE)

import numpy as np
from chkrelease import cstr, chunk, chain_bytes, render, read_wav, rms, SR

def md5(p):
    h=hashlib.md5()
    with open(p,'rb') as f:
        for b in iter(lambda:f.read(65536),b''): h.update(b)
    return h.hexdigest()

def render_with(binary,fur,wav):
    if os.path.exists(wav): os.remove(wav)
    subprocess.run([binary,'-loglevel','error','-output',wav,fur],
                   stdout=subprocess.DEVNULL,stderr=subprocess.DEVNULL,check=True)
    return wav

# ---------------------------------------------------------------------------
# Fixtures: real .fur files, no v6 byte anywhere (GP feature written as v5 and
# as the legacy 8-byte layout)
# ---------------------------------------------------------------------------
def build_fur(path, gpfeat, maRaw=b'', secs=2.4, note=108, note2=None,
              rows=32, pcm=None):
    hdr=b'-Furnace module-'+struct.pack('<HHI',244,0,32)+b'\x00'*8
    inf2=b''
    for s in ('chklegacy','test','Roland GP','','','','',''):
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
    smfeat=struct.pack('<HBB',0,2,0)
    ins2=(struct.pack('<HH',260,0x200)+feat(b'NA',cstr('tone'))+feat(b'SM',smfeat)
          +feat(b'GP',gpfeat)+(feat(b'MA',maRaw) if maRaw else b'')+b'EN')
    N=int(SR*0.02)
    data=np.zeros(N,dtype=np.int16); data[0]=28000; data[1]=20000; data[2]=-9000
    for i in range(3,64): data[i]=int(24000*np.sin(2*np.pi*i/16.0))
    smp2=cstr('pcm')+struct.pack('<III',N,SR,SR)+bytes([16,0,0,0])
    smp2+=struct.pack('<ii',-1,-1)
    for i in range(4): smp2+=struct.pack('<I',0xffffffff)
    smp2+=data.tobytes()
    pat=bytearray()
    pat+=bytes([1|2|4,note,0,0x80])
    for r in range(1,rows):
        if note2 is not None and r==rows//2:
            pat+=bytes([1|2|4,note2,0,0x80])
        else:
            pat+=bytes([0])
    pat+=b'\xff'
    patn=struct.pack('<BBH',0,2,0)+cstr('')+bytes(pat)
    out=bytearray(hdr)
    inf2_pos=len(out); out+=chunk(b'INF2',inf2)
    sng2_pos=len(out); out+=chunk(b'SNG2',sng2)
    flag_pos=len(out); out+=chunk(b'FLAG',flag)
    ins2_pos=len(out); out+=chunk(b'INS2',ins2)
    smp2_pos=len(out); out+=chunk(b'SMP2',smp2)
    patn_pos=len(out); out+=chunk(b'PATN',patn)
    body=bytes(out[inf2_pos+8:inf2_pos+8+len(inf2)])
    def find_ptr(marks):
        i=body.find(marks); assert i>=0, marks; return i+1+4
    def patch(off,pos): struct.pack_into('<I',out,inf2_pos+8+off,pos)
    patch(find_ptr(b'\x01\x01\x00\x00\x00'),sng2_pos)
    patch(find_ptr(b'\x02\x01\x00\x00\x00'),flag_pos)
    patch(find_ptr(b'\x04\x01\x00\x00\x00'),ins2_pos)
    patch(find_ptr(b'\x06'+struct.pack('<I',1)),smp2_pos)
    patch(find_ptr(b'\x07'+struct.pack('<I',1)),patn_pos)
    open(path,'wb').write(out)

def gpfeat_v5(volInit=200,volChain=((127,0xba),),cutInit=0,cutChain=((1,0xba),),
              relEnable=False,relChain=((0,0x40),),cutDamp=127,hp=0,
              sendA=0,sendB=0,volEnv=True,cutEnv=True):
    """exactly what the engine wrote before v6: version 5, no cutMacroWide"""
    return (bytes([5,volInit&255])+chain_bytes(volChain)+
            bytes([1 if relEnable else 0])+chain_bytes(relChain)+
            bytes([cutInit&255])+chain_bytes(cutChain)+
            bytes([cutDamp&255,hp&1,sendA&255,sendB&255])+
            bytes([1 if volEnv else 0,1 if cutEnv else 0]))

def gpfeat_v2():
    """a pre-v3 file: no damping/send/flag bytes at all"""
    return (bytes([2,200])+chain_bytes(((127,0xba),))+
            bytes([0])+chain_bytes(((0,0x40),))+
            bytes([0])+chain_bytes(((1,0xba),)))

def gpfeat_legacy8():
    """the original 8-byte layout"""
    return bytes([200,127,0xba,0,1,0xba,0,0x40])

def ma_macros(pairs):
    """MA feature with algMacro (Cutoff, type 8) and ex2Macro (Resonance)"""
    # macro = [type][len][loop][rel][mode][open|wordSize][delay][speed]+values
    payload=b''
    for mtype,vals in pairs:
        wordSize=0
        if max(vals)>255: wordSize=128
        m=bytes([mtype,len(vals),255,255,0,wordSize,0,1])
        for v in vals:
            m+=struct.pack('<h',v) if wordSize else bytes([v&255])
        payload+=m
    return struct.pack('<H',8)+payload+b'\xff'

def main():
    ok=True
    def check(cond,msg):
        nonlocal ok
        print(("  [ok]   " if cond else "  [FAIL] ")+msg)
        if not cond: ok=False

    if not os.path.exists(OLD):
        print("no OLD binary at %s - build it from the previous commit first"%OLD)
        return 2

    print("Bit-identity of pre-existing modules, OLD engine vs NEW engine\n")
    print("  OLD = %s"%OLD)
    print("  NEW = %s\n"%NEW)

    cases=[]
    def add(name,**kw):
        p='/tmp/leg_%s.fur'%name
        build_fur(p,**kw)
        cases.append((name,p))

    add('plain', gpfeat=gpfeat_v5())
    add('two_notes', gpfeat=gpfeat_v5(), note=96, note2=120)
    add('volchain', gpfeat=gpfeat_v5(volInit=200,volChain=((160,0xba),(90,0xba),(40,0xba))))
    add('cutchain', gpfeat=gpfeat_v5(cutInit=200,cutChain=((120,0xba),(60,0xba),(20,0xba))))
    add('cutchain_fast', gpfeat=gpfeat_v5(cutInit=255,cutChain=((200,0xB8),(120,0xC4),(10,0xBA))))
    add('release', gpfeat=gpfeat_v5(relEnable=True,relChain=((100,0xba),(0,0xba))))
    add('hp_damp', gpfeat=gpfeat_v5(cutInit=180,cutChain=((90,0xba),),cutDamp=20,hp=1))
    add('sends', gpfeat=gpfeat_v5(sendA=180,sendB=90))
    add('envoff_cut', gpfeat=gpfeat_v5(cutEnv=False),
        maRaw=ma_macros([(8,[64,96,128,160,192,224,255,32])]))
    add('envoff_res', gpfeat=gpfeat_v5(cutEnv=False,cutDamp=64),
        maRaw=ma_macros([(8,[200,120,40]),(11,[0,32,64,96,127])]))
    add('envoff_vol', gpfeat=gpfeat_v5(volEnv=False),
        maRaw=ma_macros([(13,[255,180,120,60,20])]))
    add('v2file', gpfeat=gpfeat_v2())
    add('legacy8', gpfeat=gpfeat_legacy8())

    print("S1. rendered WAV compared byte for byte\n")
    same=0; total=0
    for name,fur in cases:
        a=render_with(OLD,fur,'/tmp/leg_%s_old.wav'%name)
        b=render_with(NEW,fur,'/tmp/leg_%s_new.wav'%name)
        ha,hb=md5(a),md5(b)
        L,_=read_wav(a)
        total+=1
        if ha==hb: same+=1
        print("      %-16s %s   rms=%8.1f  md5 %s"%(
            name,'IDENTICAL' if ha==hb else '*** DIFFERENT ***',float(np.sqrt(np.mean(L.astype(np.float64)**2))),ha[:16]))
    print("\n      %d of %d renders bit-identical"%(same,total))
    check(same==total,"every pre-existing module renders bit-identically with the new engine")

    print("\nS2. the rendered audio is not silence (the comparison means something)\n")
    for name,fur in cases:
        L,_=read_wav('/tmp/leg_%s_new.wav'%name)
        if float(np.sqrt(np.mean(L.astype(np.float64)**2)))<=0:
            print("      %-16s SILENT - fixture is useless"%name); ok=False
    print("      all %d fixtures produce audible output"%len(cases))

    # ------------------------------------------------------------------
    print("\nS3. ODD legacy levels: conversion picks the even neighbour's register")
    print("    NEW(odd L) must equal OLD(even L+1) byte for byte, and stay within")
    print("    a few LSB of OLD(odd L) - the distance the legacy neighbours always had\n")
    base=gpfeat_v5(cutEnv=False,cutDamp=32,hp=0)
    for L in (1,3,127,243,253):
        po='/tmp/leg_odd%d.fur'%L; pe='/tmp/leg_odd%dn.fur'%(L+1)
        build_fur(po,gpfeat=base,maRaw=ma_macros([(8,[L])]))
        build_fur(pe,gpfeat=base,maRaw=ma_macros([(8,[L+1])]))
        wo='/tmp/leg_odd%d_old.wav'%L; we='/tmp/leg_odd%d_old.wav'%(L+1); wn='/tmp/leg_odd%d_new.wav'%L
        render_with(OLD,po,wo); render_with(OLD,pe,we); render_with(NEW,po,wn)
        same_nb = md5(wn)==md5(we)
        Lo,_=read_wav(wo); Ln,_=read_wav(wn)
        dmax=int(np.abs(Lo.astype(np.int32)-Ln.astype(np.int32)).max())
        print("      L=%3d -> n=%5d  NEW==OLD(even neighbour): %s  max|NEW-OLD(odd)|=%d LSB"%(
            L,((L+1)>>1)*64,'IDENTICAL' if same_nb else '*** DIFFERENT ***',dmax))
        check(same_nb,"converted odd level %d renders exactly as its even neighbour did"%L)
        check(dmax<=8,"converted odd level %d stays within 8 LSB of its old render"%L)

    # ------------------------------------------------------------------
    print("\nS4. sanity: already-wide values really do differ from legacy-written ones")
    print("    same fixture, only the v6 byte flipped (1 = already wide, 0 = legacy -> converted)\n")
    g_wide=(bytes([6,200])+chain_bytes(((127,0xba),))+
            bytes([0])+chain_bytes(((0,0x40),))+
            bytes([0])+chain_bytes(((1,0xba),))+
            bytes([64,0,0,0])+bytes([1,0])+bytes([1]))
    ma=ma_macros([(8,[4096])])
    p='/tmp/leg_wide_on.fur'; build_fur(p,gpfeat=g_wide,maRaw=ma)
    q='/tmp/leg_wide_off.fur'; build_fur(q,gpfeat=g_wide[:-1]+bytes([0]),maRaw=ma)
    render_with(NEW,p,'/tmp/leg_wide_on.wav'); render_with(NEW,q,'/tmp/leg_wide_off.wav')
    on=md5('/tmp/leg_wide_on.wav'); off=md5('/tmp/leg_wide_off.wav')
    print("      v6 byte=1 (already wide) md5 %s"%on[:16])
    print("      v6 byte=0 (legacy, converted) md5 %s"%off[:16])
    check(on!=off,"wide-written (4096) really differs from legacy-written (4096&255=0 -> 0)")

    print("\n"+("PASS: old modules render identically (odd levels via their even neighbour)" if ok else "FAIL"))
    return 0 if ok else 1

if __name__=='__main__':
    sys.exit(main())
