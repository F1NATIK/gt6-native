"""Find the OPD (function descriptor) of a code address, then code that references that OPD,
and print strings referenced near each reference (to name registered callbacks).

usage: opdref.py <code address hex>
"""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
TOC = 0x01644F38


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


code = int(sys.argv[1], 16)
opds = []
# scan the data range for descriptors {code, toc}
for a in range(0x01560000, 0x01700000, 4):
    try:
        if img.r32(a) == code and img.r32(a + 4) == TOC:
            opds.append(a)
    except Exception:
        continue
print("OPDs:", " ".join("%08x" % o for o in opds))
for f in funcs:
    for lo, hi in f["ranges"]:
        regs = {}
        for p in range(lo, hi, 4):
            w = img.r32(p)
            o = ppc.opcd(w)
            if o == 15 and ppc.rA(w) == 0:
                regs[ppc.rD(w)] = (w & 0xFFFF) << 16
            elif o in (14, 32) and ppc.rA(w) in regs:
                addr = (regs[ppc.rA(w)] + sx16(w & 0xFFFF)) & 0xFFFFFFFF
                if addr in opds:
                    names = []
                    for q in range(max(lo, p - 64), min(hi, p + 64), 4):
                        v = img.r32(q)
                        if ppc.opcd(v) == 14 and ppc.rA(v) in regs:
                            s = cstr((regs[ppc.rA(v)] + sx16(v & 0xFFFF)) & 0xFFFFFFFF)
                            if s:
                                names.append(s)
                    print("%08x in f_%08x references OPD %08x; nearby strings: %s" % (p, f["start"], addr, names))
