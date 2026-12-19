#!/usr/bin/env python3
"""The Xbox's I3DL2 reverb, measured offline: its impulse response as
the game's own code produces it. Analysis only, for checking
src/audio/reverb.c; nothing here runs in the game.

    python tools/dsp_reverb_ir.py default.xbe dsstdfx.bin [--preset play]
        [--seconds 4] [--once] [--out build/reverb_ir.wav]

1. Loads effect 0 of the DSP image (tools/dsp_image.py) into the
   interpreter (tools/dsp56k_sim.py) at X 0x80, as the GP framework does,
   and runs one frame: the effect's own set-up.
2. Reads the reverb's state back as DirectSound does and runs DirectSound's
   own I3DL2 conversion on it (x86 code from the XBE, under the Unicorn
   emulator: pip install unicorn), then writes words 70-135 back and sets
   the new-settings flag. --once skips GunValkyrie's library's first,
   extra length conversion (0x00196E2A), to show the reverb as meant.
3. Runs 32-sample frames with an impulse of 0.5 on mixbin 10 (the I3DL2
   send) and records the four outputs, mixbins 6-9 (FL FR BL BR).

The x86 addresses are GunValkyrie's (XDK 4134), Orta's (XDK 4928) and
Mad Dash Racing's (XDK 3936), chosen by the XBE's title ID; the tool
refuses another XBE. --once matters only for GunValkyrie's, which
converts the lengths twice. 3936's conversion is one stdcall function
taking the listener and the state (0x002882F5, from the commit
0x00284D94), not a thiscall on an object holding both. Output goes where --out says (keep it under build/, never
commit it): a 4-channel 32-bit float WAV at 48 kHz.
"""
import argparse
import math
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import dsp_image  # noqa: E402
from dsp56k_sim import Sim, s24  # noqa: E402

# Each title's DirectSound: the delay lengths' conversion (bytes ->
# samples), the I3DL2 conversion (which calls the first itself), whether
# the commit converts the lengths once more before it, and how the
# conversion is called ('this': ecx an object, the listener's pointer then
# the state words; 'args': stdcall (listener, state)).
TITLES = {
    0x5345000B: ('GunValkyrie', 0x00196E2A, 0x001972EB, True, 'this'),  # 0x00192D94: always
    0x53450007: ('Orta', 0x002CAB36, 0x002CB022, False, 'this'),        # 0x002C6078: only if
                                                                        # [0x002DF7E4], never set
    0x45530001: ('Mad Dash Racing', None, 0x002882F5, False, 'args'),   # 0x00284D94: once
}
STATE_X = 0x80                      # effect 0's state in X memory
EFFECT_END = 0x4BA                  # effect 0 branches here when done
BIN = lambda n: 0xC00 + 0x20 * n    # mixbin n as the effects address it

# DSI3DL2LISTENER: lRoom, lRoomHF, flRoomRolloffFactor, flDecayTime,
# flDecayHFRatio, lReflections, flReflectionsDelay, lReverb,
# flReverbDelay, flDiffusion, flDensity, flHFReference.
PRESETS = {
    'play': (-1200, 0, 0.0, 1.65, 1.50, -1363, 0.008, -1153, 0.012, 100.0, 100.0, 5000.0),
    'title': (-1000, -6000, 0.0, 0.17, 0.10, -1204, 0.001, 207, 0.002, 100.0, 100.0, 5000.0),
    # I3DL2's Bathroom preset: Orta's episode 1 canyon (zone 4)
    'bathroom': (-1000, -1200, 0.0, 1.49, 0.54, -370, 0.007, 1030, 0.011, 100.0, 60.0, 5000.0),
    # Mad Dash Racing: its table's environment 24 (boot, the menus) and 10
    # (Cave: Tiki Village), with the levels the game puts in both
    # (reflections -874, reverb -44: docs/maddash-facts.md)
    'maddash-boot': (-1000, -4000, 0.0, 1.49, 0.10, -874, 0.007, -44, 0.011, 100.0, 100.0, 5000.0),
    'maddash-tiki': (-1000, 0, 0.0, 2.91, 1.30, -874, 0.015, -44, 0.022, 100.0, 100.0, 5000.0),
}
INT_FIELDS = (0, 1, 5, 7)


def listener_bytes(p):
    return b''.join(struct.pack('<i', int(v)) if i in INT_FIELDS else struct.pack('<f', v)
                    for i, v in enumerate(p))


def convert(xbe, state, params, once, fns):
    """DirectSound's conversion on `state` (words). Returns the new words."""
    try:
        from unicorn import Uc, UC_ARCH_X86, UC_MODE_32
        from unicorn.x86_const import UC_X86_REG_ESP, UC_X86_REG_ECX
    except ImportError:
        sys.exit('needs the Unicorn emulator: pip install unicorn')
    base = struct.unpack_from('<I', xbe, 0x104)[0]
    nsec, secaddr = struct.unpack_from('<II', xbe, 0x11C)
    mu = Uc(UC_ARCH_X86, UC_MODE_32)
    mapped = set()

    def mapr(a, n):
        for pg in range(a & ~0xfff, (a + n + 0xfff) & ~0xfff, 0x1000):
            if pg not in mapped:
                mu.mem_map(pg, 0x1000)
                mapped.add(pg)
    for i in range(nsec):
        fl, va, vs, ra, rs = struct.unpack_from('<IIIII', xbe, secaddr - base + i * 56)
        mapr(va, max(vs, rs))
        mu.mem_write(va, xbe[ra:ra + min(rs, vs)])
    obj, par, stack, done = 0x10000000, 0x10008000, 0x7f000000, 0xdead0000
    for a in (obj, stack, done):
        mapr(a, 0x10000)
    lengths, i3dl2, extra, style = fns
    # 'this': the object, a pointer to the listener's fields, then the state
    # words; 'args': the state words alone, the listener passed on the stack.
    head = struct.pack('<I', par) if style == 'this' else b''
    mu.mem_write(obj, head + struct.pack('<%dI' % len(state), *state))
    mu.mem_write(par, listener_bytes(params))

    def call(fn):
        sp = stack + 0xf000
        args = (done,) if style == 'this' else (done, par, obj)
        mu.mem_write(sp, struct.pack('<%dI' % len(args), *args))
        mu.reg_write(UC_X86_REG_ESP, sp)
        mu.reg_write(UC_X86_REG_ECX, obj)
        mu.emu_start(fn, done)
    if extra and not once:
        call(lengths)               # as GunValkyrie's commit does before the next call
    call(i3dl2)
    return list(struct.unpack('<%dI' % len(state), mu.mem_read(obj + len(head), 4 * len(state))))


def run(xbe, image, params, seconds, once, fns, log=print):
    d, effects = dsp_image.load(xbe, image)
    e = effects[0]
    code = struct.unpack_from('<%dI' % (e[1] // 4), d, e[0])
    state = struct.unpack_from('<%dI' % (e[3] // 4), d, e[2])
    sim = Sim()
    sim.p[:len(code)] = list(code)
    for i, w in enumerate(state):
        sim.xram[STATE_X + i] = w

    def frame(sample0):
        for i in range(32):
            sim.xram[BIN(10) + i] = 0
        sim.xram[BIN(10)] = sample0 & 0xffffff
        for i in range(BIN(6), BIN(10)):
            sim.xram[i] = 0
        sim.pc, sim.stack = 0, []
        while sim.pc != EFFECT_END:
            sim.step()
        return [[s24(sim.xram[BIN(6 + c) + i]) / 8388608.0 for i in range(32)] for c in range(4)]

    frame(0)                                     # the effect's own set-up
    words = [sim.xram[STATE_X + i] for i in range(len(state))]
    new = convert(xbe, words, params, once, fns)
    for i in range(70, 136):
        sim.xram[STATE_X + i] = new[i] & 0xffffff
    sim.xram[STATE_X + 4] |= 4                   # new settings

    out = [[], [], [], []]
    frames = int(seconds * 48000 / 32)
    for f in range(frames):
        o = frame(0x400000 if f == 0 else 0)
        for c in range(4):
            out[c] += o[c]
        if f and f % 1500 == 0:
            log('  %.1f s' % (f * 32 / 48000))
    return out


def t20(x):
    e = [0.0] * (len(x) + 1)
    for i in range(len(x) - 1, -1, -1):
        e[i] = e[i + 1] + x[i] * x[i]
    if e[0] <= 0:
        return float('nan')
    i5 = next((i for i, v in enumerate(e) if v <= e[0] * 10 ** -0.5), None)
    i25 = next((i for i, v in enumerate(e) if v <= e[0] * 10 ** -2.5), None)
    if i5 is None or i25 is None:
        return float('nan')
    return (i25 - i5) / 48000 * 3


def write_wav(path, chans):
    n = len(chans[0])
    data = b''.join(struct.pack('<4f', *(c[i] for c in chans)) for i in range(n))
    fmt = struct.pack('<HHIIHH', 3, 4, 48000, 48000 * 16, 16, 32)
    with open(path, 'wb') as f:
        f.write(b'RIFF' + struct.pack('<I', 4 + 8 + len(fmt) + 8 + len(data)) + b'WAVE')
        f.write(b'fmt ' + struct.pack('<I', len(fmt)) + fmt)
        f.write(b'data' + struct.pack('<I', len(data)) + data)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('xbe')
    ap.add_argument('image', help='Media/dsstdfx.bin')
    ap.add_argument('--preset', choices=sorted(PRESETS), default='play')
    ap.add_argument('--seconds', type=float, default=4.0)
    ap.add_argument('--once', action='store_true',
                    help='convert the delay lengths once, as meant')
    ap.add_argument('--out', help='write the response here (4-channel float WAV)')
    a = ap.parse_args()
    xbe = open(a.xbe, 'rb').read()
    cert = struct.unpack_from('<I', xbe, 0x118)[0] - struct.unpack_from('<I', xbe, 0x104)[0]
    title = TITLES.get(struct.unpack_from('<I', xbe, cert + 8)[0])
    if not title:
        sys.exit('an XBE this tool has no DirectSound addresses for')
    print('%s\'s DirectSound' % title[0])
    out = run(xbe, open(a.image, 'rb').read(), PRESETS[a.preset], a.seconds, a.once, title[1:])
    for name, x in zip(('FL', 'FR', 'BL', 'BR'), out):
        energy = sum(v * v for v in x)
        onset = next((i for i, v in enumerate(x) if abs(v) > 1e-6), 0)
        print('%s: energy %+.1f dB under the send, onset %.1f ms, T20 %.2f s' % (
            name, 10 * math.log10(energy / 0.25 + 1e-30), onset / 48, t20(x)))
    if a.out:
        write_wav(a.out, out)
        print('wrote', a.out)


if __name__ == '__main__':
    main()
