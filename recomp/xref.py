"""Find code that references an absolute address built as lis+displacement, directly
(lis rX,hi ; op rY,lo(rX)) or through one addi (lis rX,hi ; addi rZ,rX,lo ; op rY,d(rZ)).

usage: xref.py <address hex> [...]
"""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import dis
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
# D-form opcodes whose 16-bit displacement may complete the address
DFORM = {14, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 44, 45, 48, 50, 52, 54, 58, 62}
WINDOW = 40  # instructions to follow a lis


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


def disp(v):
    d = sx16(v & 0xFFFF)
    return d & ~3 if ppc.opcd(v) in (58, 62) else d


wants = [int(a, 16) for a in sys.argv[1:]]
for f in funcs:
    for lo, hi in f["ranges"]:
        for p in range(lo, hi, 4):
            w = img.r32(p)
            if ppc.opcd(w) != 15 or ppc.rA(w) != 0:  # lis rD,imm
                continue
            known = {ppc.rD(w): (w & 0xFFFF) << 16}  # register -> absolute value
            for q in range(p + 4, min(p + 4 * WINDOW, hi), 4):
                v = img.r32(q)
                o = ppc.opcd(v)
                if o in DFORM and ppc.rA(v) in known:
                    a = (known[ppc.rA(v)] + disp(v)) & 0xFFFFFFFF
                    for want in wants:
                        if want - 0x10 < a <= want and (o != 14 or a == want):
                            print("%08x in f_%08x: %s  [-> %08x]" % (q, f["start"], dis.dis(q, v), a))
                if o == 14 and ppc.rA(v) in known:  # addi: derived pointer
                    known[ppc.rD(v)] = (known[ppc.rA(v)] + sx16(v & 0xFFFF)) & 0xFFFFFFFF
                elif o != 31 and o not in (36, 37, 38, 39, 44, 45, 52, 54, 62) and ppc.rD(v) in known:
                    del known[ppc.rD(v)]  # register overwritten (not a store)
                if not known:
                    break
