"""Reads an Xbox DirectSound DSP effects image (dsstdfx.bin) and prints its effects.

    python tools/dsp_image.py path/to/default.xbe path/to/dsstdfx.bin [--out decrypted.bin]

The image is the program the Xbox sound chip's DSP runs on the mixbins
(reverb, crosstalk, the speaker mixdown). Its DSP code is scrambled; the
XDK's DirectSound library unscrambles it while downloading it to the
chip, and this does the same, as GunValkyrie's DirectSound (XDK 4134)
does it: a 64-bit shift-register generator (0x00195E9F), a key from a
seed stepped 81 times (0x00195F18; the seed is read from the game's own
XBE, found by that routine's code), and a byte-wise cipher with an
8-byte IV (0x00195F45), applied first to the table of per-effect IVs
after the effect table, then to each effect's code in turn (0x001924C9).

Layout (byte offsets in the file): 0x804 the code's size in DSP words,
0x80C the state's, code from 0x818 and the state after it (32-bit words,
24 bits used), then the effect table: a count, a word, and 32 bytes per
effect (code offset and size, state offset and size, Y memory, scratch),
then the IVs. Each effect's state starts with its scratch and Y memory,
a flags word, then the DSP X-memory addresses it reads and writes:
0x1400 + 0x20 * n is mixbin n (10: the I3DL2 send), 0xC00 + 0x20 * n the
output channels, others its own temporaries.

Prints only what the image says about itself (sizes and routing); the
decrypted file (--out) stays on your machine. Nothing from a game is
kept in this repository.
"""
import argparse
import re
import struct
import sys

M = 0xFFFFFFFF
BIN_NAMES = ["FL", "FR", "C", "LFE", "BL", "BR", "XTLK FL", "XTLK FR", "XTLK BL", "XTLK BR", "I3DL2"]


class Lfsr:
    def __init__(self):
        self.lo = self.hi = 0

    def step(self, lo=0, hi=0):
        if not (lo | hi):
            lo, hi = self.lo, self.hi
        fb = ((((((lo << 2) & M) ^ lo) << 1) & M) ^ lo)
        fb = (((fb << 28) & M) ^ hi) & 0x80000000
        self.lo, self.hi = ((lo >> 1) | (hi << 31)) & M, fb | (hi >> 1)
        return struct.pack("<II", self.lo, self.hi)


SEED = None    # (lo, hi): from the XBE (find_seed)


def find_seed(xbe):
    """The key routine: push 0; push 0; push hi; push lo; call; push 0x50; pop esi."""
    pat = re.compile(rb"\x6a\x00\x6a\x00\x68(....)\x68(....)\xe8....\x6a\x50\x5e", re.S)
    found = pat.findall(xbe)
    if len(found) != 1:
        sys.exit(f"error: the DSP image key routine found {len(found)} times in the XBE (want 1)")
    hi, lo = (struct.unpack("<I", x)[0] for x in found[0])
    return lo, hi


def key(g):
    g.step(*SEED)
    for _ in range(80):
        k = g.step()
    return k


def decrypt(iv, data):
    g = Lfsr()
    k = key(g)
    g.step(*struct.unpack("<II", k))
    signed = lambda x: x - 256 if x > 127 else x
    out = bytearray(len(data))
    for i, c in enumerate(data):
        kb, ivb = k[i & 7], iv[i & 7]
        c = (c - signed(kb) * signed(ivb)) & 0xFF
        out[i] = kb ^ g.step()[0] ^ c
    return bytes(out)


def name(addr):
    # X 0xC00-0xFFF is the mixbuffer again (X 0x1400-0x17FF): the image
    # reads bins at 0x1400 and writes them at 0xC00 ("<-" below).
    for base, mark in ((0x1400, ""), (0xC00, "<-")):
        if base <= addr < base + 0x400 and addr % 0x20 == 0:
            n = (addr - base) // 0x20
            return f"{mark}bin {n}" + (f" ({BIN_NAMES[n]})" if n < len(BIN_NAMES) else " (FX send)")
    return f"{addr:#x}"


def load(xbe, image):
    """Returns (decrypted image, effect table): each entry is code offset,
    code size, state offset, state size, Y offset, Y size, scratch offset,
    scratch size, in bytes."""
    global SEED
    SEED = find_seed(xbe)
    d = bytearray(image)
    code_w, state_w = struct.unpack_from("<I", d, 0x804)[0], struct.unpack_from("<I", d, 0x80C)[0]
    tab = 0x818 + (code_w + state_w) * 4
    n = struct.unpack_from("<I", d, tab)[0]
    effects = [struct.unpack_from("<8I", d, tab + 8 + 32 * i) for i in range(n)]
    ivpos = tab + 8 + 32 * n
    ivs = decrypt(key(Lfsr()), bytes(d[ivpos:ivpos + 8 * n]))
    pos = 0x818
    for i, e in enumerate(effects):
        d[pos:pos + e[1]] = decrypt(ivs[8 * i:8 * i + 8], bytes(d[pos:pos + e[1]]))
        pos += e[1]
    return d, effects


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("xbe", help="the game's default.xbe (for the key's seed)")
    ap.add_argument("image")
    ap.add_argument("--out", help="write the decrypted image here")
    a = ap.parse_args()

    d, effects = load(open(a.xbe, "rb").read(), open(a.image, "rb").read())
    code_w, state_w = struct.unpack_from("<I", d, 0x804)[0], struct.unpack_from("<I", d, 0x80C)[0]
    n = len(effects)
    words = struct.unpack_from(f"<{code_w}I", d, 0x818)
    bad = sum(1 for w in words if w >> 24)
    print(f"{n} effects, {code_w} code words, {state_w} state words; "
          f"{'decrypted' if not bad else f'NOT decrypted ({bad} code words over 24 bits)'}")
    for i, e in enumerate(effects):
        st = struct.unpack_from(f"<{e[3] // 4}I", d, e[2])
        addrs = []
        for w in st[5:]:
            if not (0x400 <= w < 0x1800):
                break
            addrs.append(w)
        io = [x for x in addrs if 0xC00 <= x < 0x1000 or 0x1400 <= x < 0x1800]
        print(f"{i:2}: code {e[1] // 4:5} words, state {e[3] // 4:4}, scratch {st[1]:#7x} bytes; "
              + ", ".join(name(x) for x in io))
    if a.out:
        open(a.out, "wb").write(d)
        print("wrote", a.out)
    return 0 if not bad else 1


if __name__ == "__main__":
    sys.exit(main())
