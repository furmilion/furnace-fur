#!/usr/bin/env python3
# Exact Python mirror of gpLib's effectsSection() + chorusLfo() (gp_effects.cpp)
# for designing the GP effect program: the topology is fixed in silicon, but
# all coefficients (ram2 words) and the ERAM delay layout (base registers)
# are configurable - on the real SC-55 the MCU firmware writes them.
#
#   python3 fxsim.py          -> impulse response check of the default program
#                                (reverb decay, chorus modulation)
#
# Scaling facts mirrored from gpLib:
#   multi(x,c)>>5 used as (m>>1)+(carry) -> gain x*c/128, c signed int8
#   eram words: 14-bit mantissa + 2-bit shift (eramPack/eramUnpack)
#   reads at base+tv see the nearest WRITE base below (the sweep tv
#   decrements every iteration); read-before-write at the same base means
#   strictly below.
import math, sys

E = 0x4000

def sign20(v):
    v &= 0xfffff
    return v - 0x100000 if v & 0x80000 else v

def addclip20(a, b, c):
    s = (a + b + c) & 0xfffff
    neg = a & b & ~s & 0x80000
    pos = ~a & ~b & s & 0x80000
    return 0x80000 if neg else 0x7ffff if pos else s

def multi(val1, val2):
    product = sign20(val1 & 0xfffff) * val2
    sign = -1 if (product << 4) & 0x80000000 else 0
    r = (product & 0x1ffffff) | (sign & ~0x1ffffff & 0xffffffff)
    # interpret as int32
    return r - 0x100000000 if r & 0x80000000 else r

def i8(v): return v - 256 if v > 127 else v

class Fx:
    def __init__(self):
        self.eram = [0] * E
        self.r2 = [[0]*16 for _ in range(32)]   # ram2 (16-bit words)
        self.r1 = [[0]*8 for _ in range(32)]    # ram1 (20-bit words)
        self.rcsum = [0, 0]
        self.tv = 0x3fff

    def unpack(self, addr, type=0):
        data = self.eram[addr & (E-1)]
        sh = (data >> 14) & 3
        val = (data & 0x3fff) << 18
        if val & 0x80000000: val -= 0x100000000
        return val >> (18 - sh*2 + type)

    def pack(self, addr, val):
        top = (val >> 13) & 0x7f
        if top & 0x40: top ^= 0x7f
        sh = 3 if top >= 16 else 2 if top >= 4 else 1 if top >= 1 else 0
        self.eram[addr & (E-1)] = ((val >> (sh*2)) & 0x3fff) | (sh << 14)

    # ---- the chorus LFO address walk (chorusLfo) ----
    def chorus_lfo(self):
        r1, r2 = self.r1[31], self.r2[31]
        b15 = 1 if r2[8] & 0x8000 else 0
        b6 = 1 if r2[7] & 0x40 else 0
        b7 = 1 if r2[7] & 0x80 else 0
        address, address_end, address_loop = r1[4], r1[0], r1[2]
        sub_phase = (r2[8] & 0x3fff) + self.r2[r2[7] & 31][0]
        if True:  # nfs
            r2[8] = (r2[8] & ~0x3fff) | (sub_phase & 0x3fff)
        address_cnt = address
        address_cmp = int(((address_loop if b15 else address_end) & 0xfffff) == (address_cnt & 0xfffff))
        next_b15 = b15
        next_address = address_cnt
        address_cnt2 = (address_loop if (not b6 and address_cmp) else address_cnt)
        address_add = int((not address_cmp and b6 and not b15) or (not address_cmp and not b6))
        address_sub = int(not address_cmp and b6 and b15)
        if b7: address_cnt2 -= address_add - address_sub
        else:  address_cnt2 += address_add - address_sub
        address_cnt = address_cnt2 & 0xfffff
        b15 = int(bool(b6) and (b15 ^ address_cmp))
        if (sub_phase >> 14) & 7 >= 1:
            next_address, next_b15 = address_cnt, b15
        r1[4] = next_address  # active && nfs
        r2[8] = (r2[8] & ~0x8000) | (next_b15 << 15)
        t2 = (r1[4] - address_loop) & 0xffff
        self.r2[29][10] = (address_end - t2) & 0xffff
        self.r2[29][11] = r1[4] & 0xffff

    # ---- the effects microprogram (effectsSection) ----
    def effects(self):
        r1a, r1b = self.r1[28], self.r1[29]
        r2a, r2b = self.r2[28], self.r2[29]
        r2d, r2l = self.r2[30], self.r2[31]
        tv = self.tv
        mixret = [0]*6
        sendret = [0]*6

        # chorus crossfade gains from the LFO phase
        phase = r2l[8]
        if phase & 0x8000: r2l[9] = phase & 0x7fff
        else: r2l[10] = phase & 0x7fff
        if (0x4000 - phase) & 0x8000: r2l[10] = (0x4000 - phase) & 0x7fff
        else: r2l[9] = (0x4000 - phase) & 0x7fff

        # one-pole input filters on the two send sums
        v1 = r2l[1]
        m1 = multi(r1b[1], i8(v1 >> 8)) >> 5
        m2 = multi(self.rcsum[1], i8(v1 & 255)) >> 5
        r1b[1] = addclip20(m1 >> 1, m2 >> 1, (m1 | m2) & 1)
        v1 = r2d[1]
        m1 = multi(r1b[0], i8(v1 >> 8)) >> 5
        m2 = multi(self.rcsum[0], i8(v1 & 255)) >> 5
        r1b[0] = addclip20(m1 >> 1, m2 >> 1, (m1 | m2) & 1)

        def allpass(inp, base, coef, out_state):
            v2 = 0
            s1 = self.unpack(base + tv, 1)
            s2 = self.unpack(base + tv)
            if (coef & 0x30) != 0: v2 = s1
            v3 = addclip20(inp, v2 ^ 0xfffff, 1)
            m2 = multi(v3, i8(coef & 255)) >> 5
            out_state[0] = addclip20(m2 >> 1, s2, m2 & 1)
            return v3

        v1 = r2d[4]
        m1 = multi(r1b[0], i8(v1 >> 8)) >> 6
        st = [r1b[5]]; r1b[4] = allpass(m1, r2a[1], v1, st); r1b[5] = st[0]
        st = [r1a[0]]; r1b[5] = allpass(r1b[5], r2a[2], r2d[4], st); r1a[0] = st[0]
        st = [r1a[1]]; r1a[0] = allpass(r1a[0], r2a[3], r2d[4], st); r1a[1] = st[0]
        r1a[2] = self.unpack(r2a[5] + tv)
        st = [r1a[3]]; r1a[1] = allpass(r1a[1], r2a[4], r2d[5], st); r1a[3] = st[0]
        r1a[4] = self.unpack(r2b[1] + tv)

        # damping integrators
        v1 = r2d[7]
        m1 = multi(r1b[2], i8(v1 >> 8)) >> 5
        s1 = self.unpack(r2b[0] + tv)
        m2 = multi(s1, i8(v1 & 255)) >> 5
        r1b[2] = addclip20(m1 >> 1, m2 >> 1, (m1 | m2) & 1)
        self.pack(r2a[0] + tv, r1b[4])
        v1 = r2d[8]
        m1 = multi(r1b[3], i8(v1 >> 8)) >> 5
        s1 = self.unpack(r2b[8] + tv)
        m2 = multi(s1, i8(v1 & 255)) >> 5
        r1b[3] = addclip20(m1 >> 1, m2 >> 1, (m1 | m2) & 1)
        self.pack(r2a[1] + tv, r1b[5])
        self.pack(r2a[2] + tv, r1a[0])

        # 7: mix damping outputs with the effects envelope level (r2d[9])
        v1 = r2d[9]
        v2 = r1a[3]
        m1 = multi(r1b[2], i8(v1 >> 8)) >> 5
        m2 = multi(r1b[3], i8(v1 >> 8)) >> 5
        r1a[3] = addclip20(v2, m1 >> 1, m1 & 1)
        r1a[5] = addclip20(v2, m2 >> 1, m2 & 1)
        self.pack(r2a[3] + tv, r1a[1])

        def comb(acc, state, coef):
            m1 = multi(state[0], i8(coef >> 8)) >> 5
            v2 = addclip20(acc[0], m1 >> 1, m1 & 1)
            acc[0] = v2
            m2 = multi(v2, i8(coef & 255)) >> 5
            state[0] = addclip20(state[0], m2 >> 1, m2 & 1)

        a3 = [r1a[3]]; a2 = [r1a[2]]; comb(a3, a2, r2d[6]); r1a[3], r1a[2] = a3[0], a2[0]
        r1a[1] = self.unpack(r2a[9] + tv)
        a5 = [r1a[5]]; a4 = [r1a[4]]; comb(a5, a4, r2d[6]); r1a[5], r1a[4] = a5[0], a4[0]
        r1b[4] = self.unpack(r2b[5] + tv)

        def comb_delay(state, base, coef, out):
            v2 = state[0]
            m1 = multi(v2, i8(coef >> 8)) >> 5
            s1 = self.unpack(base + tv)
            v3 = addclip20(m1 >> 1, s1, m1 & 1)
            state[0] = v3
            m2 = multi(v3, i8(coef & 255)) >> 5
            out[0] = addclip20(m2 >> 1, v2, m2 & 1)

        st = [r1a[1]]; o = [r1b[5]]; comb_delay(st, r2a[8], r2d[6], o); r1a[1], r1b[5] = st[0], o[0]
        self.pack(r2a[4] + tv, r1a[3])
        st = [r1b[4]]; o = [r1a[0]]; comb_delay(st, r2b[4], r2d[6], o); r1b[4], r1a[0] = st[0], o[0]
        self.pack(r2a[5] + tv, r1a[2])
        self.pack(r2b[0] + tv, r1a[5])

        # output taps
        r1a[5] = self.unpack(r2a[6] + tv)
        s1 = self.unpack(r2a[10] + tv)
        r1a[5] = addclip20(r1a[5], s1, 0)
        r1a[2] = self.unpack(r2b[2] + tv)
        s1 = self.unpack(r2b[6] + tv)
        t1 = addclip20(s1, r1a[2], 0)
        r1a[5] = addclip20(t1, r1a[5], 0)
        r1a[2] = self.unpack(r2a[7] + tv)
        s1 = self.unpack(r2a[11] + tv)
        r1a[2] = addclip20(r1a[2], s1, 0)
        r1a[3] = self.unpack(r2b[3] + tv)
        s1 = self.unpack(r2b[7] + tv)
        t1 = addclip20(s1, r1a[2], 0)
        r1a[2] = addclip20(t1, r1a[3], 0)
        self.pack(r2b[1] + tv, r1a[4])
        self.pack(r2a[8] + tv, r1a[1])

        def output(inp, coef, idx):
            mixret[idx] = multi(inp, i8(coef >> 8)) >> 5
            sendret[idx] = multi(inp, i8(coef & 255)) >> 5

        output(r1a[5], r2d[2], 0)
        t1 = self.unpack(r2b[10] + tv + 1)
        self.pack(r2a[9] + tv, r1b[5])
        r1b[5] = t1
        output(r1a[2], r2d[3], 1)
        r1a[1] = self.unpack(r2b[11] + tv + 1)

        def chorus_tap(base, gain, write_base, write_value, state):
            s1 = self.unpack(base + tv)
            self.pack(write_base + tv, write_value)
            m1 = multi(s1, i8(gain >> 8)) >> 5
            m2 = multi(state[0], i8(gain >> 8)) >> 5
            t2 = addclip20(s1, (m1 >> 1) ^ 0xfffff, 1)
            state[0] = addclip20(t2, m2 >> 1, m2 & 1)

        st = [r1b[5]]; chorus_tap(r2b[10], r2l[9], r2b[4], r1b[4], st); r1b[5] = st[0]
        st = [r1a[1]]; chorus_tap(r2b[11], r2l[10], r2b[5], r1a[0], st); r1a[1] = st[0]
        self.pack(r2b[9] + tv, r1b[1])
        output(r1b[5], r2l[2], 2)
        output(r1b[5], r2l[3], 3)
        output(r1a[1], r2l[4], 4)
        output(r1a[1], r2l[5], 5)
        return mixret, sendret

    def step(self, inp=(0, 0)):
        self.rcsum[0], self.rcsum[1] = inp
        self.tv = (self.tv - 1) & 0x3fff
        mixret, sendret = self.effects()
        self.chorus_lfo()
        return mixret, sendret

# ---- the default effect program (the parameter set the platform writes) ----
# layout: eram base words (delays are gaps between consecutive write bases);
# rates: 33103.45 iterations/s.
def program(fx, time=180, damp=64, revLevel=180, chorusRate=400, chorusDepth=640, chorusLevel=160):
    """Default effect program, crafted for stability (validated in fxsim).

    All internal multiplies are c/64 (unity 64, coefficient bytes are int8 ->
    gains 0..2).  Stability rule for the reverb (empirically validated):
        hi/64 + mix*(lo_d/64)/(1-f0/64)/(1-hi/64) < ~0.85
    so we keep mix=0.5 (env target 64), lo_d=1, f0<=24 and hi<=50.
    """
    r2a, r2b, r2d, r2l = fx.r2[28], fx.r2[29], fx.r2[30], fx.r2[31]
    # ERAM delay layout (write bases in cyclic order a0..a5, b0, b1, a8, a9,
    # b4, b5, b9; each read base sees the nearest write base below it)
    r2a[0] = 0        # v3_1 (diffuser 1 return)
    r2a[1] = 512      # v3_2   d1=512 (15.5ms)
    r2a[2] = 896      # v3_3   d2=384 (11.6ms)
    r2a[3] = 1216     # v3_4   d3=320 (9.7ms)
    r2a[4] = 1472     # comb8 out     d4=256 (7.7ms)
    r2a[5] = 3100     # comb8 state   loop=1628 (49ms)
    r2b[0] = 4000     # comb9 out     (dampA reads state8 +900)
    r2b[1] = 5600     # comb9 state   loop=1600 (48ms)
    r2a[8] = 7000     # cd10 state    input from comb9 state +1400
    r2a[9] = 8620     # cd10 out      loop=1620 (49ms)
    r2b[4] = 9600     # cd11 state    input from cd10 out +980
    r2b[5] = 11240    # cd11 out      loop=1640 (50ms)
    r2b[9] = 12000    # chorus input line (bus 1)
    # output taps (read-only bases inside the gaps above their source line)
    r2a[6] = 3450;  r2a[7] = 3700    # comb8 state taps +350/+600
    r2a[10] = 2400; r2a[11] = 2700   # comb8 out taps +928/+1228
    r2b[2] = 5250;  r2b[3] = 5450    # comb9 out taps +1250/+1450
    r2b[6] = 6400;  r2b[7] = 6700    # comb9 state taps +800/+1100
    r2b[8] = 7500                    # damping B input (cd10 state +500)

    # chorus: walk range (depth words around a ~36ms centre delay)
    r1l = fx.r1[31]
    centre = r2b[9] + 1200
    r1l[2] = (centre - chorusDepth) & 0xfffff   # AddrLoop
    r1l[0] = (centre + chorusDepth) & 0xfffff   # AddrEnd
    r1l[4] = centre                              # AddrCurrent
    r2l[7] = 31 | 0x20 | 0x40   # pitch source = itself, okey, alt loop (ping-pong)
    r2l[0] = chorusRate & 0xffff
    r2l[8] = 0                  # Phase (sub-phase accumulator)

    # coefficients
    fb = 16 + (time * 32) // 255        # comb feedback hi: 16..48 (stability)
    f0 = (damp * 24) // 127             # damping pole 0..24
    fi = 32 + (damp * 20) // 127        # input filter pole 32..52 (darker up)
    r2d[1] = (fi << 8) | (64 - fi)      # reverb input filter (DC gain 1)
    r2l[1] = (48 << 8) | 16             # chorus input filter
    r2d[4] = (64 << 8) | 48             # diffuser input gain 1.0 + allpass g
    r2d[5] = 48                         # allpass 4 g (bits 4-5 = feedback gate)
    r2d[6] = (fb << 8) | 2              # comb: feedback hi, spread lo=2
    r2d[7] = (f0 << 8) | 1              # damping A (hi: leak, lo: gain)
    r2d[8] = (f0 << 8) | 1              # damping B
    r2d[0] = (64 << 8) | 0xBA           # effects env: snap to 64 (mix gain 0.5)
    fx.r2[30][9] = 64 << 7              # env level (calcTv would do this)
    rv = (revLevel * 127) // 255
    r2d[2] = (rv << 8) | 0              # reverb out L (mix/send)
    r2d[3] = (rv << 8) | 0
    cv = (chorusLevel * 127) // 255
    for s in (2, 3, 4, 5):
        r2l[s] = (cv << 8) | 0
    fx.r2[31][9] = 0; fx.r2[31][10] = 0

def impulse(n=200000, params=None):
    fx = Fx()
    program(fx, **(params or {}))
    outs = []
    for i in range(n):
        inp = (60000, 30000) if i == 0 else (0, 0)
        mixret, _ = fx.step(inp)
        outs.append(mixret)
    return outs

def main():
    ok = True
    # 1. Reverb impulse must decay for every parameter corner.
    for time in (0, 128, 255):
        for damp in (0, 64, 127):
            outs = impulse(60000, dict(time=time, damp=damp))
            env = [max(abs(o[0]) for o in outs[k*4096:(k+1)*4096]) for k in range(14)]
            peak = max(env)
            tail = max(env[-3:])
            decayed = tail < peak * 0.02
            ok &= decayed
            print('reverb time=%3d damp=%3d peak=%d tail=%d %s' %
                  (time, damp, peak, tail, 'DECAY-OK' if decayed else 'FAIL(sustained)'))
            print('   env:', ' '.join('%.3f' % (e / max(1, peak)) for e in env))
    # 2. Chorus: must be bounded and reach both taps (modulated delays).
    outs = impulse(60000, dict(chorusLevel=255))
    e2 = [max(abs(o[2]) for o in outs[k*4096:(k+1)*4096]) for k in range(14)]
    ok &= max(e2) > 0 and max(e2) < 4_000_000
    print('chorus env:', ' '.join('%d' % e for e in e2))
    print('FXSIM', 'PASS' if ok else 'FAIL')
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
