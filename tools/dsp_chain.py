#!/usr/bin/env python3
"""Where the Xbox's DSP effects image sends each mixbin: the whole chain of
the image's effects (all of them run every 32-sample frame, one falling
into the next), run in the interpreter with an impulse on one mixbin at a
time, as the GP framework runs it. Analysis only, for checking
src/audio/mixer.c; nothing here runs in the game.

    python tools/dsp_chain.py default.xbe dsstdfx.bin [--bins 0-23] [--frames 6]

Prints, for each input mixbin, the gain it reaches each speaker bin with
(FL FR C LFE BL BR) and any tail (a filter). The effects run with the
image's own settings: DirectSound writes only the I3DL2 reverb's (effect
0), and only after SetI3DL2Listener, so the reverb is silent here until a
listener is set; see dsp_reverb_ir.py for it.
"""
import argparse
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsp_image  # noqa: E402
from dsp56k_sim import Sim, s24  # noqa: E402

SPEAKERS = ['FL', 'FR', 'C', 'LFE', 'BL', 'BR']
ENTRY = 0x171                       # where the GP framework calls the image
BIN = lambda n: 0xC00 + 0x20 * n    # mixbin n as the effects address it


def chain(xbe, image):
    d, _ = dsp_image.load(xbe, image)
    cw = struct.unpack_from('<I', d, 0x804)[0]
    sw = struct.unpack_from('<I', d, 0x80C)[0]
    code = struct.unpack_from('<%dI' % cw, d, 0x818)
    state = struct.unpack_from('<%dI' % sw, d, 0x818 + 4 * cw)

    def fresh():
        s = Sim()
        s.p[0], s.p[1] = 0x0bf080, ENTRY        # jsr ENTRY, then stop at P 2
        s.p[ENTRY:ENTRY + cw] = list(code)
        for i, w in enumerate(state):
            s.xram[0x80 + i] = w
        return s
    return fresh


def frame(s, inputs):
    for b in range(32):
        for i in range(32):
            s.xram[BIN(b) + i] = inputs.get(b, [0] * 32)[i] & 0xffffff
    s.pc, s.stack = 0, []
    while s.pc != 2:
        s.step()
    return [[s24(s.xram[BIN(b) + i]) / 8388608.0 for i in range(32)] for b in range(6)]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('xbe')
    ap.add_argument('image')
    ap.add_argument('--bins', default='0-23', help='input mixbins, e.g. 0-9 or 6')
    ap.add_argument('--frames', type=int, default=6, help='frames recorded after the impulse')
    a = ap.parse_args()
    fresh = chain(open(a.xbe, 'rb').read(), open(a.image, 'rb').read())
    lo, _, hi = a.bins.partition('-')
    for src in range(int(lo), int(hi or lo) + 1):
        s = fresh()
        frame(s, {})                            # the effects' own set-up
        resp = [[] for _ in SPEAKERS]
        for f in range(a.frames):
            x = [0] * 32
            if f == 0:
                x[0] = 0x400000                 # 0.5
            for b, o in enumerate(frame(s, {src: x})):
                resp[b] += o
        parts = []
        for b, r in enumerate(resp):
            tail = [v for v in r[1:] if abs(v) > 1e-7]
            if abs(r[0]) > 1e-7 or tail:
                parts.append('%s %.4f%s' % (SPEAKERS[b], r[0] / 0.5,
                             ' +tail %d samples, peak %.1e' % (len(tail), max(abs(v) for v in tail) / 0.5)
                             if tail else ''))
        print('bin %2d -> %s' % (src, ', '.join(parts) or 'nothing on the speakers'))


if __name__ == '__main__':
    main()
