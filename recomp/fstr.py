"""Print the strings a function references through lis+addi address pairs.

usage: fstr.py <address inside function> [...]
"""
import bisect
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
starts = [f["start"] for f in funcs]


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def cstr(a):
    s = bytearray()
    try:
        while len(s) < 120:
            w = img.r32((a + len(s)) & ~3)
            b = (w >> (8 * (3 - ((a + len(s)) & 3)))) & 0xFF
            if b == 0:
                break
            if b < 0x20 or b > 0x7E:
                return None
            s.append(b)
    except Exception:
        return None
    return s.decode() if len(s) >= 3 else None


for arg in sys.argv[1:]:
    a = int(arg, 16)
    f = funcs[bisect.bisect_right(starts, a) - 1]
    print("==== f_%08x" % f["start"])
    seen = set()
    for lo, hi in f["ranges"]:
        hi_regs = {}
        for p in range(lo, hi, 4):
            w = img.r32(p)
            o = ppc.opcd(w)
            if o == 15 and ppc.rA(w) == 0:
                hi_regs[ppc.rD(w)] = (w & 0xFFFF) << 16
            elif o == 14 and ppc.rA(w) in hi_regs:
                addr = (hi_regs[ppc.rA(w)] + sx16(w & 0xFFFF)) & 0xFFFFFFFF
                s = cstr(addr)
                if s and addr not in seen:
                    seen.add(addr)
                    print("  %08x: %08x %s" % (p, addr, s))
