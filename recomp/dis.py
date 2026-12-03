"""Tiny PPU disassembler for inspection (common integer/branch forms only)."""
import ppc

X31 = {0: "cmp", 4: "tw", 8: "subfc", 10: "addc", 11: "mulhwu", 19: "mfcr", 20: "lwarx", 21: "ldx", 23: "lwzx",
       24: "slw", 26: "cntlzw", 27: "sld", 28: "and", 32: "cmpl", 40: "subf", 53: "ldux", 55: "lwzux", 58: "cntlzd",
       60: "andc", 75: "mulhw", 84: "ldarx", 87: "lbzx", 103: "lvx", 104: "neg", 124: "nor", 136: "subfe",
       138: "adde", 144: "mtcrf", 149: "stdx", 150: "stwcx.", 151: "stwx", 200: "subfze", 202: "addze",
       214: "stdcx.", 215: "stbx", 231: "stvx", 233: "mulld", 235: "mullw", 266: "add", 279: "lhzx", 284: "eqv",
       316: "xor", 339: "mfspr", 341: "lwax", 343: "lhax", 371: "mftb", 407: "sthx", 412: "orc", 444: "or",
       457: "divdu", 459: "divwu", 467: "mtspr", 476: "nand", 489: "divd", 491: "divw", 536: "srw", 539: "srd",
       598: "sync", 792: "sraw", 794: "srad", 824: "srawi", 922: "extsh", 954: "extsb", 986: "extsw", 1014: "dcbz"}
P = {7: "mulli", 8: "subfic", 10: "cmpli", 11: "cmpi", 12: "addic", 13: "addic.", 14: "addi", 15: "addis",
     20: "rlwimi", 21: "rlwinm", 23: "rlwnm", 24: "ori", 25: "oris", 26: "xori", 27: "xoris", 28: "andi.",
     29: "andis.", 32: "lwz", 33: "lwzu", 34: "lbz", 35: "lbzu", 36: "stw", 37: "stwu", 38: "stb", 39: "stbu",
     40: "lhz", 41: "lhzu", 42: "lha", 44: "sth", 46: "lmw", 47: "stmw", 48: "lfs", 50: "lfd", 52: "stfs",
     54: "stfd"}


def dis(a, w):
    o = ppc.opcd(w)
    d, ra, rb = ppc.rD(w), ppc.rA(w), ppc.rB(w)
    if o in (16, 18) or (o == 19 and ppc.xo10(w) in (16, 528)):
        b = ppc.classify(a, w)
        nm = {"b": "b", "bc": "bc", "lr": "bclr", "ctr": "bcctr"}[b.kind] + ("l" if b.link else "")
        tail = (" -> %08x" % b.target) if b.target is not None else ""
        if o != 18:
            return "%s bo=%d bi=%d%s" % (nm, ppc.bo(w), ppc.bi(w), tail)
        return nm + tail
    if o in P:
        if o in (20, 21, 23):
            return "%s r%d,r%d,%d,%d,%d" % (P[o], ra, d, rb, ppc.rC(w), (w >> 1) & 31)
        if o in (24, 25, 26, 27, 28, 29):
            return "%s r%d,r%d,0x%x" % (P[o], ra, d, ppc.uimm(w))
        if o in (10, 11):
            return "%s cr%d,L=%d,r%d,%d" % (P[o], ppc.crfD(w), d & 1, ra, ppc.uimm(w) if o == 10 else ppc.simm(w))
        return "%s r%d,r%d,%d" % (P[o], d, ra, ppc.simm(w))
    if o == 31:
        x = ppc.xo10(w)
        nm = X31.get(x) or X31.get(x & 0x1FF) or ("x31_%d" % x)
        if x in (339, 467):
            return "%s r%d spr%d" % (nm, d, ppc.spr(w))
        return "%s r%d,r%d,r%d%s" % (nm, d, ra, rb, "." if w & 1 else "")
    if o == 58:
        return "%s r%d,%d(r%d)" % (["ld", "ldu", "lwa", "?"][w & 3], d, ppc.ds(w), ra)
    if o == 62:
        return "%s r%d,%d(r%d)" % (["std", "stdu", "?", "?"][w & 3], d, ppc.ds(w), ra)
    if o == 30:
        return "rld* xo=%d r%d,r%d sh=%d mb=%d" % ((w >> 2) & 7, ra, d, ppc.md_sh(w), ppc.md_mb(w))
    return "op%d %08x" % (o, w)
