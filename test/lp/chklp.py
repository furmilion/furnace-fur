#!/usr/bin/env python3
# Headless render checks for the Furnace Roland LP platform.
#
# Builds minimal .fur modules with one Roland LP system (32 channels,
# defID 0x202) and a DIV_INS_LP instrument (feature "LP" v1), renders
# them with build/furnace and measures the output WAV:
#   * sample pitch law (note -> playback rate from the center rate)
#   * DPCM loop playback (seamless loop anchor/wrap encoding)
#   * envelope attack timing (rate 0x40 ~1 s to full)
#   * plain OFF hard-cuts the voice (no release envelope)
#   * === runs the release chain (and only === does)
#   * one-shot samples end in silence (decay tail, no DC hang)
#   * sample-map freq column drives the sounding pitch
#   * pattern volume scales the envelope target linearly
#   * 2Exx envelope rate reprogram, 2Fxx manual target holds on completion
#   * Ex1/Ex2 macros override envelope rate/level
#   * backward/ping-pong loops via the chip's hardware traversal bits
#   * 4 MiB / 16-bank ROM: samples past the old 1 MiB limit still play
#
#   python3 test/lp/chklp.py            (needs build/furnace)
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

def build_fur(path, rows,
              vol=((255, 0xff),), volLoop=(255, 255),
              relEnable=False, rel=((0, 0x40),), relLoop=(255, 255),
              volCmd=0x80, sampleList=None, initSample=0,
              noteMap=None, useSampleFlag=True, macros=(), tuning=440.0):
    hdr = b'-Furnace module-' + struct.pack('<HHI', 244, 0, 32) + b'\x00' * 8
    if sampleList is not None:
        samples = sampleList
    else:
        samples = [{'data': [0] * 16, 'rate': SR, 'loop': None}]
    inf2 = b''
    for s in ('chklp', 'test', 'Roland LP', '', '', '', '', ''):
        inf2 += cstr(s)
    inf2 += struct.pack('<f', tuning) + b'\x01' + struct.pack('<f', 1.0)
    inf2 += struct.pack('<HH', 32, 1) + struct.pack('<HH', 0x202, 32) + struct.pack('<fff', 1.0, 0.5, 0.0)
    inf2 += struct.pack('<I', 0) + b'\x01'
    inf2 += b'\x01' + struct.pack('<I', 1) + struct.pack('<I', 0)
    inf2 += b'\x02' + struct.pack('<I', 1) + struct.pack('<I', 0)
    inf2 += b'\x04' + struct.pack('<I', 1) + struct.pack('<I', 0)
    waveSlotBase = len(inf2) + 5
    inf2 += b'\x05' + struct.pack('<I', 0)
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

    lpfeat = (bytes([1, 1 if relEnable else 0]) +
              chain_bytes(vol, volLoop[0], volLoop[1]) +
              chain_bytes(rel, relLoop[0], relLoop[1]))
    ins2 = struct.pack('<HH', 260, 0x202) + feat(b'NA', cstr('tone')) + feat(b'LP', lpfeat)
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
    def smp_chunk(sm):
        data = sm['data']
        n = len(data)
        lp = sm.get('loop')
        mode = lp[2] if lp else 0
        ls, le = (lp[0], lp[1]) if lp else (-1, -1)
        c = cstr(sm.get('name', 's')) + struct.pack('<III', n, sm.get('rate', SR), sm.get('rate', SR))
        c += bytes([16, mode & 255, 0, 0]) + struct.pack('<ii', ls, le)
        c += struct.pack('<I', 0xffffffff) * 4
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
            if mask & 4: pat += bytes([(volCmd if n == 0 else v) & 255])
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
    w = wave.open(path, 'rb'); n = w.getnframes(); ch = w.getnchannels()
    s = np.frombuffer(w.readframes(n), dtype='<i2').astype(np.float64)
    w.close()
    s = s.reshape(-1, ch)
    return s[:, 0]  # LP is mono; ch0 is the voice mix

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

def render_case(tag, rows, **kw):
    fur = os.path.join('/tmp', 'lp_%s.fur' % tag)
    wav = os.path.join('/tmp', 'lp_%s.wav' % tag)
    build_fur(fur, rows, **kw)
    render(fur, wav)
    return read_wav(wav)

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

fr_notes = {96: 62.5, 108: 125.0, 120: 250.0}
fails = []

def check(name, ok, detail=''):
    print(('PASS' if ok else 'FAIL'), name, detail)
    if not ok:
        fails.append(name)

# sine sample: 2048 samples @ centerRate 32000, 8 cycles, whole-sample loop.
# at note 108 it plays at 32000 bytes/s -> 8 cycles per 2048 samples = 125 Hz.
loopSine = [{'data': sine(2048, 8), 'rate': 32000, 'loop': (0, 2048, 0)}]

# --- pitch law ---------------------------------------------------------------
for note, expect in fr_notes.items():
    x = render_case('pitch%d' % note, note_rows(note), sampleList=loopSine, volCmd=0xff)
    f = peak_freq(x, 0.5, 1.5)
    pk = peak(x, 0.5, 1.5)
    check('sample pitch note %d' % note, abs(f / expect - 1) < 0.02,
          'measured %.2f Hz expected %.2f peak %.0f' % (f, expect, pk))
    if note == 108:
        # gain staging sanity: near-full-scale sine at snap-full envelope
        # (measured peak ~14400 with the >>2 staging - headroom for
        # predictor/interpolation overshoot, still strong)
        check('full-scale level sane', 10000.0 < pk < 32767.0, 'peak %.0f' % pk)

# --- the useSample flag is not consulted (pure sample player, like GP) ----------
x = render_case('noflag', note_rows(108), sampleList=loopSine, useSampleFlag=False)
f = peak_freq(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('plays with useSample flag off', abs(f / 125.0 - 1) < 0.02 and r > 3000.0,
      'measured %.2f Hz rms %.1f' % (f, r))

# --- envelope attack timing ----------------------------------------------------
# rate 0x20: increment (8|0)<<(3+4) = 1024/sample -> the vol-0x80 target
# (envelopeLevel ~32.5M) takes ~31700 samples ~ 1 s
x = render_case('att20', note_rows(108), sampleList=loopSine, vol=((255, 0x20),))
early = rms(x, 0.05, 0.15)
late = rms(x, 1.6, 2.0)
check('attack 0x20 rising ~1s', late > 5.0 * early and late > 3000.0,
      'early %.1f late %.1f' % (early, late))

# --- OFF hard cut ------------------------------------------------------------
off_row = 12
off_t = off_row * ROW
x = render_case('offcut', note_rows(108, off_at=off_row, off_byte=NOTE_OFF),
                sampleList=loopSine)
before = rms(x, off_t - 0.3, off_t - 0.05)
after = rms(x, off_t + 0.1, off_t + 0.6)
check('OFF cuts dead', after < 0.01 * before,
      'before %.1f after %.1f' % (before, after))

# --- === release chain -------------------------------------------------------
rel_row = 8
rel_t = rel_row * ROW
x = render_case('rel', note_rows(108, off_at=rel_row, off_byte=NOTE_REL),
                sampleList=loopSine, relEnable=True, rel=((0, 0x20),))
before = rms(x, rel_t - 0.3, rel_t - 0.05)
just = rms(x, rel_t + 0.05, rel_t + 0.25)
gone = rms(x, rel_t + 1.4, rel_t + 2.0)
check('=== release decays ~1s', just > 0.5 * before and gone < 0.02 * before,
      'before %.1f just %.1f gone %.1f' % (before, just, gone))

# --- one-shot ends silent ------------------------------------------------------
shot = [{'data': sine(4096, 16), 'rate': 32000, 'loop': None}]
x = render_case('oneshot', note_rows(108), sampleList=shot)
play = rms(x, 0.03, 0.10)
tail = rms(x, 0.35, 0.9)
check('one-shot ends silent', play > 2000.0 and tail < 0.01 * play,
      'play %.1f tail %.1f' % (play, tail))

# --- sample-map freq drives pitch ---------------------------------------------
noteMap = [0] * 180
noteMap[108] = (96, 0)   # freq column 96 (one octave below), sample 0
x = render_case('mapfreq', note_rows(108), sampleList=loopSine, noteMap=noteMap)
f = peak_freq(x, 0.5, 1.5)
check('sample map freq column', abs(f / 62.5 - 1) < 0.02,
      'measured %.2f Hz expected 62.50' % f)

# --- pattern volume scales linearly --------------------------------------------
x = render_case('volq', note_rows(108), sampleList=loopSine, volCmd=0x40)
q = rms(x, 0.5, 1.5)
x = render_case('volf', note_rows(108), sampleList=loopSine, volCmd=0xff)
full = rms(x, 0.5, 1.5)
check('pattern volume 0x40 ~ 64/255 of full', abs(q / full - 64.0 / 255.0) < 0.04,
      'ratio %.3f expected %.3f' % (q / full, 64.0 / 255.0))

# --- 2Exx reprograms a running ramp at the new rate ------------------------------
# attack rate 0x14: increment 384/sample -> ~2.6 s to full at vol 0x80.
# 2Exx=0x7F at row 4 (0.48 s, ~18% volume) fast-forwards it to full.
rows = [{'note': 108}, {}, {}, {}, {'fx': (0x2e, 0x7f)}] + [{}] * (PATLEN - 5)
x = render_case('envrate', rows, sampleList=loopSine, vol=((255, 0x14),))
early = rms(x, 0.10, 0.25)
late = rms(x, 0.7, 1.0)
check('2Exx rate reprogram', late > 3800.0 and early < 0.25 * late,
      'early %.1f late %.1f' % (early, late))

# --- 2Fxx manual ramp holds (chain does not resume) --------------------------------
# looping single-stage attack (0x20, ~1 s); at row 2 arm rate, row 3 target 0
# -> manual decay to silence, stays silent (a resumed chain would re-attack
# to full within ~1 s)
rows = [{'note': 108}, {}, {'fx': (0x2e, 0x20)}, {'fx': (0x2f, 0x00)}] + [{}] * (PATLEN - 4)
x = render_case('envhold', rows, sampleList=loopSine, vol=((255, 0x20),), volLoop=(0, 0))
early = rms(x, 0.05, 0.15)
mid = rms(x, 0.55, 0.75)
late = rms(x, 1.5, 1.9)
check('2Fxx manual ramp holds', early > 300.0 and late < 0.02 * 4770.0 and mid < 0.5 * 4770.0,
      'early %.1f mid %.1f late %.1f' % (early, mid, late))

# --- Ex1 macro overrides every stage rate ------------------------------------------
# chain rate 0x14 is slow (~2.6 s); constant Ex1 macro [0x7F] makes it instant
x = render_case('macrate', note_rows(108), sampleList=loopSine,
                vol=((255, 0x14),), macros=[(5, [0x7f], 0)])
r = rms(x, 0.2, 0.5)
check('Ex1 envelope rate macro', r > 3800.0, 'rms %.1f' % r)

# --- Ex2 macro owns the envelope level ----------------------------------------------
# snap-full chain, but constant Ex2 macro [0xEF] (~half level at vol 0x80)
x = render_case('maclevel', note_rows(108), sampleList=loopSine,
                vol=((255, 0xff),), macros=[(6, [0xef], 0)])
r = rms(x, 0.5, 1.5)
check('Ex2 envelope level macro ~half', 1800.0 < r < 3000.0, 'rms %.1f' % r)

# --- backward / ping-pong loop encoding ----------------------------------------------
# asymmetric loop waveform (ramp-down sawtooth, whole-sample loop): forward
# playback wraps with a big positive jump per cycle, backward-heard playback
# wraps with a big negative jump, ping-pong (triangle) has no jumps at all.
def saw(n=2048, period=256, amp=28000):
    return [int(round(amp * (1.0 - 2.0 * (i % period) / (period - 1)))) for i in range(n)]

def jump_stats(x, t0, t1):
    a = int(t0 * SR); b = int(t1 * SR)
    d = np.diff(x[a:b])
    pos = float(d[d > 2000].sum())
    neg = float(-d[d < -2000].sum())
    tot = float(np.abs(d).sum())
    return pos, neg, tot

sawData = saw(257, 257)  # one ramp per loop: discontinuities only at the loop seams; pingpong cycle 512 (no pad bytes)
for mode, tag, name in ((0, 'sawfwd', 'forward'), (1, 'sawback', 'backward')):
    smp = [{'data': sawData, 'rate': 32000, 'loop': (0, 257, mode)}]
    x = render_case(tag, note_rows(108), sampleList=smp, volCmd=0xff)
    pos, neg, tot = jump_stats(x, 0.5, 1.5)
    r = rms(x, 0.5, 1.5)
    detail = 'pos %.0f neg %.0f rms %.0f' % (pos, neg, r)
    if mode == 0:
        check('saw forward loop jumps up', pos > 5.0 * max(neg, 1.0) and r > 3000.0, detail)
    elif mode == 1:
        f = peak_freq(x, 0.5, 1.5)
        check('saw backward loop jumps down', neg > 5.0 * max(pos, 1.0) and r > 3000.0 and abs(f / 125.0 - 1) < 0.02,
              detail + ' freq %.2f' % f)
# sine ping-pong through the hardware alternate traversal: the bounce
# integrates the same signed deltas on the return leg, which for an
# integer-cycle sine is again a sine - assert pitch and that the level
# does not walk away over the song (the cycle sums to exactly zero).
sinePing = [{'data': sine(2048, 8), 'rate': 32000, 'loop': (0, 2048, 2)}]
x = render_case('sineping', note_rows(108), sampleList=sinePing, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
rEarly = rms(x, 0.5, 1.5)
rLate = rms(x, 6.0, 7.0)
check('sine pingpong loop (hardware alternate)',
      abs(f / 125.0 - 1) < 0.02 and rEarly > 3000.0 and abs(rLate / rEarly - 1) < 0.2,
      'measured %.2f Hz rms %.0f->%.0f' % (f, rEarly, rLate))

# --- 4 MiB ROM banking ------------------------------------------------------------------
# five 200000-sample loops: whole-bank placement puts them in banks 0..4, so
# the fifth only fits the full 4 MiB ROM (the old 1 MiB limit dropped it).
bigSine = sine(200000, 8000)
bigList = [{'data': bigSine, 'rate': 32000, 'loop': (0, 200000, 0)} for _ in range(5)]
bankMap = [0] * 180
bankMap[108] = (108, 4)
x = render_case('bank4', note_rows(108), sampleList=bigList, noteMap=bankMap, volCmd=0xff)
f = peak_freq(x, 0.5, 1.5)
r = rms(x, 0.5, 1.5)
check('sample in bank 4 plays', r > 3000.0 and abs(f / 1280.0 - 1) < 0.02,
      'measured %.2f Hz rms %.1f' % (f, r))

# --- A-4 tuning ---------------------------------------------------------
xT440 = render_case('tune440', note_rows(108), sampleList=loopSine, volCmd=0xff,
                    tuning=440.0)
xT880 = render_case('tune880', note_rows(108), sampleList=loopSine, volCmd=0xff,
                    tuning=880.0)
f440 = peak_freq(xT440, 0.5, 1.5)
f880 = peak_freq(xT880, 0.5, 1.5)
check('A-4 tuning shifts pitch', f440 > 0 and 1.9 < f880 / f440 < 2.1,
      '440: %.1f Hz 880: %.1f Hz ratio %.3f' % (f440, f880, f880 / f440))

print()
if fails:
    print('FAILURES:', ', '.join(fails))
    sys.exit(1)
print('ALL PASS')
