"""PowerPC (Cell PPU) instruction field helpers and branch classification.

Bit numbering follows the PowerPC books (bit 0 = most significant).
Shared by ppu_analyze.py and ppu_gen.py.
"""
import struct


def sx(v, bits):
    m = 1 << (bits - 1)
    return (v ^ m) - m


def opcd(w): return w >> 26
def rD(w): return (w >> 21) & 31
def rA(w): return (w >> 16) & 31
def rB(w): return (w >> 11) & 31
def rC(w): return (w >> 6) & 31
def rc(w): return w & 1
def oe(w): return (w >> 10) & 1
def xo10(w): return (w >> 1) & 0x3FF
def xo9(w): return (w >> 1) & 0x1FF
def simm(w): return sx(w & 0xFFFF, 16)
def uimm(w): return w & 0xFFFF
def ds(w): return sx(w & 0xFFFC, 16)
def crfD(w): return (w >> 23) & 7
def crfS(w): return (w >> 18) & 7
def spr(w): return ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
def bo(w): return (w >> 21) & 31
def bi(w): return (w >> 16) & 31
def lk(w): return w & 1
def aa(w): return (w >> 1) & 1


def md_sh(w): return ((w >> 11) & 31) | (((w >> 1) & 1) << 5)


def md_mb(w):
    m = (w >> 5) & 0x3F
    return ((m & 1) << 5) | (m >> 1)


def branch_target(addr, w):
    o = opcd(w)
    if o == 18:
        off = sx(w & 0x03FFFFFC, 26)
        return (off if aa(w) else addr + off) & 0xFFFFFFFF
    if o == 16:
        off = sx(w & 0xFFFC, 16)
        return (off if aa(w) else addr + off) & 0xFFFFFFFF
    return None


def bo_always(b):
    # condition ignored (bit 0x10) and CTR not decremented (bit 0x04)
    return (b & 0x14) == 0x14


class Br:
    """Branch classification: kind in {None, 'b', 'bc', 'lr', 'ctr'}; link; uncond."""
    __slots__ = ("kind", "link", "uncond", "target")

    def __init__(self, kind=None, link=False, uncond=False, target=None):
        self.kind, self.link, self.uncond, self.target = kind, link, uncond, target


def classify(addr, w):
    o = opcd(w)
    if o == 18:
        return Br("b", bool(lk(w)), True, branch_target(addr, w))
    if o == 16:
        return Br("bc", bool(lk(w)), bo_always(bo(w)), branch_target(addr, w))
    if o == 19:
        x = xo10(w)
        if x == 16:
            return Br("lr", bool(lk(w)), bo_always(bo(w)))
        if x == 528:
            return Br("ctr", bool(lk(w)), bo_always(bo(w)))
    return Br()


def is_trap_always(w):
    o = opcd(w)
    if o == 31 and xo10(w) in (4, 68) and rD(w) == 31:
        return True
    if o in (2, 3) and rD(w) == 31:
        return True
    return False


def ends_flow(addr, w):
    """True if execution never falls through to addr+4."""
    b = classify(addr, w)
    if b.kind and b.uncond and not b.link:
        return True
    return is_trap_always(w)


class Image:
    """Loadable segments of a PS3 ELF64 big-endian executable."""

    def __init__(self, path):
        d = open(path, "rb").read()
        self.d = d
        self.entry = struct.unpack_from(">Q", d, 0x18)[0]
        phoff = struct.unpack_from(">Q", d, 0x20)[0]
        phnum = struct.unpack_from(">H", d, 0x38)[0]
        self.segs = []
        for i in range(phnum):
            t, fl, off, va, pa, fsz, msz, al = struct.unpack_from(">IIQQQQQQ", d, phoff + i * 56)
            if t == 1 and msz:
                self.segs.append((va, fsz, msz, off, fl))
        shoff = struct.unpack_from(">Q", d, 0x28)[0]
        shnum = struct.unpack_from(">H", d, 0x3C)[0]
        self.sections = []
        for i in range(shnum):
            name, t, fl, addr, off, size = struct.unpack_from(">IIQQQQ", d, shoff + i * 64)
            self.sections.append(dict(type=t, flags=fl, addr=addr, size=size, offset=off))

    def readable(self, a, n=4):
        for va, fsz, msz, off, fl in self.segs:
            if va <= a and a + n <= va + fsz:
                return True
        return False

    def r32(self, a):
        for va, fsz, msz, off, fl in self.segs:
            if va <= a and a + 4 <= va + fsz:
                return struct.unpack_from(">I", self.d, off + a - va)[0]
        return None

    def words(self, start, end):
        for va, fsz, msz, off, fl in self.segs:
            if va <= start and end <= va + fsz:
                o = off + start - va
                return struct.unpack_from(">%dI" % ((end - start) // 4), self.d, o)
        raise ValueError("range not in a segment: %x-%x" % (start, end))

    def exec_sections(self):
        return [(s["addr"], s["addr"] + s["size"]) for s in self.sections if s["flags"] & 4 and s["size"]]


class FlatImage(Image):
    """A relocated module image written by prx.py (flat bytes starting at `base`)."""

    def __init__(self, bin_path, meta):
        self.d = open(bin_path, "rb").read()
        base = meta["base"]
        self.entry = 0
        self.segs = [(base, len(self.d), len(self.d), 0, 7)]
        # executable segments become the code ranges
        self.sections = [dict(type=1, flags=4 if s["flags"] & 1 else 0, addr=s["addr"], size=s["filesz"], offset=0)
                         for s in meta["segments"]]
