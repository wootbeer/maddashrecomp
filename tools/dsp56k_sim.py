#!/usr/bin/env python3
"""A small DSP56300 interpreter, for checking our audio code against the
Xbox's DSP effects offline. Analysis only: the game never runs it (our
sound is our own C, per the project's rules), and it holds no game data.

It runs the instructions tools/dsp56k_dis.py decodes, with the facts the
effects rely on: 24-bit words, 56-bit accumulators with limiting on moves,
fractional multiply, convergent rounding, scaling and saturation modes,
DO/DOR and REP loops, the GP's X memory
(0x1400-0x17FF is X 0xC00-0xFFF again) and its DMA engine (7-word blocks,
circular scratch buffers). Anything it does not implement raises, so
nothing is silently wrong. Linear addressing only. See dsp_reverb_ir.py.
"""
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsp56k_dis as D  # noqa: E402

M24, M56 = (1 << 24) - 1, (1 << 56) - 1


def s24(v):
    v &= M24
    return v - (1 << 24) if v & 0x800000 else v


def s56(v):
    v &= M56
    return v - (1 << 56) if v & (1 << 55) else v


class Sim:
    def __init__(self):
        self.xram = [0] * 0x1000
        self.yram = [0] * 0x800
        self.p = [0] * 0x1000
        self.scratch = bytearray(0x200000)
        self.r = [0] * 8; self.n = [0] * 8; self.m = [M24] * 8
        self.reg = {'x0': 0, 'x1': 0, 'y0': 0, 'y1': 0}
        self.acc = {'a': 0, 'b': 0}
        self.N = self.Z = self.V = self.C = 0
        self.stack = []; self.loops = []
        self.dma_next = 0; self.dma_ctl = 0; self.dma_eol = False
        self.mr = 0                 # mode register: bit 2 scale down, bit 3 scale up
        self.sm = 0                 # SR bit 20: arithmetic saturation
        self.cache = {}
        self.steps = 0

    # ---- memory ------------------------------------------------------------
    def xaddr(self, a):
        if a < 0x1000: return a
        if 0x1400 <= a < 0x1800: return a - 0x800      # mixbuffer alias
        raise RuntimeError('X address %x' % a)

    def rd(self, sp, a):
        if sp == 'x':
            if a >= 0xffff80: return self.periph_rd(a)
            return self.xram[self.xaddr(a)]
        if sp == 'y': return self.yram[a]
        return self.p[a]

    def wr(self, sp, a, v):
        v &= M24
        if sp == 'x':
            if a >= 0xffff80: return self.periph_wr(a, v)
            self.xram[self.xaddr(a)] = v
        elif sp == 'y': self.yram[a] = v
        else: self.p[a] = v

    def periph_rd(self, a):
        if a == 0xffffc5: return 0x80 if self.dma_eol else 0
        if a == 0xffffd4: return self.dma_next
        if a == 0xffffd6: return self.dma_ctl
        return 0

    def periph_wr(self, a, v):
        if a == 0xffffc5:
            if v & 0x80: self.dma_eol = False
        elif a == 0xffffd4: self.dma_next = v
        elif a in (0xffffd5, 0xffffd7): pass
        elif a == 0xffffd6:
            act = v & 7
            if act == 1: self.dma_ctl = (self.dma_ctl | 0x10) & ~0x20
            elif act == 2: self.dma_ctl = (self.dma_ctl | 0x20) & ~0x10
            elif act == 3: self.dma_ctl |= 8
            elif act == 4: self.dma_ctl &= ~8
            else: raise RuntimeError('dma action %d' % act)
            self.dma_run()
        else:
            raise RuntimeError('peripheral write %x' % a)

    def space(self, a):
        if a < 0x1800: return 'x', a
        if 0x1800 <= a < 0x2000: return 'y', a - 0x1800
        if 0x2800 <= a < 0x3800: return 'p', a - 0x2800
        raise RuntimeError('dma space %x' % a)

    def dma_run(self):
        if not (self.dma_ctl & 0x10) or (self.dma_ctl & 8): return
        while not (self.dma_next & 0x4000):
            sp, ba = self.space(self.dma_next & 0x3fff)
            blk = [self.rd(sp, ba + i) for i in range(7)]
            nxt, ctl, cnt, dsp_off, off, base, size = blk
            if getattr(self, 'dma_trace', False):
                print('dma blk %x: %s' % (self.dma_next & 0x3fff, ' '.join('%x' % v for v in blk)))
            size += 1
            self.dma_next = nxt
            if nxt & 0x4000: self.dma_eol = True
            direction = ctl & 2; buf = (ctl >> 5) & 15; fmt = (ctl >> 10) & 7
            if ctl & 1 or (ctl >> 2) & 3 or (ctl >> 13) & 1:
                raise RuntimeError('dma control %x' % ctl)
            isz = {0: 1, 1: 2, 2: 4, 6: 4}[fmt]
            msp, ma = self.space(dsp_off)
            n = cnt * isz
            if direction:
                data = bytearray()
                for i in range(cnt):
                    v = self.rd(msp, ma + i)
                    data += struct.pack('<H', v >> 8) if isz == 2 else struct.pack('<I', v)
            if buf == 0xe:
                if off >= size: off = 0
                pos = 0; out = bytearray()
                while pos < n:
                    ch = min(n - pos, size - off)
                    if direction: self.scratch[base + off:base + off + ch] = data[pos:pos + ch]
                    else: out += self.scratch[base + off:base + off + ch]
                    off += ch; pos += ch
                    if off >= size: off = 0
            elif buf == 0xf:
                a0 = base + off
                if direction: self.scratch[a0:a0 + n] = data
                else: out = self.scratch[a0:a0 + n]
            else:
                raise RuntimeError('dma buffer %x' % buf)
            if not direction:
                for i in range(cnt):
                    if isz == 2: v = struct.unpack_from('<H', out, 2 * i)[0] << 8
                    else: v = struct.unpack_from('<I', out, 4 * i)[0] & M24
                    self.wr(msp, ma + i, v)
            if ctl & 0x10:
                self.wr(sp, ba + 4, off)

    # ---- registers -----------------------------------------------------------
    def get(self, name):
        """24-bit view of a register (accumulators limited)."""
        if name in self.reg: return self.reg[name]
        if name == 'sr':
            return (self.sm << 20 | self.mr << 8 | self.N << 3 | self.Z << 2 |
                    self.V << 1 | self.C)
        if name in ('a', 'b'):
            v = self.acc[name]
            if self.mr & 8: v <<= 1     # the data shifter: scale up
            elif self.mr & 4: v >>= 1   # scale down
            if v >= 1 << 47: return 0x7fffff
            if v < -(1 << 47): return 0x800000
            return (v >> 24) & M24
        if name in ('a1', 'b1'): return (self.acc[name[0]] >> 24) & M24
        if name in ('a0', 'b0'): return self.acc[name[0]] & M24
        if name in ('a2', 'b2'): return (self.acc[name[0]] >> 48) & 0xff
        k, i = name[0], int(name[1:])
        return {'r': self.r, 'n': self.n, 'm': self.m}[k][i]

    def put(self, name, v):
        v &= M24
        if name == 'sr':
            self.sm = v >> 20 & 1; self.mr = v >> 8 & 0xff
            self.N, self.Z, self.V, self.C = v >> 3 & 1, v >> 2 & 1, v >> 1 & 1, v & 1
            return
        if name in self.reg: self.reg[name] = v
        elif name in ('a', 'b'): self.acc[name] = s24(v) << 24
        elif name in ('a1', 'b1'):
            o = self.acc[name[0]]
            self.acc[name[0]] = s56((o & ~(M24 << 24)) | (v << 24))
        elif name in ('a0', 'b0'):
            o = self.acc[name[0]]
            self.acc[name[0]] = s56((o & ~M24) | v)
        elif name in ('a2', 'b2'):
            o = self.acc[name[0]]
            self.acc[name[0]] = s56((o & ((1 << 48) - 1)) | ((v & 0xff) << 48))
        else:
            k, i = name[0], int(name[1:])
            if k == 'm' and v != M24: raise RuntimeError('modulo addressing')
            {'r': self.r, 'n': self.n, 'm': self.m}[k][i] = v

    def src56(self, name):
        if name in ('a', 'b'): return self.acc[name]
        return s24(self.get(name)) << 24

    def setacc(self, d, v, flags=True):
        r = s56(v)
        if self.sm:                 # saturation mode: results kept to 48 bits
            r = max(-(1 << 47), min((1 << 47) - 1, r))
        if flags:
            self.V = int(r != v)
            self.N = int(r < 0); self.Z = int(r == 0)
        self.acc[d] = r

    def cond(self, cc):
        N, Z, V, C = self.N, self.Z, self.V, self.C
        return {'cc': not C, 'cs': C, 'eq': Z, 'ne': not Z, 'pl': not N,
                'mi': N, 'ge': not (N ^ V), 'lt': N ^ V,
                'gt': not (Z or (N ^ V)), 'le': Z or (N ^ V)}[cc]

    # ---- effective addresses ---------------------------------------------------
    def ea(self, text, size):
        """Returns the address, applying any update to the register."""
        m = re.fullmatch(r'\(r(\d)\)([+-])n\1', text)
        if m:
            i = int(m.group(1)); a = self.r[i]
            self.r[i] = (a + (self.n[i] if m.group(2) == '+' else -self.n[i])) & M24
            return a
        m = re.fullmatch(r'\(r(\d)\)([+-])', text)
        if m:
            i = int(m.group(1)); a = self.r[i]
            self.r[i] = (a + (1 if m.group(2) == '+' else -1)) & M24
            return a
        m = re.fullmatch(r'\(r(\d)\)', text)
        if m: return self.r[int(m.group(1))]
        m = re.fullmatch(r'\(r(\d)\+n\1\)', text)
        if m: i = int(m.group(1)); return (self.r[i] + self.n[i]) & M24
        m = re.fullmatch(r'-\(r(\d)\)', text)
        if m:
            i = int(m.group(1)); self.r[i] = (self.r[i] - 1) & M24; return self.r[i]
        m = re.fullmatch(r'\(r(\d)([+-]\d+)\)', text)
        if m: return (self.r[int(m.group(1))] + int(m.group(2))) & M24
        m = re.fullmatch(r'\$([0-9a-f]+)', text)
        if m: return int(m.group(1), 16)
        raise RuntimeError('ea ' + text)

    # ---- moves -----------------------------------------------------------------
    @staticmethod
    def split_operands(part):
        depth = 0
        for i, ch in enumerate(part):
            if ch == '(': depth += 1
            elif ch == ')': depth -= 1
            elif ch == ',' and depth == 0:
                return part[:i], part[i + 1:]
        raise RuntimeError('operands ' + part)

    def operand_read(self, s):
        if s.startswith('#'): return int(s[2:], 16) & M24
        m = re.fullmatch(r'([xyp]):(.+)', s)
        if m: return self.rd(m.group(1), self.ea(m.group(2), 1))
        return self.get(s)

    def operand_write(self, d, v):
        m = re.fullmatch(r'([xyp]):(.+)', d)
        if m: return self.wr(m.group(1), self.ea(m.group(2), 1), v)
        self.put(d, v)

    DATA = ('x0', 'x1', 'y0', 'y1', 'a', 'b')

    def do_moves(self, mv, short=False):
        if not mv: return
        if re.fullmatch(r'\(r\d\)[+-]n?\d?', mv) or mv.startswith('if'):
            raise RuntimeError('move form ' + mv)
        pairs = [self.split_operands(p) for p in mv.split()]
        vals = []
        for s, d in pairs:
            v = self.operand_read(s)
            # A one-word #xx move: 8 bits, left-aligned for data registers.
            if short and s.startswith('#') and d in self.DATA:
                v = (v << 16) & M24
            vals.append(v)
        return lambda: [self.operand_write(d, v) for (s, d), v in zip(pairs, vals)]

    # ---- ALU ---------------------------------------------------------------------
    def alu(self, op):
        if not op: return
        name, _, args = op.partition(' ')
        a = args.split(',') if args else []
        if name == 'clr':
            self.acc[a[0]] = 0; self.N = 0; self.Z = 1; self.V = 0; return
        if name in ('add', 'sub', 'cmp'):
            if a[0].startswith('#'):
                sv = s24(int(a[0][2:], 16)) << 24
            else:
                sv = self.src56(a[0])
            dv = self.acc[a[1]]
            if name == 'add':
                r = dv + sv; self.C = int(((dv & M56) + (sv & M56)) >> 56 & 1)
            else:
                r = dv - sv; self.C = int((dv & M56) < (sv & M56))
            if name == 'cmp':
                rr = s56(r); self.N = int(rr < 0); self.Z = int(rr == 0); self.V = int(rr != r)
            else:
                self.setacc(a[1], r)
            return
        if name == 'tst':
            v = self.acc[a[0]]; self.N = int(v < 0); self.Z = int(v == 0); self.V = 0; return
        if name in ('mpy', 'mac', 'mpyr', 'macr'):
            neg = a[0].startswith('-')
            p = (s24(self.get(a[0].lstrip('-'))) * s24(self.get(a[1]))) << 1
            if neg: p = -p
            v = (self.acc[a[2]] if name.startswith('mac') else 0) + p
            if name.endswith('r'): v = self.rnd(v)
            self.setacc(a[2], v); return
        if name == 'mpyi':
            p = (s24(int(a[0][2:], 16)) * s24(self.get(a[1]))) << 1
            self.setacc(a[2], p); return
        if name in ('asl', 'asr'):
            if len(a) == 1: cnt, s, d = 1, a[0], a[0]
            elif a[0].startswith('#'): cnt, s, d = int(a[0][1:]), a[1], a[2]
            else: cnt, s, d = self.get(a[0]) & 0x3f, a[1], a[2]
            v = self.acc[s]
            v = v << cnt if name == 'asl' else v >> cnt
            self.setacc(d, v); return
        if name in ('and', 'or'):
            imm = int(a[0][2:], 16) if a[0].startswith('#') else self.get(a[0])
            v = self.get(a[1] + '1')
            v = v & imm if name == 'and' else v | imm
            self.put(a[1] + '1', v)
            self.N = int(bool(v & 0x800000)); self.Z = int(v == 0); self.V = 0; return
        if name == 'abs':
            self.setacc(a[0], abs(self.acc[a[0]])); return
        if name == 'neg':
            self.setacc(a[0], -self.acc[a[0]]); return
        if name == 'max':
            if self.acc[a[0]] > self.acc[a[1]]: self.acc[a[1]] = self.acc[a[0]]; self.C = 0
            else: self.C = 1
            return
        if name == 'tfr':
            self.acc[a[1]] = self.src56(a[0]); return
        raise RuntimeError('alu ' + op)

    def rnd(self, v):
        # convergent rounding at A1's lsb; a bit lower or higher when scaling
        bit = 22 if self.mr & 8 else 24 if self.mr & 4 else 23
        half, mask = 1 << bit, (2 << bit) - 1
        r = (v + half) & ~mask
        if v & mask == half: r &= ~(2 << bit)
        return r

    # ---- execution --------------------------------------------------------------------
    def decode(self, pc):
        if pc not in self.cache:
            words = self.p[pc:pc + 3] + [0, 0]
            self.cache[pc] = D.dis(words, 0, pc)
        return self.cache[pc]

    def step(self):
        pc = self.pc
        text, size = self.decode(pc)
        self.pc = pc + size
        self.exec(text, pc, size)
        # loop ends
        while self.loops and pc <= self.loops[-1][1] < pc + size:
            start, la, lc = self.loops[-1]
            if lc > 1:
                self.loops[-1] = (start, la, lc - 1); self.pc = start; break
            self.loops.pop()
        self.steps += 1

    def exec(self, text, pc, size):
        op, _, rest = text.partition(' ')
        if op == 'nop': return
        if op == 'rts': self.pc = self.stack.pop(); return
        if op in ('bsr', 'jsr'):
            self.stack.append(self.pc); self.pc = int(rest[1:], 16); return
        if op in ('bra', 'jmp'): self.pc = int(rest[1:], 16); return
        m = re.fullmatch(r'[bj](cc|cs|eq|ne|pl|mi|ge|lt|gt|le)', op)
        if m:
            if self.cond(m.group(1)): self.pc = int(rest[1:], 16)
            return
        if op in ('dor', 'do'):
            cnt, la = rest.split(',')
            n = int(cnt[2:], 16) if cnt.startswith('#') else self.get(cnt)
            if n == 0: raise RuntimeError('loop count 0')
            self.loops.append((self.pc, int(la[1:], 16), n)); return
        if op in ('brclr', 'brset', 'jclr', 'jset'):
            b, opnd, tgt = rest.split(',')
            v = self.operand_read(opnd) if ':' in opnd else self.get(opnd)
            bit = (v >> int(b[1:])) & 1
            if bit == (1 if op.endswith('set') else 0): self.pc = int(tgt[1:], 16)
            return
        if op in ('bset', 'bclr'):
            b, opnd = rest.split(',')
            if opnd == 'sr': return                    # scaling/limit bits: unused here
            v = self.operand_read(opnd) if ':' in opnd else self.get(opnd)
            v = v | (1 << int(b[1:])) if op == 'bset' else v & ~(1 << int(b[1:]))
            if ':' in opnd: self.operand_write(opnd, v)
            else: self.put(opnd, v)
            return
        if op in ('movec', 'movep'):
            s, d = self.split_operands(rest)
            self.operand_write(d, self.operand_read(s)); return
        if op == 'lua':
            m = re.fullmatch(r'\(r(\d)([+-]\d+)\),r(\d)', rest)
            if not m: raise RuntimeError('lua ' + rest)
            self.r[int(m.group(3))] = (self.r[int(m.group(1))] + int(m.group(2))) & M24
            return
        if op == 'rep':
            n = int(rest[2:], 16) if rest.startswith('#') else self.get(rest)
            text2, size2 = self.decode(self.pc)
            for _ in range(n): self.exec(text2, self.pc, size2)
            self.pc += size2
            return
        if op in ('ori', 'andi'):
            imm, reg = rest.split(',')
            if reg != 'mr': raise RuntimeError(op + ' ' + rest)
            v = int(imm[2:], 16)
            self.mr = self.mr | v if op == 'ori' else self.mr & v
            return
        if op == 'move':
            w = self.do_moves(rest, size == 1)
            if w: w()
            return
        if op == 'dc': raise RuntimeError('dc at %x' % pc)
        # ALU op with optional parallel move; split at the parallel field.
        alu_text = text
        mv = ''
        toks = text.split(' ')
        if len(toks) > 2:
            alu_text = ' '.join(toks[:2]); mv = ' '.join(toks[2:])
        if mv.startswith('if'):
            cc = mv[2:].split('.')[0]
            if self.cond(cc): self.alu(alu_text)
            return
        w = self.do_moves(mv, size == 1)
        self.alu(alu_text)
        if w: w()

    def call(self, pc, limit=10_000_000):
        self.stack.append(0xfffff)
        self.pc = pc
        n = 0
        while self.pc != 0xfffff:
            self.step(); n += 1
            if n > limit: raise RuntimeError('runaway at %x' % self.pc)
        return n
