#!/usr/bin/env python3
"""Disassembler for the Motorola DSP56300 family (24-bit words), as used
by the Xbox audio chip's GP and EP DSPs.

Written from the instruction encodings in Motorola's public "DSP56300
Family Manual" (appendix A). It covers what the DirectSound effects image
and the library's GP framework use; any word it does not know prints as
"dc $xxxxxx" so nothing is silently misread.

As a module: dis(words, index, pc) -> (text, size). As a tool:

    python tools/dsp56k_dis.py file.bin [--base N] [--start N] [--count N]

reads little-endian 32-bit words (the layout the Xbox library uses) and
prints one instruction per line. Nothing it prints is committed.
"""
import argparse
import struct

CC = ['cc', 'ge', 'ne', 'pl', 'nn', 'ec', 'lc', 'gt',
      'cs', 'lt', 'eq', 'mi', 'nr', 'es', 'ls', 'le']

# 5-bit register field of parallel moves.
R5 = {4: 'x0', 5: 'x1', 6: 'y0', 7: 'y1', 8: 'a0', 9: 'b0', 10: 'a2',
      11: 'b2', 12: 'a1', 13: 'b1', 14: 'a', 15: 'b'}
for _i in range(8):
    R5[16 + _i] = 'r%d' % _i
    R5[24 + _i] = 'n%d' % _i

# 6-bit register field (all registers).
R6 = dict(R5)
for _i in range(8):
    R6[32 + _i] = 'm%d' % _i
R6.update({42: 'ep', 48: 'vba', 49: 'sc', 56: 'sz', 57: 'sr', 58: 'omr',
           59: 'sp', 60: 'ssh', 61: 'ssl', 62: 'la', 63: 'lc'})


def r5(n):
    return R5.get(n, '?r%d' % n)


def r6(n):
    return R6.get(n, '?r%d' % n)


def h(v):
    return '$%x' % v


def sext(v, bits):
    return v - (1 << bits) if v & (1 << (bits - 1)) else v


def rel(v):
    return '*%+d' % v


# --- data ALU operation (low byte of a parallel instruction) ---------------

QQQ = [('x0', 'x0'), ('y0', 'y0'), ('x1', 'x0'), ('y1', 'y0'),
       ('x0', 'y1'), ('y0', 'x0'), ('x1', 'y0'), ('y1', 'x1')]


def alu(op):
    d = 'b' if op & 8 else 'a'
    o = 'a' if op & 8 else 'b'          # the other accumulator
    if op & 0x80:
        s1, s2 = QQQ[(op >> 4) & 7]
        name = ['mpy', 'mpyr', 'mac', 'macr'][op & 3]
        sign = '-' if op & 4 else ''
        return '%s %s%s,%s,%s' % (name, sign, s1, s2, d)
    jjj, ooo = (op >> 4) & 7, op & 7
    if jjj == 0:
        if op == 0:
            return ''
        t = [None, 'tfr %s,%s', 'addr %s,%s', 'tst %s', None,
             'cmp %s,%s', 'subr %s,%s', 'cmpm %s,%s'][ooo]
        if t is None:
            return None
        return t % ((d,) if ooo == 3 else (o, d))
    if jjj == 1:
        t = ['add %s,%s', 'rnd %s', 'addl %s,%s', 'clr %s', 'sub %s,%s',
             'max %s,%s' if op & 8 else 'maxm %s,%s', 'subl %s,%s',
             'not %s'][ooo]
        return t % ((d,) if ooo in (1, 3, 7) else (o, d))
    if jjj in (2, 3):
        src = 'x' if jjj == 2 else 'y'
        t = [('add', 1), ('adc', 1), ('asr' if jjj == 2 else 'asl', 0),
             ('lsr' if jjj == 2 else 'lsl', 0), ('sub', 1), ('sbc', 1),
             ('abs' if jjj == 2 else 'neg', 0),
             ('ror' if jjj == 2 else 'rol', 0)][ooo]
        return '%s %s,%s' % (t[0], src, d) if t[1] else '%s %s' % (t[0], d)
    src = ['x0', 'y0', 'x1', 'y1'][jjj - 4]
    name = ['add', 'tfr', 'or', 'eor', 'sub', 'cmp', 'and', 'cmpm'][ooo]
    return '%s %s,%s' % (name, src, d)


# --- effective addresses -----------------------------------------------------

def ea(mmmrrr, ext):
    """Returns (text, uses_extension_word)."""
    m, r = mmmrrr >> 3, mmmrrr & 7
    if m == 6:
        if r == 0:
            return h(ext), True
        if r == 4:
            return '#' + h(ext), True
        return None, False
    return ['(r{0})-n{0}', '(r{0})+n{0}', '(r{0})-', '(r{0})+', '(r{0})',
            '(r{0}+n{0})', None, '-(r{0})'][m].format(r), False


def ea4(mmrrr):
    """The 5-bit form used by U moves and LUA."""
    m, r = mmrrr >> 3, mmrrr & 7
    return ['(r{0})-n{0}', '(r{0})+n{0}', '(r{0})-', '(r{0})+'][m].format(r)


# --- parallel moves ----------------------------------------------------------

def xy_move(w, ext):
    """Parallel move field (bits 23..8). Returns (text, ext_used) or None."""
    top = w >> 8
    if (top & 0xff00) == 0x2000:                 # 0010 0000 xxxx xxxx
        b = top & 0xff
        if b == 0:
            return '', False
        if (b & 0xe0) == 0x40:                   # 010MMRRR: U update
            return ea4(b & 0x1f), False
        if (b & 0xe0) == 0x20:                   # 001uCCCC: IFcc(.U)
            return 'if%s%s' % (CC[b & 15], '.u' if b & 0x10 else ''), False
    if (top & 0xfc00) == 0x2000:                 # 001000ee eeeddddd: R
        return '%s,%s' % (r5((top >> 5) & 0x1f), r5(top & 0x1f)), False
    if (top & 0xe000) == 0x2000:                 # 001ddddd iiiiiiii: I
        return '#%s,%s' % (h(top & 0xff), r5((top >> 8) & 0x1f)), False
    if (top & 0xc000) == 0x4000:                 # 01......
        if (top & 0xf400) == 0x4000:             # 0100L0LL: L move
            lll = ((top >> 9) & 4) | ((top >> 8) & 3)
            reg = ['a10', 'b10', 'x', 'y', 'a', 'b', 'ab', 'ba'][lll]
            return mem_move(top, 'l', reg, ext)
        space = 'y' if top & 0x800 else 'x'
        reg = r5(((top >> 9) & 0x18) | ((top >> 8) & 7))
        return mem_move(top, space, reg, ext)
    if (top & 0xf000) == 0x1000:                 # 0001....: X:R / R:Y
        wr, ymem = (top >> 7) & 1, (top >> 6) & 1
        e, used = ea(top & 0x3f, ext)
        if e is None:
            return None
        if not ymem:                              # 0001 ffdF W0MMMRRR
            xr = ['x0', 'x1', 'a', 'b'][(top >> 10) & 3]
            s2 = 'b' if top & 0x200 else 'a'
            d2 = 'y1' if top & 0x100 else 'y0'
            m = ('x:%s,%s' % (e, xr)) if wr else ('%s,x:%s' % (xr, e))
            return '%s %s,%s' % (m, s2, d2), used
        s1 = 'b' if top & 0x800 else 'a'          # 0001 deff W1MMMRRR
        d1 = 'x1' if top & 0x400 else 'x0'
        yr = ['y0', 'y1', 'a', 'b'][(top >> 8) & 3]
        m = ('y:%s,%s' % (e, yr)) if wr else ('%s,y:%s' % (yr, e))
        return '%s,%s %s' % (s1, d1, m), used
    if top & 0x8000:                              # 1wmmeeff WrrMMRRR: XY
        xw, yw = (top >> 7) & 1, (top >> 14) & 1
        xr = ['x0', 'x1', 'a', 'b'][(top >> 10) & 3]
        yr = ['y0', 'y1', 'a', 'b'][(top >> 8) & 3]
        rn = top & 7
        yrn = ((top >> 5) & 3) + (0 if rn >= 4 else 4)
        mods = ['(r{0})', '(r{0})+n{0}', '(r{0})-', '(r{0})+']
        xe = mods[(top >> 3) & 3].format(rn)
        ye = mods[(top >> 12) & 3].format(yrn)
        xm = ('x:%s,%s' % (xe, xr)) if xw else ('%s,x:%s' % (xr, xe))
        ym = ('y:%s,%s' % (ye, yr)) if yw else ('%s,y:%s' % (yr, ye))
        return '%s %s' % (xm, ym), False
    return None


def mem_move(top, space, reg, ext):
    wr = (top >> 7) & 1
    if top & 0x40:
        e, used = ea(top & 0x3f, ext)
        if e is None:
            return None
        if e.startswith('#'):
            return ('%s,%s' % (e, reg), used) if wr else None
    else:
        e, used = h(top & 0x3f), False            # absolute short
    m = '%s:%s' % (space, e)
    return (('%s,%s' % (m, reg)) if wr else ('%s,%s' % (reg, m))), used


# --- non-parallel instructions (bits 23..20 = 0000) --------------------------

def bitop(names, w, ext, ext2):
    """Bit test/set/jump families. Returns (text, extension words)."""
    b = w & 0x1f
    space = 'y' if w & 0x40 else 'x'
    kind = (w >> 14) & 3                          # 00 aa, 01 ea, 10 pp, 11 reg
    jump = bool(w & 0x80)
    name = names[(1 if jump else 0) * 2 + ((w >> 5) & 1)]
    n = 0
    if kind == 0:
        opnd = '%s:%s' % (space, h((w >> 8) & 0x3f))
    elif kind == 1:
        e, used = ea((w >> 8) & 0x3f, ext)
        if e is None:
            return None
        opnd = '%s:%s' % (space, e)
        n += used
    elif kind == 2:
        opnd = '%s:%s' % (space, h(0xffffc0 + ((w >> 8) & 0x3f)))
    else:
        opnd = r6((w >> 8) & 0x3f)
    text = '%s #%d,%s' % (name, b, opnd)
    if jump:
        tgt = ext2 if n else ext
        text += ',' + h(tgt)
        n += 1
    return text, n


def nonpar(w, ext, ext2, pc):
    hi = w >> 16
    lo = w & 0xffff
    if w == 0x000000:
        return 'nop', 1
    simple = {0x00000c: 'rts', 0x000004: 'rti', 0x00008c: 'enddo',
              0x000086: 'wait', 0x000087: 'stop', 0x000084: 'reset',
              0x000005: 'illegal', 0x000006: 'trap', 0x000200: 'debug',
              0x000203: 'do forever', 0x000202: 'dor forever',
              0x000003: 'pflush', 0x000001: 'pflushun', 0x000002: 'pfree'}
    if w in simple:
        t = simple[w]
        if w in (0x000203, 0x000202):
            return '%s,%s' % (t, h(ext) if w == 0x000203 else
                              h(pc + ext)), 2
        return t, 1
    if hi == 0 and (lo & 0xfff0) == 0x0010:
        return 'trap%s' % CC[lo & 15], 1
    if hi == 0 and (lo & 0xfc) in (0xb8, 0xf8):
        reg = ['mr', 'ccr', 'omr', 'eom'][lo & 3]
        return '%s #%s,%s' % ('andi' if (lo & 0xfc) == 0xb8 else 'ori',
                              h(lo >> 8), reg), 1
    # Long-immediate and short-immediate ALU forms.
    if hi == 0x01:
        if (lo & 0xfff0) == 0x40c0 or (lo & 0xc0f0) == 0x4080:
            names = {0: 'add', 4: 'sub', 5: 'cmp', 6: 'and', 2: 'or',
                     3: 'eor'}
            name = names.get(lo & 7)
            if name:
                d = 'b' if lo & 8 else 'a'
                if (lo & 0xfff0) == 0x40c0:
                    return '%s #%s,%s' % (name, h(ext), d), 2
                return '%s #%s,%s' % (name, h((lo >> 8) & 0x3f), d), 1
        if (lo & 0xffc0) == 0x41c0:
            # 0000 0001 0100 0001 11qq dkoo: MPYI/MPYRI/MACI/MACRI #xxxx
            name = ['mpyi', 'mpyri', 'maci', 'macri'][lo & 3]
            return '%s %s#%s,%s,%s' % (name, '-' if lo & 4 else '',
                                       h(ext), ['x0', 'y0', 'x1', 'y1'][
                                           (lo >> 4) & 3],
                                       'b' if lo & 8 else 'a'), 2
        if (lo & 0xf8f7) == 0xd815:
            return 'norm r%d,%s' % ((lo >> 8) & 7, 'b' if lo & 8 else 'a'), 1
    if hi == 0x0c and (lo & 0xfff0) == 0x1ff0:    # CMPU S,D
        g = ['b' if not (lo & 1) else 'a', '?', '?', '?',
             'x0', 'y0', 'x1', 'y1'][(lo >> 1) & 7]
        return 'cmpu %s,%s' % (g, 'b' if lo & 1 else 'a'), 1
    if hi == 0x0c and (lo & 0xffc0) == 0x1e40:    # ASL/ASR S1,S2,D
        sss = ['?', '?', 'a1', 'b1', 'x0', 'y0', 'x1', 'y1'][(lo >> 1) & 7]
        return '%s %s,%s,%s' % ('asr' if lo & 0x20 else 'asl', sss,
                                'b' if lo & 0x10 else 'a',
                                'b' if lo & 1 else 'a'), 1
    if hi == 0x0c and (lo & 0xfe00) == 0x1c00:    # ASL/ASR #ii,S,D
        name = 'asl' if lo & 0x100 else 'asr'
        ii = (lo >> 1) & 0x3f
        return '%s #%d,%s,%s' % (name, ii, 'b' if lo & 0x80 else 'a',
                                 'b' if lo & 1 else 'a'), 1
    # Jumps and branches.
    if hi in (0x0c, 0x0d) and (lo & 0xf000) == 0:
        return '%s %s' % ('jmp' if hi == 0x0c else 'jsr', h(w & 0xfff)), 1
    if (hi & 0xfe) == 0x0e:
        return '%s%s %s' % ('j' if hi == 0x0e else 'js', CC[lo >> 12],
                            h(w & 0xfff)), 1
    # JMP/JSR/Jcc/JScc ea: 0000 101s 11MM MRRR 1000 0000 / 1010 CCCC
    if hi in (0x0a, 0x0b) and (lo & 0xc000) == 0xc000 and \
            ((lo & 0xff) == 0x80 or (lo & 0xf0) == 0xa0):
        e, used = ea((lo >> 8) & 0x3f, ext)
        if e is None:
            return None
        base = 'jmp' if hi == 0x0a else 'jsr'
        if (lo & 0xf0) == 0xa0:
            base = ('j' if hi == 0x0a else 'js') + CC[lo & 15]
        return '%s %s' % (base, e), 1 + used
    if hi == 0x0d and (lo & 0xfff0) == 0x1040:
        return 'b%s %s' % (CC[lo & 15], h(pc + sext(ext, 24))), 2
    if hi == 0x0d and lo in (0x1080, 0x10c0):
        return '%s %s' % ('bsr' if lo == 0x1080 else 'bra',
                          h(pc + sext(ext, 24))), 2
    if hi == 0x0d and (lo & 0xf8f0) == 0x1840:
        return 'b%s r%d' % (CC[lo & 15], (lo >> 8) & 7), 1
    if hi == 0x0d and (lo & 0xf8ff) in (0x1880, 0x18c0):
        return '%s r%d' % ('bsr' if (lo & 0xff) == 0x80 else 'bra',
                           (lo >> 8) & 7), 1
    if hi == 0x05 and (lo & 0x0c20) in (0x0400, 0x0800, 0x0c00):
        d = sext(((lo >> 1) & 0x1e0) | (lo & 0x1f), 9)
        kind = (lo >> 10) & 3
        if kind == 1:
            return 'b%s %s' % (CC[lo >> 12], h(pc + d)), 1
        if (lo >> 12) == 0:
            return '%s %s' % ('bsr' if kind == 2 else 'bra', h(pc + d)), 1
    # MOVE X/Y:(Rn+xxxx), long displacement.
    if hi in (0x0a, 0x0b) and (lo & 0xf880) == 0x7080:
        sp = 'x' if hi == 0x0a else 'y'
        m = '%s:(r%d%+d)' % (sp, (lo >> 8) & 7, sext(ext, 24))
        reg = r6(lo & 0x3f)
        return ('move %s,%s' % (m, reg) if lo & 0x40 else
                'move %s,%s' % (reg, m)), 2
    # Bit manipulation and bit jumps.
    if hi == 0x0a:
        r = bitop(['bclr', 'bset', 'jclr', 'jset'], lo, ext, ext2)
        if r:
            return r[0], 1 + r[1]
    if hi == 0x0b:
        if (lo & 0xc000) == 0xc000 and not (lo & 0x80):
            names = ['bchg', 'btst']
            return '%s #%d,%s' % (names[(lo >> 5) & 1], lo & 0x1f,
                                  r6((lo >> 8) & 0x3f)), 1
        r = bitop(['bchg', 'btst', 'jsclr', 'jsset'], lo, ext, ext2)
        if r:
            return r[0], 1 + r[1]
    # BRCLR/BRSET: pp and ea forms, relative target in the extension.
    if hi == 0x0c and (lo & 0xc000) == 0xc000 and (lo & 0xc0) == 0x80:
        # 0000 1100 11DD DDDD 100b bbbb / 101b bbbb: BRCLR/BRSET #n,S
        return '%s #%d,%s,%s' % ('brset' if lo & 0x20 else 'brclr',
                                 lo & 0x1f, r6((lo >> 8) & 0x3f),
                                 h(pc + sext(ext, 24))), 2
    if hi == 0x0c and (lo & 0x8000) and not (lo & 0x80):
        b = lo & 0x1f
        name = 'brset' if lo & 0x20 else 'brclr'
        space = 'y' if lo & 0x40 else 'x'
        if lo & 0x4000:
            opnd = '%s:%s' % (space, h(0xffffc0 + ((lo >> 8) & 0x3f)))
            return '%s #%d,%s,%s' % (name, b, opnd,
                                     h(pc + sext(ext, 24))), 2
        e, used = ea((lo >> 8) & 0x3f, ext)
        if e and not used:
            return '%s #%d,%s:%s,%s' % (name, b, space, e,
                                        h(pc + sext(ext, 24))), 2
    # Loops. DO's operand is the loop's last address (LA); DOR's is
    # relative to the DOR itself, printed here as the absolute address.
    if hi == 0x06:
        b = lo & 0xff
        kind = {0x00: 'do', 0x10: 'dor', 0x20: 'rep'}
        if (b & 0xf0) in (0x80, 0x90, 0xa0):      # #xxx forms
            cnt = ((b & 15) << 8) | (lo >> 8)
            name = {0x80: 'do', 0x90: 'dor', 0xa0: 'rep'}[b & 0xf0]
            if name == 'rep':
                return 'rep #%s' % h(cnt), 1
            la = h(ext) if name == 'do' else h(pc + sext(ext, 24))
            return '%s #%s,%s' % (name, h(cnt), la), 2
        name = kind.get(b & 0x30 if not (b & 0x80) else -1)
        if name and (b & 0x8f) == 0:
            space = 'y' if b & 0x40 else 'x'
            m = (lo >> 14) & 3
            if m == 3:
                opnd = r6((lo >> 8) & 0x3f)
            elif m == 1:
                e, used = ea((lo >> 8) & 0x3f, ext)
                if e is None or used:
                    return None
                opnd = '%s:%s' % (space, e)
            elif m == 0:
                opnd = '%s:%s' % (space, h((lo >> 8) & 0x3f))
            else:
                return None
            if name == 'rep':
                return 'rep %s' % opnd, 1
            la = h(ext) if name == 'do' else h(pc + sext(ext, 24))
            return '%s %s,%s' % (name, opnd, la), 2
    # MOVEC.
    if hi == 0x05 and (lo & 0x00e0) in (0x0020, 0x00a0):
        ctl = r6(0x20 | (lo & 0x1f))
        if (lo & 0xe0) == 0xa0:
            # 0000 0101 iiii iiii 101d dddd: MOVEC #xx,D1
            return 'movec #%s,%s' % (h(lo >> 8), ctl), 1
        wr = lo & 0x8000
        if lo & 0x4000:
            e, used = ea((lo >> 8) & 0x3f, ext)
            if e is None:
                return None
            sp = 'y' if lo & 0x40 else 'x'
            m = e if e.startswith('#') else '%s:%s' % (sp, e)
            return ('movec %s,%s' % (m, ctl) if wr else
                    'movec %s,%s' % (ctl, m)), 1 + used
        sp = 'y' if lo & 0x40 else 'x'
        m = '%s:%s' % (sp, h((lo >> 8) & 0x3f))
        return ('movec %s,%s' % (m, ctl) if wr else
                'movec %s,%s' % (ctl, m)), 1
    if hi == 0x04 and (lo & 0x40e0) == 0x40a0:    # MOVEC S1,D2
        reg, ctl = r6((lo >> 8) & 0x3f), r6(0x20 | (lo & 0x1f))
        return ('movec %s,%s' % (reg, ctl) if lo & 0x8000 else
                'movec %s,%s' % (ctl, reg)), 1
    if hi == 0x04 and (lo & 0xe0e0) == 0x4000:    # LUA ea,D
        return 'lua %s,%s' % (ea4((lo >> 8) & 0x1f), r5(lo & 0x1f)), 1
    if hi == 0x04 and (lo & 0xc000) == 0:         # LUA (Rn+aa),D
        a = sext(((lo >> 7) & 0x70) | ((lo >> 4) & 0xf), 7)
        return 'lua (r%d%+d),%s' % ((lo >> 8) & 7, a,
                                    r5(0x10 | (lo & 0xf))), 1
    # MOVE X/Y:(Rn+xxx), short displacement.
    if (hi & 0xfe) == 0x02 and (lo & 0x80):
        a = sext(((hi & 1) << 6) | ((lo >> 10) & 0x3e) | ((lo >> 6) & 1), 7)
        rn = (lo >> 8) & 7
        sp = 'y' if lo & 0x20 else 'x'
        reg = r5(lo & 0xf)
        m = '%s:(r%d%+d)' % (sp, rn, a)
        return ('move %s,%s' % (m, reg) if lo & 0x10 else
                'move %s,%s' % (reg, m)), 1
    if (hi & 0xfe) == 0x02 and not (lo & 0x80):   # Tcc
        cc = CC[(lo >> 12) & 15]
        src = {0: 'b' if lo & 8 else 'a', 4: 'x0', 5: 'y0', 6: 'x1',
               7: 'y1'}.get((lo >> 4) & 7, '?')
        d = 'b' if lo & 8 else 'a'
        if ((lo >> 4) & 7) == 0:
            src = 'a' if lo & 8 else 'b'
        t = 't%s %s,%s' % (cc, src, d)
        if hi == 3:
            t += ' r%d,r%d' % ((lo >> 8) & 7, lo & 7)
        return t, 1
    # MOVEP.
    if (hi & 0xfe) == 0x08 and (lo & 0x4000):
        pp = h(0xffffc0 + (lo & 0x3f))
        psp = 'y' if hi & 1 else 'x'
        wr = lo & 0x8000
        if (lo & 0xc0) in (0x80, 0xc0):
            e, used = ea((lo >> 8) & 0x3f, ext)
            if e is None:
                return None
            sp = 'y' if lo & 0x40 else 'x'
            m = e if e.startswith('#') else '%s:%s' % (sp, e)
        elif (lo & 0xc0) == 0x40:
            e, used = ea((lo >> 8) & 0x3f, ext)
            if e is None:
                return None
            m = 'p:' + e
        else:
            m, used = r6((lo >> 8) & 0x3f), False
        p = '%s:%s' % (psp, pp)
        return ('movep %s,%s' % (m, p) if wr else
                'movep %s,%s' % (p, m)), 1 + used
    if (hi & 0xfe) == 0x08 and not (lo & 0x4000):  # class II X:R / R:Y
        e, used = ea((lo >> 8) & 0x3f, ext)
        acc = 'b' if hi & 1 else 'a'
        if e is None:
            return None
        a = alu(lo & 0xff) or ''
        if lo & 0x8000:
            return ('%s y0,%s %s,y:%s' % (a, acc, acc, e)).strip(), 1 + used
        return ('%s %s,x:%s x0,%s' % (a, acc, e, acc)).strip(), 1 + used
    if hi == 0x07:                                 # MOVE(M) P / MOVEP qq
        wr = lo & 0x8000
        if (lo & 0x4080) == 0x4000:               # W1MMMRRR 0Sqqqqqq
            e, used = ea((lo >> 8) & 0x3f, ext)
            if e is None:
                return None
            sp = 'y' if lo & 0x40 else 'x'
            m = e if e.startswith('#') else '%s:%s' % (sp, e)
            q = 'x:%s' % h(0xffff80 + (lo & 0x3f))
            return ('movep %s,%s' % (m, q) if wr else
                    'movep %s,%s' % (q, m)), 1 + used
        if (lo & 0xc0) == 0x80 or ((lo & 0x4000) == 0 and
                                   (lo & 0xc0) == 0):
            if lo & 0x4000:
                e, used = ea((lo >> 8) & 0x3f, ext)
                if e is None:
                    return None
            else:
                e, used = h((lo >> 8) & 0x3f), False
            reg = r6(lo & 0x3f)
            return ('movem p:%s,%s' % (e, reg) if wr else
                    'movem %s,p:%s' % (reg, e)), 1 + used
    return None


def dis(words, i, pc=None):
    """Disassemble words[i]; pc defaults to i. Returns (text, size)."""
    if pc is None:
        pc = i
    w = words[i]
    ext = words[i + 1] if i + 1 < len(words) else 0
    ext2 = words[i + 2] if i + 2 < len(words) else 0
    try:
        if w & 0xf00000:
            mv = xy_move(w, ext)
            op = alu(w & 0xff)
            if mv is not None and op is not None:
                text = (op + ' ' + mv[0]).strip() if op else \
                    ('move ' + mv[0] if mv[0] else 'nop')
                return text, 1 + mv[1]
        else:
            r = nonpar(w, ext, ext2, pc)
            if r is not None:
                return r
    except (IndexError, KeyError):
        pass
    return 'dc %s' % h(w), 1


def disassemble(words, base=0, start=0, count=None, labels=None):
    out = []
    i = start
    end = len(words) if count is None else min(len(words), start + count)
    while i < end:
        text, n = dis(words, i, base + i)
        raw = ' '.join('%06x' % (x & 0xffffff) for x in words[i:i + n])
        lab = (labels or {}).get(base + i)
        if lab:
            out.append('%s:' % lab)
        out.append('%05x: %-14s %s' % (base + i, raw, text))
        i += n
    return out


def main():
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    p.add_argument('file')
    p.add_argument('--base', type=lambda s: int(s, 0), default=0,
                   help='address of the first word')
    p.add_argument('--offset', type=lambda s: int(s, 0), default=0,
                   help='byte offset of the first word in the file')
    p.add_argument('--start', type=lambda s: int(s, 0), default=0)
    p.add_argument('--count', type=lambda s: int(s, 0), default=None)
    a = p.parse_args()
    data = open(a.file, 'rb').read()[a.offset:]
    words = list(struct.unpack('<%dI' % (len(data) // 4),
                               data[:len(data) // 4 * 4]))
    for line in disassemble(words, a.base, a.start, a.count):
        print(line)


if __name__ == '__main__':
    main()
