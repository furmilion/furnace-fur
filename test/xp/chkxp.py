#!/usr/bin/env python3
# Headless render checks for the Furnace Roland XP platform.
#
# Builds minimal .fur modules with one Roland XP system (64 channels,
# defID 0x203) and a DIV_INS_XP instrument (feature "XP" v1), renders
# them with build/furnace and measures the output WAV:
#   * sample pitch law (note -> playback rate from the center rate)
#   * DPCM loop playback (seamless loop anchor/wrap encoding)
#   * envelope attack timing (rate 0x40 ~1 s to full)
#   * plain OFF hard-cuts the voice (no release envelope)
#   * === runs the release chain (and only === does)
#   * one-shot samples end in silence (decay tail, no DC hang)
#   * sample-map freq column drives the sounding pitch
#   * pattern volume scales the envelope target linearly
#   * pitch envelope chain (XP feature v2) glides in log pitch space
#   * TVF cutoff chain closes/opens the low-pass (feature v2)
#   * TVF Q chain rings at the cutoff with zero damping (feature v2)
#   * TVF filter modes LP/BP/HP/HP-LP (feature v4)
#   * TVF initial levels: static cutoff/damping, envelope starts (v5)
#   * TVF paired structures + ring modulation (v6), partner-mode ownership
#   * amp modulator product/sum laws + tremolo loop, wave gain (v7)
#   * effects DSP programs (bypass/echo) + sends C/D (v8)
#   * linear pitch glide and linear amp attack (feature v3 curves)
#   * trunk-curve release decays to silence (feature v3 curves)
#   * TVF-F linear sweep opens (feature v3 curves)
#
#   python3 test/xp/chkxp.py            (needs build/furnace)
import struct, math, wave, subprocess, sys, os, random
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

def chain_bytes(points, loopStart=255, loopEnd=255, wide=False):
    # feature v3 points are (level, rate, curve) triples (2-tuples
    # get curve 0); v1/v2 points are (level, rate) pairs
    if not points:
        return bytes([255, 255, 0])
    b = bytes([loopStart & 255, loopEnd & 255, len(points) & 0xff])
    for p in points:
        b += bytes([p[0] & 255, p[1] & 255])
        if wide:
            b += bytes([(p[2] if len(p) > 2 else 0) & 255])
    return b

def build_fur(path, rows,
              vol=((255, 0xff),), volLoop=(255, 255),
              relEnable=False, rel=((0, 0x40),), relLoop=(255, 255),
              volCmd=0x80, sampleList=None, initSample=0,
              noteMap=None, useSampleFlag=True, macros=(),
              featVer=1, pitch=(), pitchLoop=(255, 255),
              tvfF=(), tvfFLoop=(255, 255),
              tvfQ=(), tvfQLoop=(255, 255), filterMode=0,
              tvfFInit=255, tvfQInit=72,
              filterStructure=0, filterBooster=0,
              ampMod=(), ampModLoop=(255, 255), waveGain=0,
              sendC=0, sendD=0,
              chan1Rows=None, ins1b=None, xpDsp=None, tuning=440.0):
    hdr = b'-Furnace module-' + struct.pack('<HHI', 244, 0, 32) + b'\x00' * 8
    if sampleList is not None:
        samples = sampleList
    else:
        samples = [{'data': [0] * 16, 'rate': SR, 'loop': None}]
    inf2 = b''
    for s in ('chkxp', 'test', 'Roland XP', '', '', '', '', ''):
        inf2 += cstr(s)
    inf2 += struct.pack('<f', tuning) + b'\x01' + struct.pack('<f', 1.0)
    inf2 += struct.pack('<HH', 64, 1) + struct.pack('<HH', 0x203, 64) + struct.pack('<fff', 1.0, 0.5, 0.0)
    inf2 += struct.pack('<I', 0) + b'\x01'
    inf2 += b'\x01' + struct.pack('<I', 1) + struct.pack('<I', 0)
    inf2 += b'\x02' + struct.pack('<I', 1) + struct.pack('<I', 0)
    nins = 2 if ins1b is not None else 1
    inf2 += b'\x04' + struct.pack('<I', nins) + struct.pack('<I', 0) * nins
    waveSlotBase = len(inf2) + 5
    inf2 += b'\x05' + struct.pack('<I', 0)
    sampleSlotBase = len(inf2) + 5
    inf2 += b'\x06' + struct.pack('<I', len(samples)) + b'\x00' * (4 * len(samples))
    npat = 2 if chan1Rows is not None else 1
    inf2 += b'\x07' + struct.pack('<I', npat) + b'\x00' * (4 * npat) + b'\x00'
    sng2 = struct.pack('<f', 50.0) + struct.pack('<BB', 1, 0) + struct.pack('<HH', PATLEN, 1)
    sng2 += struct.pack('<BB', 4, 16) + struct.pack('<HH', 150, 150) + struct.pack('<B', 1)
    for i in range(16):
        sng2 += struct.pack('<H', 6)
    sng2 += cstr('') + cstr('') + b'\x00' * 32
    sng2 += bytes([2]) * 64 + bytes([3]) * 64 + bytes([0]) * 64
    for i in range(64):
        sng2 += cstr('')
    for i in range(64):
        sng2 += cstr('')
    for i in range(64):
        sng2 += struct.pack('<I', 0)
    flagText = 'clockSel=0\n'
    if xpDsp is not None:
        # DivConfig is line-based: the engine stores the source with
        # backslashes/newlines escaped (see fileOps/fur.cpp). One
        # NUL-terminated blob: loadFromMemory stops at the first NUL.
        # xpDsp may be a single source (slot 0, the legacy
        # xpDspSource key) or a {slot: source} dict (30xx = slot + 2).
        items = xpDsp.items() if isinstance(xpDsp, dict) else [(0, xpDsp)]
        for slot, src in items:
            esc = src.replace('\\', '\\\\').replace('\n', '\\n')
            key = 'xpDspSource' if slot == 0 else 'xpDspSrc%d' % slot
            flagText += key + '=' + esc + '\n'
    flag = cstr(flagText)

    def feat(tag, payload):
        return tag + struct.pack('<H', len(payload)) + payload

    wide = featVer >= 3
    xpfeat = (bytes([featVer, 1 if relEnable else 0]) +
              chain_bytes(vol, volLoop[0], volLoop[1], wide) +
              chain_bytes(rel, relLoop[0], relLoop[1], wide))
    if featVer >= 2:
        xpfeat += (chain_bytes(pitch, pitchLoop[0], pitchLoop[1], wide) +
                   chain_bytes(tvfF, tvfFLoop[0], tvfFLoop[1], wide) +
                   chain_bytes(tvfQ, tvfQLoop[0], tvfQLoop[1], wide))
    if featVer >= 4:
        # v4: the TVF filter mode byte (0 LP, 1 BP, 2 HP, 3 HP-LP)
        xpfeat += bytes([filterMode & 3])
    if featVer >= 5:
        # v5: the TVF initial levels (cutoff byte, damping byte)
        xpfeat += bytes([tvfFInit & 255, tvfQInit & 255])
    if featVer >= 6:
        # v6: the paired-voice filter structure fields
        xpfeat += bytes([filterStructure & 15, 0, filterBooster & 3])
    if featVer >= 7:
        # v7: the amp modulator chain and the wave gain step
        xpfeat += chain_bytes(ampMod, ampModLoop[0], ampModLoop[1], wide)
        xpfeat += bytes([waveGain & 3])
    if featVer >= 8:
        # v8: the per-voice DSP send levels
        xpfeat += bytes([sendC & 255, sendD & 255])
    ins2 = struct.pack('<HH', 260, 72) + feat(b'NA', cstr('tone')) + feat(b'XP', xpfeat)
    # SM feature: initSample, flags (useSample=2, useNoteMap=1), waveLen, note map
    sm = struct.pack('<hBB', initSample, (2 if useSampleFlag else 0) | (1 if noteMap is not None else 0), 0)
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
    ins1b_bytes = None
    if ins1b is not None:
        # second instrument (for partner-ownership tests): dict with any of
        # filterMode/tvfFInit/tvfQInit/filterStructure/name; same sample
        # selection as the main instrument, empty pitch/TVF chains
        bfeat = (bytes([featVer, 0]) +
                 chain_bytes(vol, volLoop[0], volLoop[1], wide) +
                 chain_bytes(rel, relLoop[0], relLoop[1], wide))
        if featVer >= 2:
            bfeat += chain_bytes((), 255, 255, wide) * 3
        if featVer >= 4:
            bfeat += bytes([ins1b.get('filterMode', 0) & 3])
        if featVer >= 5:
            bfeat += bytes([ins1b.get('tvfFInit', 255) & 255, ins1b.get('tvfQInit', 72) & 255])
        if featVer >= 6:
            bfeat += bytes([ins1b.get('filterStructure', 0) & 15, 0, 0])
        if featVer >= 7:
            bfeat += chain_bytes(ins1b.get('ampMod', ()), 255, 255, wide)
            bfeat += bytes([ins1b.get('waveGain', 0) & 3])
        if featVer >= 8:
            bfeat += bytes([ins1b.get('sendC', 0) & 255, ins1b.get('sendD', 0) & 255])
        ins1b_bytes = (struct.pack('<HH', 260, 72) +
                       feat(b'NA', cstr(ins1b.get('name', 'tone1b'))) +
                       feat(b'XP', bfeat) + feat(b'SM', sm) + b'EN')
    def smp_chunk(sm):
        data = sm['data']
        n = len(data)
        lp = sm.get('loop')
        mode = lp[2] if lp else 0
        ls, le = (lp[0], lp[1]) if lp else (-1, -1)
        depth = sm.get('depth', 16)
        c = cstr(sm.get('name', 's')) + struct.pack('<III', sm.get('count', n), sm.get('rate', SR), sm.get('rate', SR))
        c += bytes([depth, mode & 255, 0, 0]) + struct.pack('<ii', ls, le)
        c += struct.pack('<I', 0xffffffff) * 4
        if depth == 17 or depth == 19:
            c += bytes(data)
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
            if fx is not None: mask |= 8 | 16
            if mask == 0:
                pat += bytes([0]); n += 1; continue
            pat += bytes([mask])
            if mask & 1:
                pat += bytes([int(note) & 255])
            if mask & 2: pat += bytes([(ins if ins is not None else 0) & 255])
            if mask & 4: pat += bytes([(volCmd if n == 0 else v) & 255])
            if mask & 24: pat += bytes([fx[0] & 255, fx[1] & 255])
            n += 1
        return struct.pack('<BBH', 0, chan, 0) + cstr('') + pat + b'\xff'

    patn = build_pat(rows, 0)
    patn1 = build_pat(chan1Rows, 1) if chan1Rows is not None else None
    out = bytearray(hdr)
    inf2_pos = len(out); out += chunk(b'INF2', inf2)
    sng2_pos = len(out); out += chunk(b'SNG2', sng2)
    flag_pos = len(out); out += chunk(b'FLAG', flag)
    ins2_pos = len(out); out += chunk(b'INS2', ins2)
    ins1b_pos = None
    if ins1b_bytes is not None:
        ins1b_pos = len(out); out += chunk(b'INS2', ins1b_bytes)
    smp2_positions = []
    for sm in samples:
        smp2_positions.append(len(out))
        out += chunk(b'SMP2', smp_chunk(sm))
    patn_pos = len(out); out += chunk(b'PATN', patn)
    patn1_pos = None
    if patn1 is not None:
        patn1_pos = len(out); out += chunk(b'PATN', patn1)
    body = bytes(out[inf2_pos + 8:inf2_pos + 8 + len(inf2)])

    def find_ptr(marks):
        i = body.find(marks); assert i >= 0; return i + 1 + 4

    def patch(off, pos): struct.pack_into('<I', out, inf2_pos + 8 + off, pos)
    patch(find_ptr(b'\x01\x01\x00\x00\x00'), sng2_pos)
    patch(find_ptr(b'\x02\x01\x00\x00\x00'), flag_pos)
    inslist_ptr = find_ptr(b'\x04' + struct.pack('<I', nins))
    patch(inslist_ptr, ins2_pos)
    if ins1b_pos is not None:
        patch(inslist_ptr + 4, ins1b_pos)
    for j, p in enumerate(smp2_positions):
        struct.pack_into('<I', out, inf2_pos + 8 + sampleSlotBase + 4 * j, p)
    patlist_ptr = find_ptr(b'\x07' + struct.pack('<I', npat))
    patch(patlist_ptr, patn_pos)
    if patn1_pos is not None:
        patch(patlist_ptr + 4, patn1_pos)
    open(path, 'wb').write(out)

def render(fur, wav):
    if os.path.exists(wav): os.remove(wav)
    r = subprocess.run([FURNACE, '-console', '-nostatus', '-nocontrols', '-audio', 'pipe',
                        '-output', wav, '-outformat', 's16', '-loops', '1', fur],
                       stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    assert os.path.exists(wav), 'no render: ' + r.stderr.decode('utf-8', 'replace')[-2000:]

def read_wav(path):
    w = wave.open(path, 'rb'); n = w.getnframes(); ch = w.getnchannels()
    s = np.frombuffer(w.readframes(n), dtype='<i2').astype(np.float64)
    w.close()
    s = s.reshape(-1, ch)
    return s[:, 0]  # XP is stereo; both sides carry the same unity mix

def rms(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    if b <= a: return 0.0
    seg = x[a:b]
    if len(seg) == 0: return 0.0
    return float(np.sqrt(np.mean(seg * seg)))

def peak(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b]
    return float(np.max(np.abs(seg))) if len(seg) else 0.0

def peak_freq(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b] * np.hanning(b - a)
    spec = np.abs(np.fft.rfft(seg))
    k = int(np.argmax(spec[1:])) + 1
    return k * SR / len(seg)

def band_ratio(x, t0, t1, lo, hi):
    # fraction of spectral power inside [lo,hi] Hz (TVF checks)
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b] * np.hanning(b - a)
    pw = np.abs(np.fft.rfft(seg)) ** 2
    fr = np.fft.rfftfreq(len(seg), 1.0 / SR)
    tot = pw.sum()
    if tot <= 0: return 0.0
    return float(pw[(fr >= lo) & (fr <= hi)].sum() / tot)

def band_power(x, t0, t1, lo, hi):
    # absolute spectral power inside [lo,hi] Hz (same input across
    # renders makes cross-mode comparison meaningful)
    a = int(t0 * SR); b = int(t1 * SR)
    seg = x[a:b] * np.hanning(b - a)
    pw = np.abs(np.fft.rfft(seg)) ** 2
    fr = np.fft.rfftfreq(len(seg), 1.0 / SR)
    return float(pw[(fr >= lo) & (fr <= hi)].sum())

def render_case(tag, rows, **kw):
    fur = os.path.join('/tmp', 'xp_%s.fur' % tag)
    wav = os.path.join('/tmp', 'xp_%s.wav' % tag)
    build_fur(fur, rows, **kw)
    render(fur, wav)
    return read_wav(wav)

def ldpcm_encode(pcm):
    # greedy LDPCM encoder (the sample.cpp depth law): brute-force
    # byte choice, predictor kept inside +-2047
    def dec(b):
        s = -1 if b < 0 else 1
        v = -b if b < 0 else b
        sh = v >> 4
        m = v & 15
        return s * (((16 + m) << (sh - 1)) if sh else m)
    pred = 0
    out = bytearray()
    for v in pcm:
        t = int(math.floor(v / 16.0 + 0.5)) if v >= 0 else -int(math.floor(-v / 16.0 + 0.5))
        t = max(-2047, min(2047, t))
        best = 0
        bestErr = 1 << 30
        bestMag = 999
        for b in range(-128, 128):
            d = dec(b)
            np_ = pred + d
            if np_ > 2047 or np_ < -2047:
                continue
            e = abs(np_ - t)
            mag = -b if b < 0 else b
            if e < bestErr or (e == bestErr and mag < bestMag):
                bestErr = e
                bestMag = mag
                best = b
        pred += dec(best)
        out.append(best & 0xff)
    return bytes(out)

def fce_encode_stream(pcm):
    # Furnace depth-17 storage: u32 count, s8 deltas, one exponent
    # byte per 16 deltas (low nibble; scale = 2^(nib+1)). The decode
    # accumulator targets pcm*4 (display value = accum>>2).
    n = len(pcm)
    targets = [v * 4 for v in pcm]
    deltas = bytearray(n)
    nibbles = bytearray((n + 15) // 16)
    accum = 0
    for b in range((n + 15) // 16):
        lo = b * 16
        hi = min(n, lo + 16)
        scale = 2
        nib = 0
        while nib < 10 and max(abs(targets[i] - (targets[i - 1] if i else 0)) for i in range(lo, hi)) > 127 * scale:
            scale <<= 1
            nib += 1
        nibbles[b] = nib
        for i in range(lo, hi):
            d = targets[i] - accum
            m = int(round(d / scale))
            m = max(-127, min(127, m))
            deltas[i] = m & 0xff
            accum += m * scale
    return struct.pack('<I', n) + bytes(deltas) + bytes(nibbles)

def sine(n, cycles, amp=28000):
    return [int(round(amp * math.sin(2.0 * math.pi * cycles * i / n))) for i in range(n)]

def note_rows(note=108, off_at=None, off_byte=NOTE_OFF, total=PATLEN):
    rows = [{'note': note}]
    for i in range(1, total):
        if i == off_at:
            rows.append({'note': off_byte})
        else:
            rows.append({})
    return rows

fr_notes = {96: 86.13, 108: 172.27, 120: 344.53}
fails = []

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail)
    if not ok:
        fails.append(name)

# sine sample: 2048 samples @ centerRate 44100, 8 cycles, whole-sample loop.
# at note 108 it plays at 44100 cells/s -> 8 cycles per 2048 samples = 172.27 Hz.
loopSine = [{'data': sine(2048, 8), 'rate': 44100, 'loop': (0, 2048, 0)}]

# --- pitch law ---------------------------------------------------------------
for note, expect in fr_notes.items():
    x = render_case('pitch%d' % note, note_rows(note), sampleList=loopSine, volCmd=0xff)
    f = peak_freq(x, 0.5, 1.5)
    pk = peak(x, 0.5, 1.5)
    check('sample pitch note %d' % note, abs(f / expect - 1) < 0.03,
          'measured %.2f Hz expected %.2f peak %.0f' % (f, expect, pk))
    if note == 108:
        # gain staging sanity: near-full-scale sine at snap-full envelope
        check('full-scale level sane', 1000.0 < pk < 20000.0, 'peak %.0f' % pk)

# --- LDPCM-stored sample (depth 19) plays back through the depth decode -------
ldpcmSine = [{'data': ldpcm_encode(sine(2048, 8)), 'rate': 44100, 'loop': (0, 2048, 0), 'depth': 19}]
x = render_case('ldpcmpitch', note_rows(108), sampleList=ldpcmSine, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
pk = peak(x, 0.5, 1.5)
check('LDPCM depth sample pitch', abs(f / 172.27 - 1) < 0.03 and 1000.0 < pk < 20000.0,
      'measured %.2f Hz expected 172.27 peak %.0f' % (f, pk))

# --- FCE-DPCM-stored sample (depth 17) plays through the native XP FCE packer --
fceSine = [{'data': fce_encode_stream(sine(2048, 8)), 'rate': 44100, 'loop': (0, 2048, 0), 'depth': 17, 'count': 2048}]
x = render_case('fcexp', note_rows(108), sampleList=fceSine, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
pk = peak(x, 0.5, 1.5)
check('FCE depth sample pitch+level', abs(f / 172.27 - 1) < 0.03 and 1000.0 < pk < 20000.0,
      'measured %.2f Hz expected 172.27 peak %.0f' % (f, pk))
if len(x) > 3 * SR:
    # loop exactness: level must not drift across repeats (the FCE
    # wrap chain closes the delta sum to exactly zero)
    r1 = rms(x, 0.5, 1.5)
    r2 = rms(x, 2.0, 3.0)
    check('FCE loop level stable', abs(r2 / r1 - 1) < 0.06, 'early %.1f late %.1f' % (r1, r2))

# --- hardware loop traversals: backward (reverse bit) and ping-pong --------
def sawramp(n):
    return [int(round(-28000 + 56000.0 * i / (n - 1))) for i in range(n)]

def fracNeg(x, t0, t1):
    a = x[int(t0 * SR):int(t1 * SR)]
    neg = sum(1 for i in range(1, len(a)) if a[i] - a[i - 1] < 0)
    return neg / max(1, len(a) - 1)

backSaw = [{'data': sawramp(2048), 'rate': 44100, 'loop': (0, 2048, 1)}]
x = render_case('backldpcm', note_rows(108), sampleList=backSaw, volCmd=0xff)
fn = fracNeg(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('LDPCM backward loop descends (reverse bit)', fn > 0.9 and r > 1000.0,
      'negfrac %.3f rms %.1f' % (fn, r))

ppSine = [{'data': sine(2048, 8), 'rate': 44100, 'loop': (0, 2048, 2)}]
x = render_case('ppldpcm', note_rows(108), sampleList=ppSine, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
pk = peak(x, 0.5, 1.5)
check('LDPCM ping-pong loop pitch+level', abs(f / 172.27 - 1) < 0.03 and 1000.0 < pk < 20000.0,
      'measured %.2f Hz expected 172.27 peak %.0f' % (f, pk))
if len(x) > 3 * SR:
    r1 = rms(x, 0.5, 1.5)
    r2 = rms(x, 2.0, 3.0)
    check('LDPCM ping-pong level stable', abs(r2 / r1 - 1) < 0.06, 'early %.1f late %.1f' % (r1, r2))

fceBack = [{'data': fce_encode_stream(sawramp(2048)), 'rate': 44100, 'loop': (0, 2048, 1), 'depth': 17, 'count': 2048}]
x = render_case('backfce', note_rows(108), sampleList=fceBack, volCmd=0xff)
fn = fracNeg(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('FCE backward loop descends (reverse bit)', fn > 0.9 and r > 1000.0,
      'negfrac %.3f rms %.1f' % (fn, r))

fcePP = [{'data': fce_encode_stream(sine(2048, 8)), 'rate': 44100, 'loop': (0, 2048, 2), 'depth': 17, 'count': 2048}]
x = render_case('ppfce', note_rows(108), sampleList=fcePP, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
pk = peak(x, 0.5, 1.5)
check('FCE ping-pong loop pitch+level', abs(f / 172.27 - 1) < 0.03 and 1000.0 < pk < 20000.0,
      'measured %.2f Hz expected 172.27 peak %.0f' % (f, pk))
if len(x) > 3 * SR:
    r1 = rms(x, 0.5, 1.5)
    r2 = rms(x, 2.0, 3.0)
    check('FCE ping-pong level stable', abs(r2 / r1 - 1) < 0.06, 'early %.1f late %.1f' % (r1, r2))

# --- the useSample flag is not consulted (pure sample player, like GP/LP) -----
x = render_case('noflag', note_rows(108), sampleList=loopSine, useSampleFlag=False)
f = peak_freq(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('plays with useSample flag off', abs(f / 172.27 - 1) < 0.03 and r > 1000.0,
      'measured %.2f Hz rms %.1f' % (f, r))

# --- envelope attack timing ----------------------------------------------------
# XP log-ramp law: the amp closes rate/8192 of the remaining gap per
# service, services every 2 frames at interval 0. Rate byte 0x20 maps
# to rate 2 (byte targets T99 = 1 s; integer-rate quantization gives
# T99 = 4.605*8192 frames ~ 0.86 s, tau = 8192 frames). Level follows
# 1-exp(-t/tau): over [0,0.05]s the RMS sits at ~0.14 of settled, so
# late/early ~7. Measured kernel check: 0.05-0.15s window gave 0.418.
x = render_case('att20', note_rows(108), sampleList=loopSine, vol=((255, 0x20),))
early = rms(x, 0.0, 0.05)
late = rms(x, 1.6, 2.0)
check('attack 0x20 rising ~1s', late > 4.0 * early and late > 800.0,
      'early %.1f late %.1f' % (early, late))

# --- OFF hard cut --------------------------------------------------------------
off_row = 12
off_t = off_row * ROW
x = render_case('offcut', note_rows(108, off_at=off_row, off_byte=NOTE_OFF),
                sampleList=loopSine)
before = rms(x, off_t - 0.3, off_t - 0.05)
after = rms(x, off_t + 0.1, off_t + 0.6)
check('OFF cuts dead', after < 0.01 * before,
      'before %.1f after %.1f' % (before, after))

# --- === release chain ---------------------------------------------------------
rel_row = 8
rel_t = rel_row * ROW
x = render_case('rel', note_rows(108, off_at=rel_row, off_byte=NOTE_REL),
                sampleList=loopSine, relEnable=True, rel=((0, 0x20),))
before = rms(x, rel_t - 0.3, rel_t - 0.05)
# release decays exp(-4.605*t/T99) with the same T99 ~ 0.86 s at rate
# 0x20: over [+0.02,+0.12]s the RMS holds ~0.70 of the settled level
just = rms(x, rel_t + 0.02, rel_t + 0.12)
gone = rms(x, rel_t + 1.4, rel_t + 2.0)
check('=== release decays ~1s', just > 0.5 * before and gone < 0.02 * before,
      'before %.1f just %.1f gone %.1f' % (before, just, gone))

# --- one-shot ends silent -------------------------------------------------------
shot = [{'data': sine(4096, 16), 'rate': 44100, 'loop': None}]
x = render_case('oneshot', note_rows(108), sampleList=shot)
play = rms(x, 0.03, 0.08)
tail = rms(x, 0.3, 0.9)
check('one-shot ends silent', play > 800.0 and tail < 0.01 * play,
      'play %.1f tail %.1f' % (play, tail))

# --- sample-map freq drives pitch -----------------------------------------------
noteMap = [0] * 180
noteMap[108] = (96, 0)   # freq column 96 (one octave below), sample 0
x = render_case('mapfreq', note_rows(108), sampleList=loopSine, noteMap=noteMap)
f = peak_freq(x, 0.5, 1.5)
check('sample map freq column', abs(f / 86.13 - 1) < 0.03,
      'measured %.2f Hz expected 86.13' % f)

# --- pattern volume scales linearly ----------------------------------------------
x = render_case('volq', note_rows(108), sampleList=loopSine, volCmd=0x40)
q = rms(x, 0.5, 1.5)
x = render_case('volf', note_rows(108), sampleList=loopSine, volCmd=0xff)
full = rms(x, 0.5, 1.5)
check('pattern volume 0x40 ~ 64/255 of full', abs(q / full - 64.0 / 255.0) < 0.04,
      'ratio %.3f expected %.3f' % (q / full, 64.0 / 255.0))

# --- banking: sample past the old 1 MiB limit plays -------------------------------
# three 600000-sample loops land in banks 0, 1, 2 (each fits one 1 MiB
# window, none fits the remainder of the previous bank): the third sample
# only sounds with the 64 MiB ROM (4 chip-selects x 16 MiB).
bigSine = sine(600000, 4800)
bigList = [{'data': bigSine, 'rate': 44100, 'loop': (0, 600000, 0)} for _ in range(3)]
bankMap = [0] * 180
bankMap[108] = (108, 2)
x = render_case('bank2', note_rows(108), sampleList=bigList, noteMap=bankMap, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('sample in bank 2 plays (64 MiB ROM)', r > 2500.0 and abs(f / 352.8 - 1) < 0.02,
      'measured %.2f Hz rms %.1f' % (f, r))

# --- chip-select reach: sample in CS4 (past the 64 MiB mark) plays --------
# 64 zero-filled 600000-byte LDPCM loops each waste a whole 1 MiB bank
# (600012 cells > half a bank, so the next sample always hops), putting
# sample 65 in bank 64 = CS4 bank0 - unreachable with the old 4-CS map.
fillData = bytes(600000)
csList = [{'data': fillData, 'rate': 44100, 'loop': (0, 600000, 0), 'depth': 19}
          for _ in range(64)]
csList.append({'data': sine(600000, 4800), 'rate': 44100, 'loop': (0, 600000, 0)})
csMap = [0] * 180
csMap[108] = (108, 64)
x = render_case('bank64', note_rows(108), sampleList=csList, noteMap=csMap, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('sample in CS4 (bank 64) plays (128 MiB ROM)', r > 2500.0 and abs(f / 352.8 - 1) < 0.02,
      'measured %.2f Hz rms %.1f' % (f, r))

# --- pitch envelope chain (feature v2) ----------------------------------------
# level 160 = +32 steps * 1/64 octave = +0.5 octave over the note:
# 172.27 Hz must glide to ~243.6 Hz (log ramp, T99 ~0.71 s at 0x28)
x = render_case('pitchenv', note_rows(108), sampleList=loopSine, volCmd=0xff,
                featVer=2, pitch=((160, 0x28),))
fEarly = peak_freq(x, 0.01, 0.11)
fLate = peak_freq(x, 3.0, 4.0)
check('pitch envelope glides +0.5 octave', abs(fLate / 243.6 - 1) < 0.03 and fEarly < 0.95 * fLate,
      'early %.2f late %.2f expected 243.60' % (fEarly, fLate))

# --- TVF filter chains (feature v2) --------------------------------------------
_rnd = random.Random(1234)
noiseLoop = [{'data': [_rnd.randint(-20000, 20000) for _ in range(8192)],
              'rate': 44100, 'loop': (0, 8192, 0)}]

# parked open (v1 file, no chains): noise passes wide open
xOpen = render_case('tvfopen', note_rows(108), sampleList=noiseLoop, volCmd=0xff)
hfOpen = band_ratio(xOpen, 0.5, 1.5, 6000, 20000)
rOpen = rms(xOpen, 0.5, 1.5)
# cutoff snapped shut at key-on: the low-pass must swallow the noise
xShut = render_case('tvfshut', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                    featVer=2, tvfF=((24, 0xff),))
hfShut = band_ratio(xShut, 0.5, 1.5, 6000, 20000)
rShut = rms(xShut, 0.5, 1.5)
check('TVF-F snapped shut mutes HF', hfShut < 0.35 * hfOpen and rShut < 0.35 * rOpen,
      'hf %.3f vs %.3f rms %.1f vs %.1f' % (hfShut, hfOpen, rShut, rOpen))

# cutoff sweep: snap shut, then open over ~0.5 s (rate 0x30)
xSwp = render_case('tvfsweep', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                   featVer=2, tvfF=((24, 0xff), (255, 0x30)))
hfEarly = band_ratio(xSwp, 0.1, 0.3, 6000, 20000)
hfLate = band_ratio(xSwp, 2.0, 3.0, 6000, 20000)
check('TVF-F sweep opens', hfLate > 3.0 * hfEarly and hfLate > 0.5 * hfOpen,
      'hf early %.3f late %.3f open %.3f' % (hfEarly, hfLate, hfOpen))

# Q = 0 at a ~1.5 kHz cutoff (level 215) rings: band power around the
# cutoff must stand out against the parked damping (level 72)
xQDef = render_case('tvfqdef', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                    featVer=2, tvfF=((215, 0xff),))
xQ0 = render_case('tvfq0', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                  featVer=2, tvfF=((215, 0xff),), tvfQ=((0, 0xff),))
bDef = band_ratio(xQDef, 0.5, 1.5, 1200, 1800)
bQ0 = band_ratio(xQ0, 0.5, 1.5, 1200, 1800)
check('TVF-Q 0 rings at cutoff', bQ0 > 1.6 * bDef,
      'band %.3f vs default %.3f' % (bQ0, bDef))

# --- TVF filter modes (feature v4) -------------------------------------------
# noise through a ~1.5 kHz cutoff (level 215 snapped), parked damping:
# LP passes the lows, HP passes the highs, BP passes only the middle,
# HP-LP passes both skirts with emphasis at the cutoff. the mode byte
# rides at the end of the v4 feature; v2/v3 renders stay low-pass.
def _mode_case(tag, mode):
    return render_case(tag, note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                       featVer=4, tvfF=((215, 0xff),), filterMode=mode)
xLP = _mode_case('fmode_lp', 0)
xBP = _mode_case('fmode_bp', 1)
xHP = _mode_case('fmode_hp', 2)
xNT = _mode_case('fmode_nt', 3)
def _bands(x):
    return (band_ratio(x, 0.5, 1.5, 100, 700),
            band_ratio(x, 0.5, 1.5, 1200, 1800),
            band_ratio(x, 0.5, 1.5, 6000, 20000),
            band_ratio(x, 0.5, 1.5, 1350, 1650))  # narrow band at fc~1.49k
lpLo, lpMid, lpHi, lpNar = _bands(xLP)
bpLo, bpMid, bpHi, bpNar = _bands(xBP)
hpLo, hpMid, hpHi, hpNar = _bands(xHP)
ntLo, ntMid, ntHi, ntNar = _bands(xNT)
print('  modes LP lo/mid/hi %.3f/%.3f/%.3f  BP %.3f/%.3f/%.3f  HP %.3f/%.3f/%.3f  NT %.3f/%.3f/%.3f (narrow LP %.3f BP %.3f NT %.3f)' % (
    lpLo, lpMid, lpHi, bpLo, bpMid, bpHi, hpLo, hpMid, hpHi, ntLo, ntMid, ntHi, lpNar, bpNar, ntNar))
check('TVF mode HP passes HF, cuts LF', hpHi > 3.0 * lpHi and hpLo < 0.35 * lpLo,
      'hp hi %.3f vs lp %.3f, hp lo %.3f vs lp %.3f' % (hpHi, lpHi, hpLo, lpLo))
# BP: the spectrum concentrates in the cutoff band (both skirts cut)
bpConc = bpMid / max(bpLo + bpMid + bpHi, 1e-30)
lpConc = lpMid / max(lpLo + lpMid + lpHi, 1e-30)
check('TVF mode BP passes the cutoff band only',
      bpConc > 0.85 and bpConc > 1.15 * lpConc and bpLo < 0.2 * lpLo and bpHi < 0.25 * hpHi,
      'bp conc %.2f vs lp %.2f' % (bpConc, lpConc))
# HP-LP (high-pass minus low-pass): both skirts pass (like LP below
# the cutoff, like HP above it) with an emphasis peak at fc itself -
# measured absolute powers: narrow band ~4x LP, lows ~LP level
lpPowNar = band_power(xLP, 0.5, 1.5, 1350, 1650)
ntPowNar = band_power(xNT, 0.5, 1.5, 1350, 1650)
lpPowLo = band_power(xLP, 0.5, 1.5, 100, 700)
ntPowLo = band_power(xNT, 0.5, 1.5, 100, 700)
print('  HP-LP absolute powers vs LP: narrow %.3g/%.3g lo %.3g/%.3g' % (
    ntPowNar, lpPowNar, ntPowLo, lpPowLo))
check('TVF mode HP-LP passes both skirts, emphasizes fc',
      ntPowNar > 2.0 * lpPowNar and ntHi > 3.0 * lpHi
      and 0.3 * lpPowLo < ntPowLo < 3.0 * lpPowLo,
      'nt narrow power %.3g vs lp %.3g' % (ntPowNar, lpPowNar))
check('TVF modes all sound', all(rms(x, 0.5, 1.5) > 100 for x in (xLP, xBP, xHP, xNT)), '')

# --- TVF initial levels (feature v5) -----------------------------------------
# the initial cutoff/damping park the ramps at key-on: with no chain
# they are the constant filter setting; with a chain they are the
# sweep start position. the defaults (255/72) reproduce the old
# parked behavior.
xInitDef = render_case('tvfinitdef', note_rows(108), sampleList=noiseLoop, volCmd=0xff, featVer=5)
hfInitDef = band_ratio(xInitDef, 0.5, 1.5, 6000, 20000)
check('TVF v5 default initials = parked open', hfInitDef > 0.7 * hfOpen,
      'hf %.3f vs open %.3f' % (hfInitDef, hfOpen))

xInitShut = render_case('tvfinitshut', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                        featVer=5, tvfFInit=24)
hfInitShut = band_ratio(xInitShut, 0.5, 1.5, 6000, 20000)
check('TVF initial cutoff is the static cutoff without a chain', hfInitShut < 0.35 * hfOpen,
      'hf %.3f vs open %.3f' % (hfInitShut, hfOpen))

xInitQ0 = render_case('tvfinitq0', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                      featVer=5, tvfF=((215, 0xff),), tvfQInit=0)
bInitQ0 = band_ratio(xInitQ0, 0.5, 1.5, 1200, 1800)
check('TVF initial damping is the static damping without a chain', bInitQ0 > 1.6 * bDef,
      'band %.3f vs default %.3f' % (bInitQ0, bDef))

# envelope starts from the initial level: shut init + open sweep must
# begin dark and open up (the old parked start would begin wide open)
xInitSwp = render_case('tvfinitswp', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                       featVer=5, tvfFInit=24, tvfF=((255, 0x30),))
hfSwpE = band_ratio(xInitSwp, 0.1, 0.3, 6000, 20000)
hfSwpL = band_ratio(xInitSwp, 2.0, 3.0, 6000, 20000)
check('TVF envelope starts from the initial cutoff',
      hfSwpE < 0.35 * hfOpen and hfSwpL > 3.0 * hfSwpE and hfSwpL > 0.5 * hfOpen,
      'hf early %.3f late %.3f open %.3f' % (hfSwpE, hfSwpL, hfOpen))

# --- TVF paired structures / ring modulation (feature v6) --------------------
# an even channel with a structure pairs with the next (odd) channel's
# voice: cascaded filters, and ring modulator variants between the two
# signals. owner=chan0 note 108 (172.27 Hz), partner=chan1 note 115
# (258.0 Hz) on the same sine sample: ring mod gives the sum (430 Hz)
# and the difference (86 Hz) with both fundamentals suppressed.
xRing = render_case('pair_ring', note_rows(108), sampleList=loopSine, volCmd=0xff,
                    chan1Rows=note_rows(115), featVer=6, filterStructure=8)
xPairSingle = render_case('pair_single', note_rows(108), sampleList=loopSine, volCmd=0xff,
                          chan1Rows=note_rows(115), featVer=6, filterStructure=0)
sumRing = band_power(xRing, 0.5, 1.5, 400, 460)
sumSingle = band_power(xPairSingle, 0.5, 1.5, 400, 460)
difRing = band_power(xRing, 0.5, 1.5, 60, 110)
difSingle = band_power(xPairSingle, 0.5, 1.5, 60, 110)
funRing = band_power(xRing, 0.5, 1.5, 150, 195)
funSingle = band_power(xPairSingle, 0.5, 1.5, 150, 195)
print('  ring sum/diff/fund %.3g/%.3g/%.3g single %.3g/%.3g/%.3g' % (
    sumRing, difRing, funRing, sumSingle, difSingle, funSingle))
check('TVF ring mod produces sum+diff, kills fundamentals',
      sumRing > 8.0 * sumSingle and difRing > 8.0 * difSingle and funRing < 0.25 * funSingle,
      'sum x%.1f diff x%.1f fund x%.3f' % (sumRing / max(sumSingle, 1e-30),
                                            difRing / max(difSingle, 1e-30),
                                            funRing / max(funSingle, 1e-30)))

# ring structure with no partner voice: silence (ring against zero)
xRingAlone = render_case('pair_ringalone', note_rows(108), sampleList=loopSine, volCmd=0xff,
                         featVer=6, filterStructure=8)
check('TVF ring mod without partner is silent',
      rms(xRingAlone, 0.5, 1.5) < 0.05 * rms(xPairSingle, 0.5, 1.5),
      'rms %.1f vs %.1f' % (rms(xRingAlone, 0.5, 1.5), rms(xPairSingle, 0.5, 1.5)))

# cascade: two filters in series shut HF harder than one
xCasc = render_case('pair_casc', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                    chan1Rows=note_rows(108), featVer=6, filterStructure=1, tvfFInit=215)
xCascCtl = render_case('pair_cascctl', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                       chan1Rows=note_rows(108), featVer=6, filterStructure=0, tvfFInit=215)
hfCasc = band_ratio(xCasc, 0.5, 1.5, 6000, 20000)
hfCtl = band_ratio(xCascCtl, 0.5, 1.5, 6000, 20000)
check('TVF cascade double-filters (HF lower than single)', hfCasc < 0.5 * hfCtl,
      'hf casc %.4g vs single %.4g' % (hfCasc, hfCtl))

# booster between the filters raises the cascade level (x2; quiet sine
# keeps the boost below its 16-bit saturation)
quietSine = [{'data': sine(2048, 8, amp=6000), 'rate': 44100, 'loop': (0, 2048, 0)}]
xBoost = render_case('pair_boost', note_rows(108), sampleList=quietSine, volCmd=0xff,
                     chan1Rows=note_rows(108), featVer=6, filterStructure=2, filterBooster=1, tvfFInit=255)
xNoBoost = render_case('pair_noboost', note_rows(108), sampleList=quietSine, volCmd=0xff,
                       chan1Rows=note_rows(108), featVer=6, filterStructure=2, filterBooster=0, tvfFInit=255)
check('TVF booster x2 raises cascade level', rms(xBoost, 0.5, 1.5) > 1.4 * rms(xNoBoost, 0.5, 1.5),
      'rms %.1f vs %.1f' % (rms(xBoost, 0.5, 1.5), rms(xNoBoost, 0.5, 1.5)))

# partner mode comes from the PARTNER channel's own instrument: a
# ring structure (owner LP) whose partner instrument is high-pass at
# a ~1.5 kHz cutoff strangles the partner fundamental, so the ring
# product collapses vs the same setup with an LP partner instrument
def _ins_rows(note, ins):
    r = note_rows(note); r[0] = {'note': note, 'ins': ins}; return r
xPartLP = render_case('pair_partlp', _ins_rows(108, 0), sampleList=loopSine, volCmd=0xff,
                      chan1Rows=_ins_rows(115, 1), featVer=6, filterStructure=8, tvfFInit=215,
                      ins1b={'filterMode': 0, 'tvfFInit': 215})
xPartHP = render_case('pair_parthp', _ins_rows(108, 0), sampleList=loopSine, volCmd=0xff,
                      chan1Rows=_ins_rows(115, 1), featVer=6, filterStructure=8, tvfFInit=215,
                      ins1b={'filterMode': 2, 'tvfFInit': 215})
check('partner filter mode comes from the partner channel instrument',
      rms(xPartHP, 0.5, 1.5) < 0.2 * rms(xPartLP, 0.5, 1.5),
      'rms hp-partner %.1f vs lp-partner %.1f' % (rms(xPartHP, 0.5, 1.5), rms(xPartLP, 0.5, 1.5)))

# --- ramp curves (feature v3) ---------------------------------------------------
# linear pitch: constant speed in log-pitch space - midway through
# the ~0.74 s glide (byte 0x28) the pitch sits halfway (+0.25
# octave = ~205 Hz); the log case above reads ~236 Hz there
x = render_case('pitchlin', note_rows(108), sampleList=loopSine, volCmd=0xff,
                featVer=3, pitch=((160, 0x28, 1),))
fMid = peak_freq(x, 0.30, 0.45)
fLate = peak_freq(x, 3.0, 4.0)
check('pitch envelope linear glide', abs(fLate / 243.6 - 1) < 0.03 and 195.0 < fMid < 225.0,
      'mid %.2f late %.2f expected 243.60 (log mid ~236)' % (fMid, fLate))

# linear amp attack: constant velocity, full range in ~0.99 s at
# byte 0x20 (best-fit interval 2, rate 6) - mid-window RMS sits at
# ~0.45 of settled (the log attack would already be ~0.9)
x = render_case('attlin', note_rows(108), sampleList=loopSine,
                vol=((255, 0x20, 1),), featVer=3)
mid = rms(x, 0.40, 0.50)
late = rms(x, 1.6, 2.0)
check('amp linear attack ~mid at 0.45s', late > 800.0 and 0.36 < mid / late < 0.62,
      'mid %.1f late %.1f ratio %.3f (log would be ~0.9)' % (mid, late, mid / late))

# trunk release: the velocity-mode decay - starts slow (velocity
# builds up), dies to silence in tens of ms at byte 0x20
x = render_case('trunkrel', note_rows(108, off_at=rel_row, off_byte=NOTE_REL),
                sampleList=loopSine, relEnable=True, rel=((0, 0x20, 2),), featVer=3)
before = rms(x, rel_t - 0.3, rel_t - 0.05)
just = rms(x, rel_t + 0.002, rel_t + 0.012)
gone = rms(x, rel_t + 0.15, rel_t + 0.3)
check('=== trunk release decays fast', just > 0.3 * before and gone < 0.02 * before,
      'before %.1f just %.1f gone %.1f' % (before, just, gone))

# TVF-F linear sweep (same shape as the log sweep case)
xSwpL = render_case('tvfsweeplin', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                    featVer=3, tvfF=((24, 0xff, 0), (255, 0x30, 1)))
hfEarlyL = band_ratio(xSwpL, 0.1, 0.3, 6000, 20000)
hfLateL = band_ratio(xSwpL, 2.0, 3.0, 6000, 20000)
check('TVF-F linear sweep opens', hfLateL > 3.0 * hfEarlyL and hfLateL > 0.5 * hfOpen,
      'hf early %.3f late %.3f open %.3f' % (hfEarlyL, hfLateL, hfOpen))

# --- amp modulator + wave gain (feature v7) -----------------------------------
# Product law: a snapped-to-zero modulator silences the voice even
# with the volume envelope snapped full; half level halves the level
xAmOff = render_case('ampmod0', note_rows(108), sampleList=loopSine, volCmd=0xff,
                     featVer=7, ampMod=((0, 0xff, 0),))
xAmHalf = render_case('ampmodhalf', note_rows(108), sampleList=loopSine, volCmd=0xff,
                      featVer=7, ampMod=((128, 0xff, 0),))
xAmFull = render_case('ampmodfull', note_rows(108), sampleList=loopSine, volCmd=0xff,
                      featVer=7, ampMod=((255, 0xff, 0),))
check('amp-mod product zero silences', rms(xAmOff, 0.5, 1.5) < 0.01 * rms(xAmFull, 0.5, 1.5),
      'rms %.1f vs %.1f' % (rms(xAmOff, 0.5, 1.5), rms(xAmFull, 0.5, 1.5)))
check('amp-mod product half halves level',
      0.35 < rms(xAmHalf, 0.5, 1.5) / rms(xAmFull, 0.5, 1.5) < 0.65,
      'ratio %.3f' % (rms(xAmHalf, 0.5, 1.5) / rms(xAmFull, 0.5, 1.5)))

# tremolo loop: unity/zero stages looping - some 50 ms windows sing
# at full level, others (just after the switch to zero) are near mute
xTrem = render_case('ampmodtrem', note_rows(108), sampleList=loopSine, volCmd=0xff,
                    featVer=7, ampMod=((255, 0x50, 0), (0, 0x50, 0)), ampModLoop=(0, 1))
win = [rms(xTrem, 1.0 + 0.05 * i, 1.05 + 0.05 * i) for i in range(60)]
check('amp-mod tremolo loop modulates', max(win) > 5.0 * max(min(win), 1e-9) and max(win) > 0.5 * rms(xAmFull, 0.5, 1.5),
      'win max %.1f min %.1f' % (max(win), min(win)))

# Sum law: with the volume envelope snapped to zero, a Sum modulator
# still sounds (it adds), where the same Product modulator is silent
xSum = render_case('ampmodsum', note_rows(108), sampleList=loopSine, volCmd=0xff,
                   featVer=7, vol=((0, 0xff),), ampMod=((255, 0xff, 1),))
xProd0 = render_case('ampmodprod0', note_rows(108), sampleList=loopSine, volCmd=0xff,
                     featVer=7, vol=((0, 0xff),), ampMod=((255, 0xff, 0),))
check('amp-mod sum adds over silent volume env',
      rms(xSum, 0.5, 1.5) > 0.3 * rms(xAmFull, 0.5, 1.5) and rms(xProd0, 0.5, 1.5) < 0.01 * rms(xSum, 0.5, 1.5),
      'sum %.1f prod %.1f full %.1f' % (rms(xSum, 0.5, 1.5), rms(xProd0, 0.5, 1.5), rms(xAmFull, 0.5, 1.5)))

# wave gain steps: quiet sine so x8 does not clip; level scales x2/x8
wgSine = [{'data': sine(2048, 8, amp=6000), 'rate': 44100, 'loop': (0, 2048, 0)}]
xWg1 = render_case('wg1', note_rows(108), sampleList=wgSine, volCmd=0xff, featVer=7, waveGain=0)
xWg2 = render_case('wg2', note_rows(108), sampleList=wgSine, volCmd=0xff, featVer=7, waveGain=1)
xWg8 = render_case('wg8', note_rows(108), sampleList=wgSine, volCmd=0xff, featVer=7, waveGain=3)
r2 = rms(xWg2, 0.5, 1.5) / rms(xWg1, 0.5, 1.5)
r8 = rms(xWg8, 0.5, 1.5) / rms(xWg1, 0.5, 1.5)
check('wave gain x2 doubles level', 1.6 < r2 < 2.5, 'ratio %.2f' % r2)
check('wave gain x8 octuples level', r8 > 5.0, 'ratio %.2f' % r8)

# --- effects DSP: bypass, echo, sends (feature v8) ---------------------------
# one-shot burst sample: 256 samples of tone, then silence. at note
# 108 it plays at the center rate, so the burst lasts ~5.8 ms.
burst = [int(20000 * math.sin(2 * math.pi * 440 * i / SR)) for i in range(256)] + [0] * 8192
burstSine = [{'data': burst, 'rate': SR, 'loop': None}]

def _dsp_rows(fxsend=False):
    # DSP setup on rows 0-3 (echo, ~100 ms, fb ~0.49, full wet), the
    # click is retriggered at row 6 (t = 0.72 s) once everything is
    # loaded (program loads zero the delay memory)
    rows = [{'note': 108, 'fx': (0x30, 1)},
            {'fx': (0x31, 34)},
            {'fx': (0x32, 128)},
            {'fx': (0x33, 255)}]
    if fxsend:
        rows += [{'fx': (0x11, 255)}, {'fx': (0x12, 255)}]
    while len(rows) < 6:
        rows.append({})
    rows.append({'note': 108})
    rows += [{}] * (PATLEN - len(rows))
    return rows

def _echo_windows(x, t2):
    d = rms(x, t2, t2 + 0.02)
    q = rms(x, t2 + 0.03, t2 + 0.08)
    e1 = rms(x, t2 + 0.09, t2 + 0.12)
    e2 = rms(x, t2 + 0.19, t2 + 0.22)
    return d, q, e1, e2

# echo with instrument sends C/D at full
xEcho = render_case('dspecho', _dsp_rows(), sampleList=burstSine, volCmd=0xff,
                    featVer=8, sendC=255, sendD=255)
d, q, e1, e2 = _echo_windows(xEcho, 0.72)
check('DSP echo repeats the burst', e1 > 0.3 * d and q < 0.05 * d,
      'direct %.1f quiet %.1f echo1 %.1f' % (d, q, e1))
check('DSP echo feedback decays', e2 < e1 and e2 > 0.05 * d,
      'echo1 %.1f echo2 %.1f direct %.1f' % (e1, e2, d))

# no sends: the wet path stays silent even with the echo loaded
xEchoDry = render_case('dspechodry', _dsp_rows(), sampleList=burstSine, volCmd=0xff,
                       featVer=8, sendC=0, sendD=0)
d0, q0, e10, e20 = _echo_windows(xEchoDry, 0.72)
check('DSP echo silent with zero sends', e10 < 0.02 * d0,
      'direct %.1f echo1 %.1f' % (d0, e10))

# pattern sends 11xx/12xx open the wet path on a zero-send instrument
xEchoFx = render_case('dspechofx', _dsp_rows(fxsend=True), sampleList=burstSine, volCmd=0xff,
                      featVer=8, sendC=0, sendD=0)
df, qf, e1f, e2f = _echo_windows(xEchoFx, 0.72)
check('DSP pattern sends 11xx/12xx open the wet path', e1f > 0.3 * df,
      'direct %.1f echo1 %.1f' % (df, e1f))

# bypass (type 0, the default) ignores the sends entirely
rowsB = [{'note': 108}] + [{}] * 5 + [{'note': 108}] + [{}] * (PATLEN - 7)
xByp = render_case('dspbypass', rowsB, sampleList=burstSine, volCmd=0xff,
                   featVer=8, sendC=255, sendD=255)
db, qb, e1b, e2b = _echo_windows(xByp, 0.72)
check('DSP bypass plays dry only', e1b < 0.02 * db and db > 0.3 * d,
      'direct %.1f echo-win %.1f' % (db, e1b))

# custom assembled program (30xx = 02): the song carries the example
# echo source in its FLAG block; it must assemble on load and echo
# like the built-in one
XPDSP_EXAMPLE = '''
' Stereo echo - the example XP DSP program.
#COEF
fb = 0.49
mix = 1.0
#ADRS
ringL = 0
ringR = &H8000
delay = ms100
readL = ringL + delay
readR = ringR + delay
#PROG
eram.read readL
load wetL
mul eram, fb
acc = iram + mul
eram.write ringL
mul eram, mix
load dryL
acc = iram + mul
store dryL
eram.read readR
load wetR
mul eram, fb
acc = iram + mul
eram.write ringR
mul eram, mix
load dryR
acc = iram + mul
store dryR
emit
emit
#END
'''

def _custom_rows():
    rows = [{'note': 108, 'fx': (0x30, 2)}]
    rows += [{}] * 5
    rows.append({'note': 108})
    rows += [{}] * (PATLEN - len(rows))
    return rows

xCust = render_case('dspcustom', _custom_rows(), sampleList=burstSine, volCmd=0xff,
                    featVer=8, sendC=255, sendD=255, xpDsp=XPDSP_EXAMPLE)
dc, qc, e1c, e2c = _echo_windows(xCust, 0.72)
check('DSP custom program echoes', e1c > 0.3 * dc and qc < 0.05 * dc and e2c < e1c,
      'direct %.1f quiet %.1f echo1 %.1f echo2 %.1f' % (dc, qc, e1c, e2c))

# 30xx = 02 with no source in the song: falls back to bypass (dry only)
xCustNone = render_case('dspcustomnone', _custom_rows(), sampleList=burstSine, volCmd=0xff,
                        featVer=8, sendC=255, sendD=255)
dn, qn, e1n, e2n = _echo_windows(xCustNone, 0.72)
check('DSP custom type without source is bypass', e1n < 0.02 * dn and dn > 0.3 * d,
      'direct %.1f echo-win %.1f' % (dn, e1n))

# multiple custom programs: slot 1 (30xx = 03) is the same echo with
# zero feedback (one repeat only) while slot 0 (30xx = 02) decays
_prog2 = XPDSP_EXAMPLE.replace('fb = 0.49', 'fb = 0.0')
_rowsP2 = [{'note': 108, 'fx': (0x30, 3)}] + [{}] * 5 + [{'note': 108}]
_rowsP2 += [{}] * (PATLEN - len(_rowsP2))
xP2 = render_case('dspprog2', _rowsP2, sampleList=burstSine, volCmd=0xff,
                  featVer=8, sendC=255, sendD=255,
                  xpDsp={0: XPDSP_EXAMPLE, 1: _prog2})
d2, q2, e12, e22 = _echo_windows(xP2, 0.72)
check('DSP custom program 2 (30xx=03) echoes once', e12 > 0.3 * d2 and e22 < 0.02 * d2,
      'direct %.1f echo1 %.1f echo2 %.1f' % (d2, e12, e22))

# switching programs mid-song: slot 0 echo, then 3000 (nothing =
# bypass), then slot 1. bursts on rows 0, 6, 12, 18, 24, 30
_rowsSw = [{}] * PATLEN
_rowsSw[0] = {'note': 108, 'fx': (0x30, 2)}
_rowsSw[6] = {'note': 108}
_rowsSw[12] = {'note': 108, 'fx': (0x30, 0)}
_rowsSw[18] = {'note': 108}
_rowsSw[24] = {'note': 108, 'fx': (0x30, 3)}
_rowsSw[30] = {'note': 108}
xSw = render_case('dspprogswitch', _rowsSw, sampleList=burstSine, volCmd=0xff,
                  featVer=8, sendC=255, sendD=255,
                  xpDsp={0: XPDSP_EXAMPLE, 1: _prog2})
dSw, qSw, e1Sw, e2Sw = _echo_windows(xSw, 0.72)
dSw0, qSw0, e1Sw0, e2Sw0 = _echo_windows(xSw, 2.16)
dSw1, qSw1, e1Sw1, e2Sw1 = _echo_windows(xSw, 3.60)
check('DSP program switch: slot0 echoes, 3000 bypasses, slot1 echoes once',
      e1Sw > 0.3 * dSw and e2Sw > 0.05 * dSw and
      e1Sw0 < 0.02 * dSw0 and dSw0 > 0.3 * d and
      e1Sw1 > 0.3 * dSw1 and e2Sw1 < 0.02 * dSw1,
      'slot0 e1 %.1f e2 %.1f | 3000 d %.1f e1 %.1f | slot1 e1 %.1f e2 %.1f' %
      (e1Sw, e2Sw, dSw0, e1Sw0, e1Sw1, e2Sw1))

# selecting an empty slot (30xx = 09, nothing stored there): bypass
_rowsP9 = [{'note': 108, 'fx': (0x30, 9)}] + [{}] * 5 + [{'note': 108}]
_rowsP9 += [{}] * (PATLEN - len(_rowsP9))
xP9 = render_case('dspprogempty', _rowsP9, sampleList=burstSine, volCmd=0xff,
                  featVer=8, sendC=255, sendD=255, xpDsp=XPDSP_EXAMPLE)
d9, q9, e19, e29 = _echo_windows(xP9, 0.72)
check('DSP empty program slot (30xx=09) is bypass', e19 < 0.02 * d9 and d9 > 0.3 * d,
      'direct %.1f echo1 %.1f' % (d9, e19))

# --- A-4 tuning ---------------------------------------------------------
# the same song at A4=880 must sound exactly one octave up: the
# pitch table carries the tuning, and writePitch's reference is the
# fixed A4=440 C4 (scaling it by the tuning would cancel the effect)
xT440 = render_case('tune440', note_rows(108), sampleList=wgSine, volCmd=0xff,
                    tuning=440.0)
xT880 = render_case('tune880', note_rows(108), sampleList=wgSine, volCmd=0xff,
                    tuning=880.0)
f440 = peak_freq(xT440, 0.3, 1.3)
f880 = peak_freq(xT880, 0.3, 1.3)
check('A-4 tuning shifts pitch', f440 > 0 and 1.9 < f880 / f440 < 2.1,
      '440: %.1f Hz 880: %.1f Hz ratio %.3f' % (f440, f880, f880 / f440))

# --- looped-sample pitch exactness --------------------------------------
# wrap-chain (and, for FCE, alignment) cells are fetched and played
# on every loop iteration, so without compensation a looped sample
# sounds flat by playedLen/loopLen (LDPCM backward +12 cells, FCE
# backward +48, FCE forward pads+chain). writePitch scales the cell
# rate by the played/source ratio; these checks pin it (0.4% tol is
# ~7 cents, well under the old 10-40 cent errors; the 5 s window
# keeps the FFT bin at 0.2 Hz).
backSine = [{'data': sine(2048, 8), 'rate': 44100, 'loop': (0, 2048, 1)}]
xBack = render_case('loopbackpitch', note_rows(108), sampleList=backSine, volCmd=0xff)
fBack = peak_freq(xBack, 0.5, 5.5)
check('LDPCM backward loop pitch exact', abs(fBack / 172.27 - 1) < 0.004,
      'measured %.2f Hz expected 172.27' % fBack)

fceOdd = [{'data': fce_encode_stream(sine(1000, 8)), 'rate': 44100,
           'loop': (0, 1000, 0), 'depth': 17, 'count': 1000}]
xFceOdd = render_case('loopfceodd', note_rows(108), sampleList=fceOdd, volCmd=0xff)
fFceOdd = peak_freq(xFceOdd, 0.5, 5.5)
check('FCE forward odd loop pitch exact', abs(fFceOdd / 352.8 - 1) < 0.004,
      'measured %.2f Hz expected 352.80' % fFceOdd)

# --- sample position (91xx) ----------------------------------------------
longSine = [{'data': sine(8192, 32, amp=20000), 'rate': 44100, 'loop': None}]

def _pos_rows(jump):
    # 90xx: low byte of the offset. 64 cells into a 256-sample-period
    # sine is a quarter-period phase shift (a 256-multiple would be
    # phase-identical and invisible).
    rows = [{'note': 108}]
    if jump:
        rows[0] = {'note': 108, 'fx': (0x90, 64)}
    return rows + [{}] * (PATLEN - 1)

xPos0 = render_case('samppos0', _pos_rows(False), sampleList=longSine, volCmd=0xff)
xPos1 = render_case('samppos1', _pos_rows(True), sampleList=longSine, volCmd=0xff)
diffRMS = float(np.sqrt(np.mean((xPos0[int(0.02*SR):int(0.15*SR)] -
                                 xPos1[int(0.02*SR):int(0.15*SR)]) ** 2)))
lvl0 = rms(xPos0, 0.02, 0.15)
lvl1 = rms(xPos1, 0.02, 0.15)
check('9xxx sample position jumps into the sample',
      diffRMS > 0.5 * lvl0 and 0.6 < lvl1 / lvl0 < 1.5,
      'diff %.1f lvl %.1f/%.1f' % (diffRMS, lvl0, lvl1))

# --- instrument macros: volume decay, F7 restart, F5 freeze --------------
# macro records: (type, vals, delay, loop, speed); VOL=0. speed 6 =
# one step per row (rows are 6 ticks at this tempo).
def _macro_rows(fxrows):
    rows = [{'note': 108}] + [{}] * (PATLEN - 1)
    for r, fx in fxrows:
        rows[r] = dict(rows[r])
        rows[r]['fx'] = fx
    return rows

volDecay = [(0, [255, 0], 0, 255, 6)]
xMac = render_case('macvol', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                   macros=volDecay)
eMac = rms(xMac, 0.03, 0.09)
lMac = rms(xMac, 0.35, 0.5)
check('volume macro decays the note', eMac > 5 * max(lMac, 1.0),
      'early %.1f late %.1f' % (eMac, lMac))

# F7xx (restart macro 0) brings a finished macro back to its first step
volSteps = [(0, [255, 200, 0], 0, 255, 6)]
xMacR = render_case('macrst', _macro_rows([(4, (0xf7, 0))]), sampleList=noiseLoop,
                    volCmd=0xff, macros=volSteps)
preR = rms(xMacR, 0.36, 0.47)
postR = rms(xMacR, 0.49, 0.59)
check('F7xx restarts the volume macro', postR > 4 * max(preR, 1.0),
      'pre %.1f post %.1f' % (preR, postR))

# F5xx (disable macro 0) freezes the macro where it is: the note stops
# decaying and holds the level it had at the freeze row
volRamp = [(0, [255, 210, 170, 130, 90, 50, 10, 0], 0, 255, 6)]
xMacF = render_case('macfrz', _macro_rows([(2, (0xf5, 0))]), sampleList=noiseLoop,
                    volCmd=0xff, macros=volRamp)
xMacC = render_case('macctl', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                    macros=volRamp)
frzLate = rms(xMacF, 0.62, 0.74)
ctlLate = rms(xMacC, 0.62, 0.74)
check('F5xx freezes the volume macro', frzLate > 2.5 * max(ctlLate, 1.0),
      'frozen %.1f control %.1f' % (frzLate, ctlLate))

# --- TVF cutoff slides (1Bxx up / 1Cxx down) --------------------------------
def _slide_rows(code, val):
    # slide armed on row 1: a slide on the note row itself is dropped
    # by the key-on reset (note-scoped, like GP's 1Bxx/1Cxx)
    rows = [{'note': 108}, {'fx': (code, val)}]
    return rows + [{}] * (PATLEN - 2)

xSlideUp = render_case('tvfslideup', _slide_rows(0x1b, 16), sampleList=noiseLoop,
                       volCmd=0xff, featVer=5, tvfFInit=24)
hfSlideUp = band_ratio(xSlideUp, 0.9, 1.7, 6000, 20000)
check('1Bxx slides the TVF cutoff up', hfSlideUp > 0.6 * hfOpen,
      'hf %.3f vs open %.3f shut %.3f' % (hfSlideUp, hfOpen, hfInitShut))

xSlideDn = render_case('tvfslidedn', _slide_rows(0x1c, 16), sampleList=noiseLoop,
                       volCmd=0xff, featVer=5)
hfSlideDn = band_ratio(xSlideDn, 0.9, 1.7, 6000, 20000)
check('1Cxx slides the TVF cutoff down', hfSlideDn < 0.35 * hfOpen,
      'hf %.3f vs open %.3f' % (hfSlideDn, hfOpen))

# a slide on the note row itself is dropped by the key-on reset
# (note-scoped, like GP): level stays parked shut
xSlideKey = render_case('tvfslidekey', _slide_rows(0x1b, 0), sampleList=noiseLoop,
                        volCmd=0xff, featVer=5, tvfFInit=24)
hfSlideKey = band_ratio(xSlideKey, 0.9, 1.7, 6000, 20000)
check('1B00 stops the slide (stays shut)', hfSlideKey < 0.35 * hfOpen,
      'hf %.3f' % hfSlideKey)

# --- chip macros (ex slots) --------------------------------------------------
# Ex1 = TVF cutoff macro: with no TVF-F chain it owns the cutoff
xEx1 = render_case('excut', note_rows(108), sampleList=noiseLoop, volCmd=0xff,
                   featVer=5, tvfFInit=24, macros=[(5, [255], 0, 255, 1)])
hfEx1 = band_ratio(xEx1, 0.5, 1.5, 6000, 20000)
check('Ex1 macro opens a parked-shut TVF', hfEx1 > 0.7 * hfOpen,
      'hf %.3f vs open %.3f' % (hfEx1, hfOpen))

# Ex3 = wave gain macro: value 1 = x2 against the plain instrument
xEx3 = render_case('exwg', note_rows(108), sampleList=wgSine, volCmd=0xff,
                   featVer=7, macros=[(7, [1], 0, 255, 1)])
rEx3 = rms(xEx3, 0.5, 1.5) / rms(xWg1, 0.5, 1.5)
check('Ex3 macro sets the wave gain step', 1.6 < rEx3 < 2.5, 'ratio %.2f' % rEx3)

# Ex4 = DSP send C macro: opens the wet path on a zero-send instrument
xEx4 = render_case('exsendc', _dsp_rows(), sampleList=burstSine, volCmd=0xff,
                   featVer=8, sendC=0, sendD=0, macros=[(15, [255], 0, 255, 1)])
de, qe, e1e, e2e = _echo_windows(xEx4, 0.72)
check('Ex4 macro opens DSP send C', e1e > 0.3 * de,
      'direct %.1f echo1 %.1f' % (de, e1e))

print()
if fails:
    print('FAILURES:', ', '.join(fails))
    sys.exit(1)
print('ALL PASS')
