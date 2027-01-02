#!/usr/bin/env python3
# Headless render checks for the Furnace LA32 platform (synth partials, v1).
#
# Builds minimal .fur modules with one Roland LA32 system (32 channels,
# defID 0x201) and a DIV_INS_LA32 instrument (feature "LA" v1), renders them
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
              noteMap=None, patchbay=None, wavetables=None, useWavetable=False,
              ins2b=None, tuning=440.0):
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
    inf2 += struct.pack('<f', tuning) + b'\x01' + struct.pack('<f', 1.0)
    inf2 += struct.pack('<HH', 32, 1) + struct.pack('<HH', 0x201, 32) + struct.pack('<fff', 1.0, 0.5, 0.0)
    if patchbay is None:
      inf2 += struct.pack('<I', 0) + b'\x01'
    else:
      # manual patchbay: entries are (srcSys<<20)|(srcSub<<16)|destSub
      inf2 += struct.pack('<I', len(patchbay))
      for e in patchbay:
        inf2 += struct.pack('<I', e)
      inf2 += b'\x00'
    inf2 += b'\x01' + struct.pack('<I', 1) + struct.pack('<I', 0)
    inf2 += b'\x02' + struct.pack('<I', 1) + struct.pack('<I', 0)
    nins = 2 if ins2b is not None else 1
    inf2 += b'\x04' + struct.pack('<I', nins) + struct.pack('<I', 0) * nins
    waves = wavetables or []
    waveSlotBase = len(inf2) + 5
    inf2 += b'\x05' + struct.pack('<I', len(waves)) + b'\x00' * (4 * len(waves))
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

    flags = (wave & 3) | (4 if ring else 0) | ((outputPair & 3) << 3) | (32 if useWavetable else 0)
    lafeat = (bytes([1, cutoff & 255, pulseWidth & 255, resonance & 255, resDecay & 255,
                     flags & 255, 1 if relEnable else 0]) +
              chain_bytes(rampA, rampALoop[0], rampALoop[1]) +
              chain_bytes(rampB, rampBLoop[0], rampBLoop[1]) +
              chain_bytes(rel, relLoop[0], relLoop[1]))
    ins2 = struct.pack('<HH', 260, 0x201) + feat(b'NA', cstr('tone')) + feat(b'LA', lafeat)
    if useSample:
        # SM feature: initSample, flags (useSample=2, useNoteMap=1), waveLen, note map
        sm = struct.pack('<hBB', initSample, 2 | (1 if noteMap is not None else 0), 0)
        if noteMap is not None:
            # file version 244 stores note-map entries for notes 60..179 only;
            # entries are (freq, map) pairs with freq stored minus 60 (the
            # reader adds it back). a plain int entry means sample index with
            # freq = the row note itself; a (freq, map) tuple sets both.
            for nn in range(60, 180):
                e = noteMap[nn] if nn < len(noteMap) else 0
                if isinstance(e, (tuple, list)):
                    sm += struct.pack('<hh', e[0] - 60, e[1])
                else:
                    sm += struct.pack('<hh', nn - 60, e)
        ins2 += feat(b'SM', sm)
    if macros:
        # MA feature: u16 header len 8, macro records
        # [type][len][loop][rel][mode][open|wordSize][delay][speed] + u8 vals
        def mac_rec(t, vals, delay=0, loop=255, speed=1):
            return bytes([t, len(vals), loop & 255, 255, 0, 0, delay & 255, speed & 255] + [v & 255 for v in vals])
        def mac_all(m):
            return mac_rec(m[0], m[1], m[2] if len(m) > 2 else 0,
                           m[3] if len(m) > 3 else 255, m[4] if len(m) > 4 else 1)
        ma = struct.pack('<H', 8) + b''.join(mac_all(m) for m in macros) + b'\xff'
        ins2 += feat(b'MA', ma)
    ins2 += b'EN'
    ins2b_bytes = None
    if ins2b is not None:
        # second instrument (for instrument-change tests): dict with any of
        # cutoff/pulseWidth/resonance/resDecay/wave/ring/outputPair/useWavetable/name
        bfl = (ins2b.get('wave', 0) & 3) | (4 if ins2b.get('ring', False) else 0) \
            | ((ins2b.get('outputPair', 0) & 3) << 3) | (32 if ins2b.get('useWavetable', False) else 0)
        bla = (bytes([1, ins2b.get('cutoff', cutoff) & 255, ins2b.get('pulseWidth', pulseWidth) & 255,
                      ins2b.get('resonance', resonance) & 255, ins2b.get('resDecay', resDecay) & 255,
                      bfl & 255, 1 if relEnable else 0]) +
               chain_bytes(rampA, rampALoop[0], rampALoop[1]) +
               chain_bytes(rampB, rampBLoop[0], rampBLoop[1]) +
               chain_bytes(rel, relLoop[0], relLoop[1]))
        ins2b_bytes = struct.pack('<HH', 260, 0x201) + feat(b'NA', cstr(ins2b.get('name', 'tone2'))) + feat(b'LA', bla) + b'EN'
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
            ins = spec.get('ins', None)
            v = spec.get('vol', None)
            fx = spec.get('fx', None)
            mask = 0
            if note is not None: mask |= 1
            if ins is not None: mask |= 2
            if n == 0: mask |= 2 | 4
            if v is not None and n > 0: mask |= 4
            if fx is not None and n > 0: mask |= 8 | 16
            if mask == 0:
                pat += bytes([0]); n += 1; continue
            pat += bytes([mask])
            if mask & 1:
                pat += bytes([int(note) & 255])
            if mask & 2: pat += bytes([(ins if ins is not None else 0) & 255])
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
    ins2b_pos = None
    if ins2b_bytes is not None:
        ins2b_pos = len(out); out += chunk(b'INS2', ins2b_bytes)
    wave_positions = []
    for wv in waves:
        wave_positions.append(len(out))
        wdata = wv['data']
        wbody = cstr(wv.get('name', 'w')) + struct.pack('<iii', len(wdata), wv.get('min', 0), wv.get('max', 255)) + struct.pack('<%di' % len(wdata), *wdata)
        out += chunk(b'WAVE', wbody)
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
    inslist_ptr = find_ptr(b'\x04' + struct.pack('<I', nins))
    patch(inslist_ptr, ins2_pos)
    if ins2b_pos is not None:
        patch(inslist_ptr + 4, ins2b_pos)
    for j, p in enumerate(smp2_positions):
        struct.pack_into('<I', out, inf2_pos + 8 + sampleSlotBase + 4 * j, p)
    for j, p in enumerate(wave_positions):
        struct.pack_into('<I', out, inf2_pos + 8 + waveSlotBase + 4 * j, p)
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

# sample map freq column: the row for the played note sets the note the
# sample sounds at, independent of the pattern note. row 108 maps to
# freq 96 (one octave down) -> the 500 Hz loop must sound at 250 Hz.
mapdown = [0] * 180; mapdown[108] = (96, 0)
L, R = render_case('mapfreq', note_rows(108), useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True, noteMap=mapdown)
f = peak_freq(L, 1.0, 2.0)
check('sample map freq remaps pitch (108->96)', abs(f - 250) < 12,
      'f %.1f expect 250' % f)

# identity freq in the map must not change anything
mapident = [0] * 180; mapident[108] = (108, 0)
L, R = render_case('mapident', note_rows(108), useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True, noteMap=mapident)
f = peak_freq(L, 1.0, 2.0)
check('sample map identity freq keeps pitch', abs(f - 500) < 15, 'f %.1f' % f)

# arpeggio rides on the mapped note: 0,+12 over pattern 108 with delta -12
# alternates 250/500 Hz (legato arrives in pattern space, delta converts)
rows = note_rows(108); rows[4] = {'fx': (0x00, 0x0c)}
L, R = render_case('maparp', rows, useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True, noteMap=mapdown)
mafs = [peak_freq(L, 0.55 + 0.03 * i, 0.58 + 0.03 * i) for i in range(40)]
check('arpeggio over mapped note alternates 250/500',
      any(210 < x < 290 for x in mafs) and any(450 < x < 560 for x in mafs),
      'min %.0f max %.0f' % (min(mafs), max(mafs)))

# tone portamento target is pattern-space too: porta to 120 with delta
# -12 settles on effective 108 -> 500 Hz (not 1000)
rows = note_rows(108); rows[4] = {'note': 120, 'fx': (0x03, 0x20)}
L, R = render_case('mapporta', rows, useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True, noteMap=mapdown)
f = peak_freq(L, 1.5, 2.0)
check('tone porta target converts through map delta', abs(f - 500) < 15,
      'f %.1f expect 500' % f)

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

# volume macro (VOL=0) with a multi-stage ramp B chain: [255,0] ducking
L, R = render_case('volmulti', note_rows(108), rampB=((200, 0x7f), (255, 0x7f)),
                   macros=[(0, [255, 0], 30)])
e = rms(L, 0.15, 0.45); l = rms(L, 1.2, 2.0)
check('volume macro ducks multi-stage ramp B', e > 1000 and l < 0.02 * e,
      'early %.0f late %.1f' % (e, l))

# control: single-stage ramp B, same volume macro
L, R = render_case('volsingle', note_rows(108), macros=[(0, [255, 0], 30)])
e = rms(L, 0.15, 0.45); l = rms(L, 1.2, 2.0)
check('volume macro ducks single-stage ramp B', e > 1000 and l < 0.02 * e,
      'early %.0f late %.1f' % (e, l))

# pattern volume column drop to 0 mid-note with a multi-stage ramp B
rows = note_rows(108); rows[8] = {'vol': 0}
L, R = render_case('volpatmulti', rows, rampB=((200, 0x7f), (255, 0x7f)))
e = rms(L, 0.15, 0.45); l = rms(L, 1.2, 2.0)
check('pattern volume ducks multi-stage ramp B', e > 1000 and l < 0.05 * e,
      'early %.0f late %.1f' % (e, l))

# three-stage ramp B chain + volume macro (delay holds 255 first)
L, R = render_case('vol3stage', note_rows(108),
                   rampB=((200, 0x7f), (255, 0x7f), (255, 0x7f)),
                   macros=[(0, [255, 0], 30)])
e = rms(L, 0.15, 0.45); l = rms(L, 1.2, 2.0)
check('volume macro ducks three-stage ramp B', e > 1000 and l < 0.02 * e,
      'early %.0f late %.1f' % (e, l))

# output pairs are real channels now (pair p -> master 2p/2p+1): pair 2
# is dropped by the stereo CLI export instead of being summed in
L, R = render_case('pair2drop', note_rows(108), outputPair=2)
check('output pair 2 not summed into stereo', rms(L, 0.5, 1.5) < 1.0 and rms(R, 0.5, 1.5) < 1.0,
      'rmsL %.2f rmsR %.2f' % (rms(L, 0.5, 1.5), rms(R, 0.5, 1.5)))

# ...but patchbay-routed to master 0/1 it sounds there (pair 2 left =
# chip output 4, right = output 5)
L, R = render_case('pair2route', note_rows(108), outputPair=2,
                   patchbay=[(4 << 16) | 0, (5 << 16) | 1])
check('output pair 2 routable to master 0/1', rms(L, 0.5, 1.5) > 1000.0,
      'rmsL %.2f rmsR %.2f' % (rms(L, 0.5, 1.5), rms(R, 0.5, 1.5)))

# looping volume macro [255,0] against a slow second stage: the volume
# rescale must move promptly, not at the stage rate - at the stage rate
# the counter just averages the toggling targets and the macro vanishes
L, R = render_case('volloopx', note_rows(108), vol=0xff,
                   rampB=((255, 0x7f), (255, 0x30)),
                   macros=[(0, [255, 0], 0, 0)])
r = rms(L, 1.0, 3.0)
check('looping volume macro not low-passed by slow stage', 2000 < r < 3800,
      'rms %.0f expect ~3100 (toggling 255/0), ~4400 if averaged' % r)

# --- pitch effects -------------------------------------------------------------
# frequency effects reach the platform as DIV_CMD_PITCH (vibrato, E5xx),
# DIV_CMD_NOTE_PORTA (01xy/02xy/03xy/E1xy/E2xy) and DIV_CMD_LEGATO (0xy
# arpeggio); before they were implemented, none of them had any effect.
def fxrow(fx, at=4, note=None):
    rows = note_rows(108)
    r = {'fx': fx}
    if note is not None: r['note'] = note
    rows[at] = r
    return rows

# pitch slide up (01xx): 261 Hz early, runs away upward
L, R = render_case('slideup', fxrow((0x01, 0x40)))
fe = peak_freq(L, 0.1, 0.4); fl = peak_freq(L, 2.0, 2.5)
check('pitch slide up (01xx)', abs(fe - 261.6) < 12 and fl > 3000,
      'early %.1f late %.1f' % (fe, fl))

# pitch slide down (02xx): collapses to the pitch floor
L, R = render_case('slidedn', fxrow((0x02, 0x40)))
fl = peak_freq(L, 2.0, 2.5)
check('pitch slide down (02xx)', fl < 30, 'late %.1f' % fl)

# tone portamento (03xx) to note 120 at row 4: settles on 523.25 Hz and stops
L, R = render_case('toneporta', fxrow((0x03, 0x20), note=120))
f = peak_freq(L, 1.5, 2.0)
check('tone portamento (03xx) reaches target', abs(f - 523.25) < 12, 'f %.1f' % f)

# vibrato (04xx, rate 8 depth F): measured freq wobbles around the note
L, R = render_case('vibrato', fxrow((0x04, 0x8f)))
vfs = [peak_freq(L, 0.8 + 0.05 * i, 0.9 + 0.05 * i) for i in range(33)]
check('vibrato (04xx) modulates pitch', max(vfs) - min(vfs) > 12 and
      245 < sum(vfs) / len(vfs) < 285,
      'min %.1f max %.1f mean %.1f' % (min(vfs), max(vfs), sum(vfs) / len(vfs)))

# arpeggio (0xy: 0,+12): short windows alternate 261/523 Hz
L, R = render_case('arp', fxrow((0x00, 0x0c)))
afs = [peak_freq(L, 0.55 + 0.03 * i, 0.58 + 0.03 * i) for i in range(40)]
check('arpeggio (0xy) alternates notes',
      any(245 < x < 285 for x in afs) and any(490 < x < 560 for x in afs),
      'min %.0f max %.0f' % (min(afs), max(afs)))

# fine pitch (E5xx = FF: +127/128 semitone ~= x1.057 -> ~277 Hz)
L, R = render_case('epitch', fxrow((0xe5, 0xff)))
f = peak_freq(L, 1.0, 1.5)
check('fine pitch (E5xx) shifts pitch', 268 < f < 292, 'f %.1f' % f)

# shortcut slides E1xC/E2xC: exactly one octave up/down, then stop
L, R = render_case('e1up', fxrow((0xe1, 0x4c)))
f = peak_freq(L, 1.4, 1.9)
check('shortcut slide up (E1xy) octave', abs(f - 523.25) < 12, 'f %.1f' % f)
L, R = render_case('e2dn', fxrow((0xe2, 0x4c)))
f = peak_freq(L, 1.4, 1.9)
check('shortcut slide down (E2xy) octave', abs(f - 130.81) < 12, 'f %.1f' % f)

# arp macro (type 1, [0,12] looping) and pitch macro (type 4, +128 = +1
# semitone) go through tick(); they worked before, keep them covered
L, R = render_case('macarp', note_rows(108), macros=[(1, [0, 12], 0, 0)])
mfs = [peak_freq(L, 0.55 + 0.03 * i, 0.58 + 0.03 * i) for i in range(40)]
check('arp macro alternates notes',
      any(245 < x < 285 for x in mfs) and any(490 < x < 560 for x in mfs),
      'min %.0f max %.0f' % (min(mfs), max(mfs)))
L, R = render_case('macpitch', note_rows(108), macros=[(4, [128])])
f = peak_freq(L, 1.0, 1.5)
check('pitch macro shifts pitch', 268 < f < 292, 'f %.1f' % f)

# pitch slide on a PCM partial moves the sample rate too (500 Hz sine)
rows = fxrow((0x01, 0x10))
L, R = render_case('pcmslide', rows, useSample=True, sampleData=SINE32,
                   sampleRate=32000, sampleLoop=True)
fe = peak_freq(L, 0.15, 0.4); fl = peak_freq(L, 0.9, 1.4)
check('pitch slide moves PCM rate', abs(fe - 500) < 20 and fl > fe * 1.12,
      'early %.1f late %.1f' % (fe, fl))

# --- LA32 pattern effects (20xx-29xx) ----------------------------------------
def fxseq(pairs, total=PATLEN):
    rows = note_rows(108, total=total)
    for at, fx in pairs:
        rows[at] = {'fx': fx}
    return rows

def harmk(x, t0, t1, k, f0=261.63):
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b] * np.hanning(b - a)
    F = np.abs(np.fft.rfft(seg))
    res = SR / float(len(seg))
    def mag(f):
        i = int(round(f / res))
        return float(np.max(F[max(0, i - 1):i + 2]))
    m1 = mag(f0)
    return mag(k * f0) / m1 if m1 > 0 else 0.0

# 20xx mode: square -> saw live (2nd harmonic appears), persists over a
# retrigger at row 20
rows = fxseq([(4, (0x20, 0x01))])
rows[20] = {'note': 108}
L, R = render_case('mode20', rows)
h1 = harm_ratio(L, 0.15, 0.4, 261.63)
h2 = harm_ratio(L, 1.0, 1.5, 261.63)
h3 = harm_ratio(L, 3.0, 3.5, 261.63)
check('mode effect 20xx square->saw (live + persists)', h1 < 0.05 and h2 > 0.25 and h3 > 0.25,
      'harm early %.2f live %.2f retrigger %.2f' % (h1, h2, h3))

# 20xx on a sample channel: wins over the instrument setup (switches the
# partial to sawtooth synth; the sample's 500 Hz sine is gone)
L, R = render_case('mode20pcm', fxseq([(4, (0x20, 0x01))]), useSample=True,
                   sampleData=SINE32, sampleRate=32000, sampleLoop=True)
f = peak_freq(L, 1.0, 1.5)
check('mode effect 20xx switches sample channel to saw',
      abs(f - 261.63) < 8 and harmk(L, 1.0, 1.5, 3) > 0.12 and rms(L, 1.0, 1.5) > 100,
      'f %.1f H3 %.3f rms %.0f' % (f, harmk(L, 1.0, 1.5, 3), rms(L, 1.0, 1.5)))

# 21xx pulse width 0x80: RMS drops (2212 -> ~1446) and even harmonics appear
L, R = render_case('pulse21', fxseq([(4, (0x21, 0x80))]))
check('pulse width effect 21xx', rms(L, 1.0, 1.5) < 1700 and harm_ratio(L, 1.0, 1.5, 261.63) > 0.4,
      'rms %.0f harm %.2f' % (rms(L, 1.0, 1.5), harm_ratio(L, 1.0, 1.5, 261.63)))

def implied_level(x, ref, t0, t1):
    return 255 + 16 * math.log2(max(rms(x, t0, t1), 0.01) / ref)

# 23xx uses the 22xx-armed rate: arm 0x40 with direction up (aims at 255,
# already there, completes at once), then 23xx target 0 decays SLOW
# (~1 s; the chain stage rate is 7F, which would finish at once)
L, R = render_case('manb22', fxseq([(4, (0x22, 0x40)), (5, (0x23, 0x00))]))
check('amplitude ramp effects 22xx+23xx use armed rate',
      rms(L, 0.7, 0.9) > 150 and rms(L, 1.8, 2.1) < 50,
      'rms mid %.0f late %.0f' % (rms(L, 0.7, 0.9), rms(L, 1.8, 2.1)))

# the 22xx direction bit writes the target byte itself: down (0xC0) aims
# the ramp at 0 and it crawls there right from the effect row, with no
# 23xx involved
L, R = render_case('manbext', fxseq([(4, (0x22, 0xc0))]))
ref = rms(L, 0.15, 0.4)
check('22xx direction aims ramp at extreme (down to 0)',
      implied_level(L, ref, 0.6, 0.75) > 170 and implied_level(L, ref, 1.7, 1.9) < 60,
      'implied %.0f -> %.0f' % (implied_level(L, ref, 0.6, 0.75),
                                 implied_level(L, ref, 1.7, 1.9)))

# while a target is active the direction bit does not retarget: aiming
# up mid-decay (row 6) must not stick - the implied level keeps falling
# (had it retargeted to 255 at row 6, the level would be back at ~255 by
# the check window instead of ~105)
L, R = render_case('manbign', fxseq([(4, (0x22, 0xc0)), (6, (0x22, 0x40))]))
ref = rms(L, 0.15, 0.4)
check('22xx direction ignored while ramp target active',
      implied_level(L, ref, 1.0, 1.15) < 160,
      'implied %.0f expect ~105 (still decaying)' % implied_level(L, ref, 1.0, 1.15))

# 22xx rate while a ramp is running applies at once: slowing the decay
# from 0x40 to 0x30 mid-ramp keeps the implied level far up at 1.7 s
# (without the reprogram the 0x40 decay would have finished by ~1.6 s)
L, R = render_case('manbslow', fxseq([(4, (0x22, 0xc0)), (7, (0x22, 0xb0))]))
ref = rms(L, 0.15, 0.4)
i1, i2 = implied_level(L, ref, 0.6, 0.75), implied_level(L, ref, 1.7, 1.9)
check('22xx rate applies to running ramp at once', i2 > 90 and i2 < i1,
      'implied level %.0f -> %.0f' % (i1, i2))

# 22xx/24xx on the same row as a note: playback dispatches effects
# before the note-on, so the rate must be captured at key-on and applied
# to the new note's chain stages AFTER the first (the attack stage keeps
# the instrument rate). the next note without the effect is back to the
# instrument rates. module repro: notes retrigger every row on the
# (255,127)->(215,59)->(156,39)->(0,21) chain, 22xx on a note row.
def notes_every_row(fx_row=None, fx=None, total=12):
    rows = [{'note': 108} for _ in range(total)]
    if fx is not None:
        rows[fx_row] = {'note': 108, 'fx': fx}
    return rows

CH = dict(rampB=((255, 127), (215, 59), (156, 39), (0, 21)))
L0, _ = render_case('manbnote0', notes_every_row(), **CH)
L1, _ = render_case('manbnote7f', notes_every_row(5, (0x22, 0x7f)), **CH)
L2, _ = render_case('manbnote20', notes_every_row(5, (0x22, 0x20)), **CH)
s5 = lambda x: rms(x, 5 * 0.12, 5 * 0.12 + 0.02)
e5 = lambda x: rms(x, 6 * 0.12 - 0.02, 6 * 0.12)
r6 = lambda x: rms(x, 6 * 0.12, 7 * 0.12)
check('22xx on note row: attack unchanged, later stages take the rate',
      s5(L2) > 0.7 * s5(L0) and e5(L1) < 0.1 * e5(L0) and e5(L2) > 1.3 * e5(L0),
      'start %.0f/%.0f end %.0f (7f) %.0f (20) vs %.0f ctrl' % (s5(L0), s5(L2), e5(L1), e5(L2), e5(L0)))
check('22xx on note row does not carry to the next note',
      abs(r6(L2) - r6(L0)) < 0.05 * r6(L0),
      'next row rms %.0f vs ctrl %.0f' % (r6(L2), r6(L0)))

# 24xx on a note row, symmetric: the filter chain's second stage (level
# 200 at the instrument rate 7F) crawls at the 24xx rate instead
rows_a = [{'note': 108}, {'note': 108, 'fx': (0x24, 0x20)}] + [{} for _ in range(14)]
rows_c = [{'note': 108}, {'note': 108}] + [{} for _ in range(14)]
FA = dict(cutoff=0x40, rampA=((0, 0), (200, 0x7f)))
LA, _ = render_case('mana24note', rows_a, **FA)
LC, _ = render_case('mana24ctrl', rows_c, **FA)
check('24xx on note row slows later filter stages',
      rms(LA, 0.35, 0.6) < 0.6 * rms(LC, 0.35, 0.6),
      'rms %.0f vs ctrl %.0f' % (rms(LA, 0.35, 0.6), rms(LC, 0.35, 0.6)))

# 24xx arm + 25xx filter ramp target: cutoff opens (RMS up ~1.4x)
L, R = render_case('mana25', fxseq([(4, (0x24, 0x7f)), (5, (0x25, 0x60))]), cutoff=0x80)
check('filter ramp effects 24xx+25xx', rms(L, 1.2, 1.7) > 1.25 * rms(L, 0.15, 0.4),
      'rms early %.0f late %.0f' % (rms(L, 0.15, 0.4), rms(L, 1.2, 1.7)))

# 26xx cutoff 0: silent from the effect row on
L, R = render_case('cut26', fxseq([(4, (0x26, 0x00))]))
check('cutoff effect 26xx', rms(L, 0.15, 0.4) > 1000 and rms(L, 1.0, 1.5) < 1.0,
      'rms early %.0f late %.2f' % (rms(L, 0.15, 0.4), rms(L, 1.0, 1.5)))

# 27xx resonance 31 + decay 7 (0xFF) at cutoff 0x90: H3 explodes
L, R = render_case('res27', fxseq([(4, (0x27, 0xff))]), cutoff=0x90)
check('resonance effect 27xx', harmk(L, 0.15, 0.4, 3) < 0.5 and harmk(L, 1.2, 1.7, 3) > 1.0,
      'H3/H1 early %.2f late %.2f' % (harmk(L, 0.15, 0.4, 3), harmk(L, 1.2, 1.7, 3)))

# 28xx output pair: pair 2 leaves the stereo mix, 28xx 00 brings it back
L, R = render_case('pair28', fxseq([(4, (0x28, 0x02)), (10, (0x28, 0x00))]))
check('output pair effect 28xx', rms(L, 0.7, 1.1) < 1.0 and rms(L, 1.5, 2.0) > 1000,
      'rms pair2 %.2f back %.0f' % (rms(L, 0.7, 1.1), rms(L, 1.5, 2.0)))

# 29xx ring on channel 0 (first of a slot pair): dry output muted
L, R = render_case('ring29', fxseq([(4, (0x29, 0x01))]))
check('ring effect 29xx', rms(L, 0.15, 0.4) > 1000 and rms(L, 1.0, 1.5) < 1.0,
      'rms early %.0f late %.2f' % (rms(L, 0.15, 0.4), rms(L, 1.0, 1.5)))

# 2Axx pulse width slide up (+2/tick from row 4, stopped by 2A00 at
# row 14): even harmonics grow in and then freeze
L, R = render_case('pwup2a', fxseq([(4, (0x2a, 0x02)), (14, (0x2a, 0x00))]))
check('pulse width slide up 2Axx + stop',
      harm_ratio(L, 0.15, 0.4, 261.63) < 0.1 and harm_ratio(L, 1.2, 1.7, 261.63) > 0.6 and harm_ratio(L, 2.2, 2.7, 261.63) > 0.6,
      'harm early %.2f mid %.2f late %.2f' % (harm_ratio(L, 0.15, 0.4, 261.63), harm_ratio(L, 1.2, 1.7, 261.63), harm_ratio(L, 2.2, 2.7, 261.63)))

# 2Bxx pulse width slide down from 0x80: even harmonics disappear, RMS
# back to the plain 50% square
L, R = render_case('pwdn2b', fxseq([(4, (0x2b, 0x02))]), pulseWidth=0x80)
check('pulse width slide down 2Bxx',
      harm_ratio(L, 0.15, 0.4, 261.63) > 0.8 and harm_ratio(L, 1.8, 2.3, 261.63) < 0.1 and rms(L, 1.8, 2.3) > 1900,
      'harm early %.2f late %.2f rms late %.0f' % (harm_ratio(L, 0.15, 0.4, 261.63), harm_ratio(L, 1.8, 2.3, 261.63), rms(L, 1.8, 2.3)))

# 2Cxx cutoff slide up from 0x40: near-silent to full brightness
L, R = render_case('cutup2c', fxseq([(4, (0x2c, 0x02))]), cutoff=0x40)
check('cutoff slide up 2Cxx', rms(L, 0.15, 0.4) < 100 and rms(L, 2.2, 2.7) > 1800,
      'rms early %.0f late %.0f' % (rms(L, 0.15, 0.4), rms(L, 2.2, 2.7)))

# 2Dxx cutoff slide down from 0xFF: bright to silent (clamped at 0)
L, R = render_case('cutdn2d', fxseq([(4, (0x2d, 0x03))]), cutoff=0xff)
check('cutoff slide down 2Dxx',
      rms(L, 0.15, 0.4) > 1800 and rms(L, 1.2, 1.7) < 1500 and rms(L, 2.2, 2.7) < 10,
      'rms early %.0f mid %.0f late %.2f' % (rms(L, 0.15, 0.4), rms(L, 1.2, 1.7), rms(L, 2.2, 2.7)))

# wavetables: stretched over the channel's reserved page (one cycle =
# one 2048-sample page). sine stays pure, square keeps its H3, and the
# pitch law is the stretched-page law (measured fundamental = note).
sine256 = [round(127.5 + 127.5 * math.sin(2 * math.pi * i / 256)) for i in range(256)]
square256 = [255] * 128 + [0] * 128
L, R = render_case('wave_sine', note_rows(108), wavetables=[{'data': sine256}], useWavetable=True)
check('wavetable sine stretched',
      abs(peak_freq(L, 0.5, 1.2) / 261.63 - 1) < 0.02 and harmk(L, 0.5, 1.2, 3) < 0.1 and rms(L, 0.5, 1.2) > 800,
      'f %.1f H3 %.3f rms %.0f' % (peak_freq(L, 0.5, 1.2), harmk(L, 0.5, 1.2, 3), rms(L, 0.5, 1.2)))
L, R = render_case('wave_square', note_rows(108), wavetables=[{'data': square256}], useWavetable=True)
check('wavetable square stretched',
      abs(peak_freq(L, 0.5, 1.2) / 261.63 - 1) < 0.02 and harmk(L, 0.5, 1.2, 3) > 0.2,
      'f %.1f H3 %.3f' % (peak_freq(L, 0.5, 1.2), harmk(L, 0.5, 1.2, 3)))

# wave macro (type 3) frame switch sine -> square mid-note, no retrigger
L, R = render_case('wave_macro', note_rows(108),
                   wavetables=[{'data': sine256}, {'data': square256}],
                   useWavetable=True, macros=[(3, [0, 1], 40, 255, 1)])
check('wavetable wave-macro frame switch',
      harmk(L, 0.15, 0.4, 3) < 0.1 and harmk(L, 1.5, 2.0, 3) > 0.2,
      'H3 early %.3f late %.3f' % (harmk(L, 0.15, 0.4, 3), harmk(L, 1.5, 2.0, 3)))

# --- cutoff 0 is silent (documented chip behaviour) --------------------------
L, R = render_case('cut0', note_rows(108), cutoff=0)
check('cutoff 0 silent', rms(L, 0.5, 1.0) < 1.0, 'rms %.2f' % rms(L, 0.5, 1.0))

# --- pattern-effect overrides must not settle across an instrument change --
# ins0 (cutoff ff) darkened live by 26xx; a new note on ins1 (cutoff ff)
# must come back bright (override dropped), while the same re-note on
# ins0 without a change keeps the dark override (control).
def stick_rows(second_ins):
    rows = note_rows(108)
    rows[4] = {'fx': (0x26, 0x10)}
    rows[20] = {'note': 108, 'ins': second_ins}
    return rows
L, R = render_case('fxstick', stick_rows(1), ins2b={'cutoff': 0xff})
dark = rms(L, 0.6, 0.9)
bright = rms(L, 2.7, 3.2)
L2, R2 = render_case('fxstickctl', stick_rows(0), ins2b={'cutoff': 0xff})
dark_ctl = rms(L2, 0.6, 0.9)
dark_re = rms(L2, 2.7, 3.2)
check('fx override dropped on instrument change',
      dark < 900 and dark_ctl < 900 and bright > 1800 and dark_re < 900,
      'dark %.0f/%.0f bright %.0f dark-re %.0f' % (dark, dark_ctl, bright, dark_re))

# --- 20xx can switch a synth partial into wavetable / sample modes --------
rows = note_rows(108)
rows[8] = {'fx': (0x20, 0x03)}
L, R = render_case('fx20wave', rows, wavetables=[{'data': sine256}])
check('20xx switches synth to wavetable mode',
      harmk(L, 0.15, 0.4, 3) > 0.2 and harmk(L, 1.2, 1.7, 3) < 0.1
      and abs(peak_freq(L, 1.2, 1.7) / 261.63 - 1) < 0.02 and rms(L, 1.2, 1.7) > 800,
      'H3 early %.3f late %.3f f %.1f rms %.0f' % (harmk(L, 0.15, 0.4, 3), harmk(L, 1.2, 1.7, 3), peak_freq(L, 1.2, 1.7), rms(L, 1.2, 1.7)))

sine_smp = [round(12000 * math.sin(2 * math.pi * 261.63 * i / 32000)) for i in range(32000)]
# 20xx=02 must NOT switch into sample mode: the sample is cut off, the
# partial stays square (H3 stays high; a sine sample would crush it)
rows = note_rows(108)
rows[8] = {'fx': (0x20, 0x02)}
L, R = render_case('fx20nosmp', rows, sampleData=sine_smp, sampleRate=32000, sampleLoop=True)
check('20xx=02 does not switch to sample mode',
      harmk(L, 0.15, 0.4, 3) > 0.2 and harmk(L, 1.3, 1.7, 3) > 0.2
      and abs(peak_freq(L, 1.3, 1.7) / 261.63 - 1) < 0.02,
      'H3 early %.3f late %.3f f %.1f' % (harmk(L, 0.15, 0.4, 3), harmk(L, 1.3, 1.7, 3), peak_freq(L, 1.3, 1.7)))

# --- A-4 tuning ---------------------------------------------------------
_tuneSine = [{'data': [int(20000 * math.sin(2 * math.pi * 8 * i / 2048))
                       for i in range(2048)],
              'rate': 32000, 'loop': (0, 2048, 0)}]
xT440 = render_case('tune440', note_rows(108), sampleList=_tuneSine, tuning=440.0)
xT880 = render_case('tune880', note_rows(108), sampleList=_tuneSine, tuning=880.0)
f440 = peak_freq(xT440[0], 0.5, 1.5)
f880 = peak_freq(xT880[0], 0.5, 1.5)
check('A-4 tuning shifts pitch', f440 > 0 and 1.9 < f880 / f440 < 2.1,
      '440: %.1f Hz 880: %.1f Hz ratio %.3f' % (f440, f880, f880 / f440))

print()
if fails:
    print('FAILED:', ', '.join(fails))
    sys.exit(1)
print('ALL PASS')
