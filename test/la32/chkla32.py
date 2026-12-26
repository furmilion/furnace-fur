#!/usr/bin/env python3
# Headless render checks for the Furnace LA32 platform (synth partials, v1).
#
# Builds minimal .fur modules with one Roland LA32 system (32 channels,
# defID 0xeb) and a DIV_INS_LA32 instrument (feature "LA" v1), renders them
# with build/furnace and measures the output WAV:
#   * pitch law (note -> Hz, square and saw with the -1 octave compensation)
#   * ramp B attack timing (rate step doubles every +8)
#   * plain OFF hard-cuts the partial (no release envelope)
#   * === runs the release chain (and only === does)
#   * a looping ramp B chain oscillates forever
#   * pattern volume scales the ramp-B targets
#
#   python3 test/la32/chkla32.py            (needs build/furnace)
import struct, math, wave, subprocess, sys, os
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, '..', '..'))
FURNACE = os.environ.get('FURNACE', os.path.join(ROOT, 'build', 'furnace'))
SR = 44100
ROW = 0.12           # 6 rows per tick at 50 Hz -> one row = 0.12 s (as in test/gp)
NOTE_OFF = 180       # disk note byte: OFF  -> DIV_CMD_NOTE_OFF
NOTE_REL = 181       # disk note byte: ===  -> DIV_CMD_NOTE_OFF_ENV
PATLEN = 64

def cstr(s):
    return s.encode('utf-8') + b'\x00'

def chunk(cid, body):
    return cid + struct.pack('<I', len(body)) + body

def chain_bytes(points, loopStart=255, loopEnd=255):
    if not points:
        return bytes([255, 255, 0])
    b = bytes([loopStart & 255, loopEnd & 255, len(points) & 0xff])
    for l, r in points:
        b += bytes([l & 255, r & 255])
    return b

def build_fur(path, rows, cutoff=0xff, pulseWidth=0, resonance=0, resDecay=0,
              wave=0, ring=False, outputPair=0,
              rampA=((0, 0),), rampALoop=(255, 255),
              rampB=((255, 0x7f),), rampBLoop=(255, 255),
              relEnable=False, rel=((0, 0x40),), relLoop=(255, 255),
              vol=0x80, sampleData=None, sampleRate=32000, sampleLoop=False,
              useSample=False, macros=(), sampleList=None, initSample=0,
              noteMap=None):
    hdr = b'-Furnace module-' + struct.pack('<HHI', 244, 0, 32) + b'\x00' * 8
    # sample list: dicts {data|data8, rate, loop=(start,end,mode)|None}
    if sampleList is not None:
        samples = sampleList
    elif sampleData is not None:
        samples = [{'data': sampleData, 'rate': sampleRate,
                    'loop': (0, len(sampleData), 0) if sampleLoop else None}]
    else:
        samples = [{'data': [0] * 16, 'rate': SR, 'loop': None}]
    inf2 = b''
    for s in ('chla32', 'test', 'Roland LA32', '', '', '', '', ''):
        inf2 += cstr(s)
    inf2 += struct.pack('<f', 440.0) + b'\x01' + struct.pack('<f', 1.0)
    inf2 += struct.pack('<HH', 32, 1) + struct.pack('<HH', 0xeb, 32) + struct.pack('<fff', 1.0, 0.5, 0.0)
    inf2 += struct.pack('<I', 0) + b'\x01'
    inf2 += b'\x01' + struct.pack('<I', 1) + struct.pack('<I', 0)
    inf2 += b'\x02' + struct.pack('<I', 1) + struct.pack('<I', 0)
    inf2 += b'\x04' + struct.pack('<I', 1) + struct.pack('<I', 0)
    sampleSlotBase = len(inf2) + 5
    inf2 += b'\x06' + struct.pack('<I', len(samples)) + b'\x00' * (4 * len(samples))
    inf2 += b'\x07' + struct.pack('<I', 1) + b'\x00' * 4 + b'\x00'
    sng2 = struct.pack('<f', 50.0) + struct.pack('<BB', 1, 0) + struct.pack('<HH', PATLEN, 1)
    sng2 += struct.pack('<BB', 4, 16) + struct.pack('<HH', 150, 150) + struct.pack('<B', 1)
    for i in range(16):
        sng2 += struct.pack('<H', 6)
    sng2 += cstr('') + cstr('') + b'\x00' * 32
    sng2 += bytes([2]) * 32 + bytes([3]) * 32 + bytes([0]) * 32
    for i in range(32):
        sng2 += cstr('')
    for i in range(32):
        sng2 += cstr('')
    for i in range(32):
        sng2 += struct.pack('<I', 0)
    flag = cstr('clockSel=0\n')

    def feat(tag, payload):
        return tag + struct.pack('<H', len(payload)) + payload

    flags = (wave & 3) | (4 if ring else 0) | ((outputPair & 3) << 3)
    lafeat = (bytes([1, cutoff & 255, pulseWidth & 255, resonance & 255, resDecay & 255,
                     flags & 255, 1 if relEnable else 0]) +
              chain_bytes(rampA, rampALoop[0], rampALoop[1]) +
              chain_bytes(rampB, rampBLoop[0], rampBLoop[1]) +
              chain_bytes(rel, relLoop[0], relLoop[1]))
    ins2 = struct.pack('<HBB', 260, 69, 0) + feat(b'NA', cstr('tone')) + feat(b'LA', lafeat)
    if useSample:
        # SM feature: initSample, flags (useSample=2, useNoteMap=1), waveLen, note map
        sm = struct.pack('<hBB', initSample, 2 | (1 if noteMap is not None else 0), 0)
        if noteMap is not None:
            # file version 244 stores note-map entries for notes 60..179 only
            for nn in range(60, 180):
                sm += struct.pack('<hh', nn, noteMap[nn] if nn < len(noteMap) else 0)
        ins2 += feat(b'SM', sm)
    if macros:
        # MA feature: u16 header len 8, macro records
        # [type][len][loop][rel][mode][open|wordSize][delay][speed] + u8 vals
        def mac_rec(t, vals, delay=0):
            return bytes([t, len(vals), 255, 255, 0, 0, delay & 255, 1] + [v & 255 for v in vals])
        ma = struct.pack('<H', 8) + b''.join(mac_rec(t, vals, d) for (t, vals, d) in macros) + b'\xff'
        ins2 += feat(b'MA', ma)
    ins2 += b'EN'
    def smp_chunk(sm):
        data8 = sm.get('data8')
        la32 = sm.get('dataLA32')
        depth = 18 if la32 is not None else (8 if data8 is not None else 16)
        data = la32 if la32 is not None else (data8 if data8 is not None else sm['data'])
        n = sm['count'] if la32 is not None else len(data)
        lp = sm.get('loop')
        mode = lp[2] if lp else 0
        ls, le = (lp[0], lp[1]) if lp else (-1, -1)
        c = cstr(sm.get('name', 's')) + struct.pack('<III', n, sm.get('rate', SR), sm.get('rate', SR))
        c += bytes([depth, mode & 255, 0, 0]) + struct.pack('<ii', ls, le)
        c += struct.pack('<I', 0xffffffff) * 4
        if la32 is not None:
            c += data
        elif data8 is not None:
            c += struct.pack('<%db' % n, *data)
        else:
            c += struct.pack('<%dh' % n, *data)
        return c

    def build_pat(rows, chan):
        pat = b''
        n = 0
        for spec in rows:
            note = spec.get('note', None)
            v = spec.get('vol', None)
            fx = spec.get('fx', None)
            mask = 0
            if note is not None: mask |= 1
            if n == 0: mask |= 2 | 4
            if v is not None and n > 0: mask |= 4
            if fx is not None and n > 0: mask |= 8 | 16
            if mask == 0:
                pat += bytes([0]); n += 1; continue
            pat += bytes([mask])
            if mask & 1:
                pat += bytes([int(note) & 255])
            if mask & 2: pat += bytes([0])
            if mask & 4: pat += bytes([(vol if n == 0 else v) & 255])
            if mask & 24: pat += bytes([fx[0] & 255, fx[1] & 255])
            n += 1
        return struct.pack('<BBH', 0, chan, 0) + cstr('') + pat + b'\xff'

    patn = build_pat(rows, 0)
    out = bytearray(hdr)
    inf2_pos = len(out); out += chunk(b'INF2', inf2)
    sng2_pos = len(out); out += chunk(b'SNG2', sng2)
    flag_pos = len(out); out += chunk(b'FLAG', flag)
    ins2_pos = len(out); out += chunk(b'INS2', ins2)
    smp2_positions = []
    for sm in samples:
        smp2_positions.append(len(out))
        out += chunk(b'SMP2', smp_chunk(sm))
    patn_pos = len(out); out += chunk(b'PATN', patn)
    body = bytes(out[inf2_pos + 8:inf2_pos + 8 + len(inf2)])

    def find_ptr(marks):
        i = body.find(marks); assert i >= 0; return i + 1 + 4

    def patch(off, pos): struct.pack_into('<I', out, inf2_pos + 8 + off, pos)
    patch(find_ptr(b'\x01\x01\x00\x00\x00'), sng2_pos)
    patch(find_ptr(b'\x02\x01\x00\x00\x00'), flag_pos)
    patch(find_ptr(b'\x04\x01\x00\x00\x00'), ins2_pos)
    for j, p in enumerate(smp2_positions):
        struct.pack_into('<I', out, inf2_pos + 8 + sampleSlotBase + 4 * j, p)
    patch(find_ptr(b'\x07' + struct.pack('<I', 1)), patn_pos)
    open(path, 'wb').write(out)

def render(fur, wav):
    if os.path.exists(wav): os.remove(wav)
    r = subprocess.run([FURNACE, '-console', '-nostatus', '-nocontrols', '-audio', 'pipe',
                        '-output', wav, '-outformat', 's16', '-loops', '1', fur],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert os.path.exists(wav), 'no render: ' + r.stderr.decode('utf-8', 'replace')[-2000:]

def read_wav(path):
    w = wave.open(path, 'rb'); n = w.getnframes()
    s = np.frombuffer(w.readframes(n), dtype='<i2').astype(np.float64)
    w.close()
    return s[0::2], s[1::2]

def rms(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    if b <= a: return 0.0
    seg = x[a:b]
    if len(seg) == 0: return 0.0
    return float(np.sqrt(np.mean(seg * seg)))

def peak_freq(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b] * np.hanning(b - a)
    spec = np.abs(np.fft.rfft(seg))
    k = int(np.argmax(spec[1:])) + 1
    return k * SR / len(seg)

def render_case(tag, rows, **kw):
    fur = os.path.join('/tmp', 'la32_%s.fur' % tag)
    wav = os.path.join('/tmp', 'la32_%s.wav' % tag)
    build_fur(fur, rows, **kw)
    render(fur, wav)
    return read_wav(wav)

def note_rows(note=108, off_at=None, off_byte=NOTE_OFF, total=PATLEN):
    rows = [{'note': note}]
    for i in range(1, total):
        if i == off_at:
            rows.append({'note': off_byte})
        else:
            rows.append({})
    return rows

fr_notes = {96: 130.81, 108: 261.63, 120: 523.25}
fails = []

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail)
    if not ok:
        fails.append(name)

# --- pitch law ---------------------------------------------------------------
for note, expect in fr_notes.items():
    L, R = render_case('pitch%d' % note, note_rows(note))
    f = peak_freq(L, 0.5, 1.2)
    check('pitch square note %d' % note, abs(f / expect - 1) < 0.02,
          'measured %.2f Hz expected %.2f' % (f, expect))
    # square at 50% duty: strong fundamental
L, R = render_case('pitchsaw', note_rows(108), wave=1)
f = peak_freq(L, 0.5, 1.2)
check('pitch saw note 108 (octave compensation)', abs(f / 261.63 - 1) < 0.02,
      'measured %.2f Hz expected 261.63' % f)

# low note: note 48 = C-1 = 8.18 Hz in Furnace numbering (108 = C-4)
L, R = render_case('pitchlow', note_rows(48))
f = peak_freq(L, 0.5, 2.5)
check('pitch square note 48', abs(f / 8.18 - 1) < 0.05, 'measured %.2f Hz expected 8.18' % f)

# --- ramp B attack timing ----------------------------------------------------
L, R = render_case('attfast', note_rows(108), rampB=((255, 0x7f),))
full = rms(L, 1.0, 1.5)
check('attack 0x7f settles', full > 1000.0, 'rms %.1f' % full)
L, R = render_case('attslow', note_rows(108), rampB=((255, 0x40),))
early = rms(L, 0.05, 0.15)
mid = rms(L, 0.5, 0.7)
late = rms(L, 2.0, 2.5)
check('attack 0x40 rising', late > 3.0 * early and late > 0.8 * full,
      'early %.1f mid %.1f late %.1f full %.1f' % (early, mid, late, full))

# --- OFF hard cut ------------------------------------------------------------
off_row = 12
off_t = off_row * ROW
L, R = render_case('offcut', note_rows(108, off_at=off_row, off_byte=NOTE_OFF))
before = rms(L, off_t - 0.3, off_t - 0.05)
after = rms(L, off_t + 0.1, off_t + 0.6)
check('OFF cuts dead', after < 0.01 * before,
      'before %.1f after %.1f' % (before, after))

# --- === release chain -------------------------------------------------------
rel_row = 8
rel_t = rel_row * ROW
L, R = render_case('rel', note_rows(108, off_at=rel_row, off_byte=NOTE_REL),
                   relEnable=True, rel=((0, 0x30),))
before = rms(L, rel_t - 0.3, rel_t - 0.05)
just = rms(L, rel_t + 0.05, rel_t + 0.3)
later = rms(L, rel_t + 2.0, rel_t + 2.5)
endse = rms(L, rel_t + 5.0, rel_t + 5.5)
check('=== release runs (not cut)', just > 0.4 * before,
      'before %.1f just %.1f' % (before, just))
check('=== release decays', later < 0.6 * just and endse < 0.05 * before,
      'later %.1f end %.1f' % (later, endse))

# === without release enabled must cut (like OFF)
L, R = render_case('reloff', note_rows(108, off_at=rel_row, off_byte=NOTE_REL),
                   relEnable=False)
before = rms(L, rel_t - 0.3, rel_t - 0.05)
after = rms(L, rel_t + 0.1, rel_t + 0.6)
check('=== with release disabled cuts', after < 0.01 * before,
      'before %.1f after %.1f' % (before, after))

# --- looping ramp B ----------------------------------------------------------
L, R = render_case('loop', note_rows(108), rampB=((255, 0x7f), (0, 0x40), (255, 0x40)),
                   rampBLoop=(1, 2))
wins = [rms(L, 2.0 + 0.25 * i, 2.2 + 0.25 * i) for i in range(16)]
check('looped envelope keeps oscillating', max(wins) > 2.0 * (min(wins) + 1.0),
      'min %.1f max %.1f' % (min(wins), max(wins)))

# --- volume scaling ----------------------------------------------------------
L1, _ = render_case('volfull', note_rows(108), vol=0xff)
L2, _ = render_case('volhalf', note_rows(108), vol=0x7f)
r1 = rms(L1, 1.0, 1.5); r2 = rms(L2, 1.0, 1.5)
check('volume scales output', abs(r2 / r1 - 127.0 / 255.0) < 0.08,
      'full %.1f half %.1f ratio %.3f' % (r1, r2, r2 / r1))

# --- panning -------------------------------------------------------------------
# chip law (probe_pan.cpp): left gain (pan*73)>>2 of 128, right the complement,
# pan 7 right fully muted, pan 0 left fully off; no exact centre (3.5).
# platform writePan maps Furnace panL/panR to round(panL*7/(panL+panR)).
# NOTE: the fixture's systemPan is 0.5 (see inf2 above), so the engine mixes
# the left output at MIN(1, 1-0.5) = 0.5 - wav L/R ratios below carry that
# extra 0.5 on the left. Extremes (0.0) are unaffected.
def fx_rows(fid, fval, at=4, total=PATLEN):
    rows = note_rows(108, total=total)
    rows[at] = {'fx': (fid, fval)}
    return rows

def lr_ratio(xL, xR, t0, t1):
    return rms(xL, t0, t1) / max(rms(xR, t0, t1), 1e-9)

# default channel pan (255/255) -> chip pan 4: chip L/R = 73/55, wav x0.5 (systemPan)
L, R = render_case('pandeft', note_rows(108))
ratio = lr_ratio(L, R, 1.0, 1.5)
check('default pan maps to chip pan 4', abs(ratio / (0.5 * 73/55) - 1) < 0.06,
      'L/R %.3f expect %.3f (incl. fixture systemPan 0.5)' % (ratio, 0.5 * 73/55))

# effect 0x82 (panR) = 0 -> chip pan 7: right fully muted
L, R = render_case('pan7', fx_rows(0x82, 0))
check('panR=0 -> chip pan 7 (right muted)',
      rms(R, 1.2, 2.0) < 0.01 * rms(L, 1.2, 2.0),
      'rmsL %.1f rmsR %.1f' % (rms(L, 1.2, 2.0), rms(R, 1.2, 2.0)))

# effect 0x81 (panL) = 0 -> chip pan 0: left fully off
L, R = render_case('pan0', fx_rows(0x81, 0))
check('panL=0 -> chip pan 0 (left muted)',
      rms(L, 1.2, 2.0) < 0.01 * rms(R, 1.2, 2.0),
      'rmsL %.1f rmsR %.1f' % (rms(L, 1.2, 2.0), rms(R, 1.2, 2.0)))

# effect 0x80 (linear pan) = 128 (centre): engine split 254/255 -> chip pan 3 (54/74), wav x0.5
L, R = render_case('panctr', fx_rows(0x80, 128))
ratio = lr_ratio(L, R, 1.2, 2.0)
check('linear pan 128 -> chip pan 3', abs(ratio / (0.5 * 54/74) - 1) < 0.06,
      'L/R %.3f expect %.3f (incl. fixture systemPan 0.5)' % (ratio, 0.5 * 54/74))

# --- samples (PCM partials) + partial macros -----------------------------------
# one 2048-sample page with 32 sine cycles, looped, centerRate 32000:
# at note 108 the advance is 1 sample/frame -> 32 cycles / 2048 frames = 500 Hz.
SINE32 = [int(round(16000 * math.sin(2 * math.pi * 32 * i / 2048))) for i in range(2048)]

# useSample on, no Type macro -> the sample plays
L, R = render_case('pcmplay', note_rows(108), useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True)
f = peak_freq(L, 1.0, 2.0)
check('PCM sample plays at native rate', abs(f - 500) < 15 and rms(L, 1.0, 2.0) > 100,
      'f %.1f rms %.1f' % (f, rms(L, 1.0, 2.0)))

def harm_ratio(x, t0, t1, f0):
    # 2nd harmonic magnitude relative to the fundamental:
    # a 50% square has none, a sawtooth has ~1/2
    a = int(t0 * SR); b = int(t1 * SR)
    seg = np.asarray(x[a:b], dtype=np.float64)
    seg = (seg - np.mean(seg)) * np.hanning(len(seg))
    F = np.abs(np.fft.rfft(seg))
    res = SR / float(len(seg))
    def mag(f):
        i = int(round(f / res))
        return float(np.max(F[max(0, i - 1):i + 2]))
    m1 = mag(f0)
    return mag(2 * f0) / m1 if m1 > 0 else 0.0

# Type macro (Ex1=5) WITHOUT useSample: square (slider), then saw live
L, R = render_case('typemacro', note_rows(108), macros=[(5, [0, 1], 30)])
h1 = harm_ratio(L, 0.15, 0.45, 261.63); h2 = harm_ratio(L, 1.2, 2.0, 261.63)
check('type macro switches square->saw live', h1 < 0.18 and h2 > 0.25,
      '2nd harmonic %.2f -> %.2f expect ~0 -> ~0.5' % (h1, h2))

# Type macro WITH useSample: ignored - the sample always plays
L, R = render_case('typemacroin', note_rows(108), useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True, macros=[(5, [0], 0)])
f = peak_freq(L, 0.5, 1.5)
check('type macro ignored with useSample', abs(f - 500) < 15, 'f %.1f' % f)

# cutoff macro (Ex2=6) [0] overrides the instrument cutoff 255 -> silent
L, R = render_case('cutmacro', note_rows(108), macros=[(6, [0], 0)])
check('cutoff macro applies', rms(L, 0.5, 1.0) < 1.0, 'rms %.2f' % rms(L, 0.5, 1.0))

# ring macro (Ex7=18) [1] on slot 0 (even): dry output dropped -> silent
L, R = render_case('ringmacro', note_rows(108), macros=[(18, [1], 0)])
check('ring macro applies', rms(L, 0.5, 1.0) < 1.0, 'rms %.2f' % rms(L, 0.5, 1.0))

# single pan macro (PanL=12) [0] -> chip pan 0: left silent, right full
L, R = render_case('panmacro', note_rows(108), macros=[(12, [0], 0)])
check('pan macro applies', rms(L, 0.5, 1.0) < 1.0 and rms(R, 0.5, 1.0) > 100,
      'rmsL %.1f rmsR %.1f' % (rms(L, 0.5, 1.0), rms(R, 0.5, 1.0)))

# ramp A level macro (Ex5=16) [255,0] delay 30 with ins cutoff 0x40:
# early the macro saturates the cutoff open (loud), late it holds 0 (quiet)
L, R = render_case('rampamacro', note_rows(108), cutoff=0x40, rampA=((255, 0x7f),),
                   macros=[(16, [255, 0], 30)])
early = rms(L, 0.1, 0.4); late = rms(L, 1.2, 2.0)
check('ramp A level macro overrides chain', late < 0.02 * early,
      'early %.1f late %.1f' % (early, late))

# ramp A rate macro (Ex8=19): a frozen stage rate (0) in the chain is
# overridden fast - the filter ramp (ramp A offsets the cutoff) opens
L, R = render_case('rampafrozen', note_rows(108), cutoff=0x40, rampA=((255, 0),))
q = rms(L, 0.3, 0.8)
L, R = render_case('rampafast', note_rows(108), cutoff=0x40, rampA=((255, 0),),
                   macros=[(19, [127], 0)])
o = rms(L, 0.3, 0.8)
check('ramp A rate macro (Ex8) overrides stage rate', o > 500 and o > 3.0 * q,
      'frozen rms %.0f override rms %.0f' % (q, o))

# ramp B rate macro (Ex9=20): a frozen amplitude stage overridden fast
L, R = render_case('rampbfrozen', note_rows(108), rampB=((255, 0),))
q = rms(L, 0.3, 0.8)
L, R = render_case('rampbfast', note_rows(108), rampB=((255, 0),),
                   macros=[(20, [127], 0)])
o = rms(L, 0.3, 0.8)
check('ramp B rate macro (Ex9) overrides stage rate', o > 1000 and o > 20.0 * q,
      'frozen rms %.0f override rms %.0f' % (q, o))

# --- samples under the magnifier: loop modes, depths, ROM packing -------------
def sine16(n, cycles, amp=16000):
    return [int(round(amp * math.sin(2 * math.pi * cycles * i / n))) for i in range(n)]

def slope(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b]
    t = np.arange(len(seg), dtype=np.float64)
    return float(np.polyfit(t, seg, 1)[0])

# loopStart: the chip loops at its window base and has no loop-start
# register, so the loop start is ignored (editor warns) and the sample
# loops its prefix [0, loopEnd) from the very beginning.
intro = sine16(1024, 8)      # 250 Hz at advance 1 if it were played
segdata = sine16(3072, 48)   # 500 Hz at advance 1
L, R = render_case('loopstart', note_rows(108),
                   sampleList=[{'data': intro + segdata, 'rate': 32000, 'loop': (1024, 4096, 0)}],
                   useSample=True)
f = peak_freq(L, 0.01, 0.04)
check('loopStart ignored: intro plays from the start', abs(f - 250) < 40, 'early f %.0f expect ~250 (intro)' % f)

# pingpong loop: sawtooth ramp forth, then back (slope sign flips).
# short 256-sample segment (63 Hz cycle) so the engine's ~13 Hz output
# DC high-pass (blip_set_dc) does not flatten the ramp.
ramp = [int(round(30000 * i / 255)) - 15000 for i in range(256)]
L, R = render_case('pingpong', note_rows(108),
                   sampleList=[{'data': ramp, 'rate': 32000, 'loop': (0, 256, 2)}],
                   useSample=True)
s1 = slope(L, 0.0044, 0.0075); s2 = slope(L, 0.0094, 0.0144)
check('pingpong loop degrades to forward loop', s1 > 3.0 and s2 > 3.0,
      'pass1 slope %.2f pass2 slope %.2f (both forward)' % (s1, s2))

# backward loop: segment reversed from the start
L, R = render_case('backloop', note_rows(108),
                   sampleList=[{'data': ramp, 'rate': 32000, 'loop': (0, 256, 1)}],
                   useSample=True)
s1 = slope(L, 0.0044, 0.0075)
check('backward loop degrades to forward loop', s1 > 3.0, 'slope %.2f (forward)' % s1)

# one-shot: sounds for its length, then the window's zero padding to the
# window end (3072 samples in a 4096 window: silence from 96 ms)
L, R = render_case('oneshot3072', note_rows(108),
                   sampleList=[{'data': sine16(3072, 48), 'rate': 32000, 'loop': None}],
                   useSample=True)
a = rms(L, 0.01, 0.08); b = rms(L, 0.18, 0.35)
check('one-shot 3072: content then window-tail silence', a > 500 and b < 2.0,
      'body rms %.0f tail rms %.2f' % (a, b))

# sample rate / note pitch law for PCM (advance = rate * freq ratio)
d2205 = sine16(2205, 10)
L, R = render_case('rate22050', note_rows(108),
                   sampleList=[{'data': d2205, 'rate': 22050, 'loop': (0, 2205, 0)}],
                   useSample=True)
f = peak_freq(L, 0.5, 1.5)
check('PCM centerRate 22050 at note 108', abs(f - 100) < 8, 'f %.1f expect 100 (window lines every 7.8 Hz)' % f)
L, R = render_case('rate22050b', note_rows(120),
                   sampleList=[{'data': d2205, 'rate': 22050, 'loop': (0, 2205, 0)}],
                   useSample=True)
f = peak_freq(L, 0.5, 1.5)
check('PCM centerRate 22050 at note 120', abs(f - 200) < 8, 'f %.1f expect 200' % f)

# 8-bit depth samples are widened to the log ROM
data8 = [int(round(64 * math.sin(2 * math.pi * 32 * i / 2048))) for i in range(2048)]
L, R = render_case('depth8', note_rows(108),
                   sampleList=[{'data8': data8, 'rate': 32000, 'loop': (0, 2048, 0)}],
                   useSample=True)
f = peak_freq(L, 0.5, 1.5)
check('8-bit sample plays', abs(f - 500) < 10 and rms(L, 0.5, 1.5) > 800,
      'f %.0f rms %.0f' % (f, rms(L, 0.5, 1.5)))

# an empty sample between two real ones must be silent, not alias the next
L, R = render_case('emptymid', note_rows(108), useSample=True, initSample=1,
                   sampleList=[{'data': sine16(2048, 32), 'rate': 32000, 'loop': (0, 2048, 0)},
                               {'data': [], 'rate': 32000, 'loop': None},
                               {'data': sine16(2048, 16), 'rate': 32000, 'loop': (0, 2048, 0)}])
check('empty sample silent (shared silent page)', rms(L, 0.3, 1.0) < 1.0,
      'rms %.2f' % rms(L, 0.3, 1.0))

# note map selects the sample per note
nmap = [0] * 180; nmap[108] = 1
L, R = render_case('notemap', note_rows(108), useSample=True, noteMap=nmap,
                   sampleList=[{'data': sine16(2048, 32), 'rate': 32000, 'loop': (0, 2048, 0)},
                               {'data': sine16(2048, 16), 'rate': 32000, 'loop': (0, 2048, 0)}])
f = peak_freq(L, 0.5, 1.5)
check('note map selects sample 1 at note 108', abs(f - 250) < 10, 'f %.0f expect 250' % f)

# a sample too big for the wave ROM (window > 128 pages) is not
# loaded: complete silence, never a synth fallback
big = sine16(270000, 4228)
L, R = render_case('oversized', note_rows(108),
                   sampleList=[{'data': big, 'rate': 32000, 'loop': (0, 270000, 0)}],
                   useSample=True)
check('oversized sample silent (not loaded)', rms(L, 0.5, 1.5) < 1.0,
      'rms %.2f' % rms(L, 0.5, 1.5))

# the largest window (128 pages = 262144 samples) fits the 1 MiB ROM
L, R = render_case('bigfit', note_rows(108), useSample=True,
                   sampleList=[{'data': sine16(200000, 6250), 'rate': 32000,
                                'loop': (0, 200000, 0)}])
f = peak_freq(L, 0.5, 1.5)
check('200000-sample loop fits 1 MiB ROM', abs(f - 1000) < 15 and rms(L, 0.5, 1.5) > 500,
      'f %.0f rms %.0f' % (f, rms(L, 0.5, 1.5)))

# ROM packing exhaustion: the second sample's window no longer fits
# after the first one - not loaded, silent (first sample unaffected)
L, R = render_case('packfull', note_rows(108), useSample=True, initSample=1,
                   sampleList=[{'data': sine16(131072, 2048), 'rate': 32000,
                                'loop': (0, 131072, 0)},
                               {'data': sine16(200000, 3125), 'rate': 32000,
                                'loop': (0, 200000, 0)}])
check('sample that no longer fits is silent', rms(L, 0.5, 1.0) < 1.0,
      'rms %.2f' % rms(L, 0.5, 1.0))

# LA32 stored format (depth 18): raw chip ROM pairs encoded with the
# 14-bit log law - the editor format named "LA32"
def la32_pairs(vals):
    out = bytearray()
    for m in vals:
        lg = 0
        if m != 0:
            v = 16383 + 1024 * math.log2(abs(m) / 32767)
            lg = int(round(max(0, min(16383, v))))
        out.append((128 if m < 0 else 0) | ((lg >> 6) & 0x7f))
        out.append(((lg >> 13) & 1) << 6 | (lg & 0x3f))
    return bytes(out)

L, R = render_case('la32fmt', note_rows(108), useSample=True,
                   sampleList=[{'dataLA32': la32_pairs(sine16(2048, 32)),
                                'count': 2048, 'rate': 32000, 'loop': (0, 2048, 0)}])
f = peak_freq(L, 0.5, 1.5)
check('LA32-format sample plays', abs(f - 500) < 15 and rms(L, 0.5, 1.5) > 800,
      'f %.0f rms %.0f' % (f, rms(L, 0.5, 1.5)))

# level staging: PCM sine peak vs synth square RMS at the same settings
# (core-level staging measured 1.0006 in probe_pcm; use AC signals because
# the engine output high-pass eats DC)
L, R = render_case('pcsinepeak', note_rows(108),
                   sampleList=[{'data': sine16(2048, 32, 16384), 'rate': 32000, 'loop': (0, 2048, 0)}],
                   useSample=True)
pcm_peak = float(np.max(np.abs(L[int(0.5 * SR):int(1.5 * SR)])))
L2, R2 = render_case('sqpeak', note_rows(108))
sq_rms = rms(L2, 0.5, 1.5)
ratio = pcm_peak / sq_rms if sq_rms > 0 else 0
check('PCM staging matches synth square', 0.88 < ratio < 1.14,
      'pcm peak %.0f sq rms %.0f ratio %.3f' % (pcm_peak, sq_rms, ratio))

# tiled loop seam: 3000-cycle in a 4096 window is crossfaded, no wrap click
L, R = render_case('seamfade', note_rows(108),
                   sampleList=[{'data': sine16(3000, 50), 'rate': 32000, 'loop': (0, 3000, 0)}],
                   useSample=True)
segw = L[int(0.3 * SR):int(0.8 * SR)]
peak = float(np.max(np.abs(segw)))
maxstep = float(np.max(np.abs(np.diff(segw)))) if len(segw) > 1 else 0.0
f = peak_freq(L, 0.3, 0.8)
check('loop seam crossfaded (no wrap click)', maxstep < 0.32 * peak and abs(f - 533.3) < 12,
      'f %.0f peak %.0f maxstep %.0f (%.2f of peak)' % (f, peak, maxstep, maxstep / peak if peak else 0))

# window alignment: the second sample needs a 2-page window; if it is
# packed right after a 1-page sample without aligning the cursor to the
# window size, the chip reads the window base page (aligned down) and
# plays the previous sample's page first.
L, R = render_case('alignpack', note_rows(108), useSample=True, initSample=1,
                   sampleList=[{'data': [0] * 2048, 'rate': 32000, 'loop': (0, 2048, 0)},
                               {'data': sine16(4096, 16), 'rate': 32000, 'loop': (0, 4096, 0)}])
a = rms(L, 0.02, 0.06)
check('window packing aligns cursor to window size', a > 500,
      'early rms %.0f (buggy packing plays the silent page first)' % a)

# --- cutoff 0 is silent (documented chip behaviour) --------------------------
L, R = render_case('cut0', note_rows(108), cutoff=0)
check('cutoff 0 silent', rms(L, 0.5, 1.0) < 1.0, 'rms %.2f' % rms(L, 0.5, 1.0))

print()
if fails:
    print('FAILED:', ', '.join(fails))
    sys.exit(1)
print('ALL PASS')
