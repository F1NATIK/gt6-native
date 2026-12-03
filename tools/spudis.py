"""Minimal SPU disassembler for local-store dumps.

usage: spudis.py <ls.bin> <start hex> <end hex>
"""
import struct
import sys

RR = {0x000: "stop", 0x001: "lnop", 0x002: "sync", 0x003: "dsync", 0x00C: "mfspr", 0x00D: "rdch", 0x00F: "rchcnt",
      0x040: "sf", 0x041: "or", 0x042: "bg", 0x048: "sfh", 0x049: "nor", 0x053: "absdb", 0x058: "rot", 0x059: "rotm",
      0x05A: "rotma", 0x05B: "shl", 0x05C: "roth", 0x05D: "rothm", 0x05E: "rotmah", 0x05F: "shlh", 0x078: "roti",
      0x079: "rotmi", 0x07A: "rotmai", 0x07B: "shli", 0x07C: "rothi", 0x07D: "rothmi", 0x07E: "rotmahi", 0x07F: "shlhi",
      0x0C0: "a", 0x0C1: "and", 0x0C2: "cg", 0x0C8: "ah", 0x0C9: "nand", 0x0D3: "avgb", 0x10C: "mtspr", 0x10D: "wrch",
      0x128: "biz", 0x129: "binz", 0x12A: "bihz", 0x12B: "bihnz", 0x140: "stopd", 0x144: "stqx", 0x1A8: "bi",
      0x1A9: "bisl", 0x1AA: "iret", 0x1AB: "bisled", 0x1AC: "hbr", 0x1B0: "gb", 0x1B1: "gbh", 0x1B2: "gbb", 0x1B4: "fsm",
      0x1B5: "fsmh", 0x1B6: "fsmb", 0x1B8: "frest", 0x1B9: "frsqest", 0x1C4: "lqx", 0x1CC: "rotqbybi",
      0x1CD: "rotqmbybi", 0x1CF: "shlqbybi", 0x1D4: "cbx", 0x1D5: "chx", 0x1D6: "cwx", 0x1D7: "cdx", 0x1D8: "rotqbi",
      0x1D9: "rotqmbi", 0x1DB: "shlqbi", 0x1DC: "rotqby", 0x1DD: "rotqmby", 0x1DF: "shlqby", 0x1F0: "orx", 0x1F4: "cbd",
      0x1F5: "chd", 0x1F6: "cwd", 0x1F7: "cdd", 0x1F8: "rotqbii", 0x1F9: "rotqmbii", 0x1FB: "shlqbii", 0x1FC: "rotqbyi",
      0x1FD: "rotqmbyi", 0x1FF: "shlqbyi", 0x201: "nop", 0x240: "cgt", 0x241: "xor", 0x248: "cgth", 0x249: "eqv",
      0x250: "cgtb", 0x253: "sumb", 0x258: "hgt", 0x2A5: "clz", 0x2A6: "xswd", 0x2AE: "xshw", 0x2B4: "cntb",
      0x2B6: "xsbh", 0x2C0: "clgt", 0x2C1: "andc", 0x2C2: "fcgt", 0x2C4: "fa", 0x2C5: "fs", 0x2C6: "fm",
      0x2C8: "clgth", 0x2C9: "orc", 0x2D0: "clgtb", 0x2D8: "hlgt", 0x3C0: "ceq", 0x340: "addx", 0x341: "sfx",
      0x342: "cgx", 0x343: "bgx", 0x3C4: "mpy", 0x3C5: "mpyh", 0x3C6: "mpyhh", 0x3C7: "mpys", 0x3C8: "ceqh",
      0x3CC: "mpyu", 0x3D0: "ceqb", 0x3D4: "fi", 0x3D8: "heq"}
RI10 = {0x04: "ori", 0x05: "orhi", 0x06: "orbi", 0x0C: "sfi", 0x0D: "sfhi", 0x14: "andi", 0x15: "andhi", 0x16: "andbi",
        0x1C: "ai", 0x1D: "ahi", 0x24: "stqd", 0x34: "lqd", 0x44: "xori", 0x45: "xorhi", 0x46: "xorbi", 0x4C: "cgti",
        0x4D: "cgthi", 0x4E: "cgtbi", 0x4F: "hgti", 0x5C: "clgti", 0x5D: "clgthi", 0x5E: "clgtbi", 0x5F: "hlgti",
        0x74: "mpyi", 0x75: "mpyui", 0x7C: "ceqi", 0x7D: "ceqhi", 0x7E: "ceqbi", 0x7F: "heqi"}
RI16 = {0x040: "brz", 0x041: "stqa", 0x042: "brnz", 0x044: "brhz", 0x046: "brhnz", 0x047: "stqr", 0x060: "bra",
        0x061: "lqa", 0x062: "brasl", 0x064: "br", 0x065: "fsmbi", 0x066: "brsl", 0x067: "lqr", 0x081: "il",
        0x082: "ilhu", 0x083: "ilh", 0x0C1: "iohl"}
RRR = {0x8: "selb", 0xB: "shufb", 0xC: "mpya", 0xD: "fnms", 0xE: "fma", 0xF: "fms"}
RR.update({0x2CA: "fcmgt", 0x3C2: "fceq", 0x3CA: "fcmeq", 0x3B8: "fesd", 0x3B9: "frds", 0x2CC: "dfa", 0x2CD: "dfs",
           0x2CE: "dfm", 0x3CE: "mpyhhu"})
RI8 = {0x1D8: "cflts", 0x1D9: "cfltu", 0x1DA: "csflt", 0x1DB: "cuflt"}


def sx(v, b):
    m = 1 << (b - 1)
    return (v ^ m) - m


def dis(pc, w):
    rt, ra, rb = w & 0x7F, (w >> 7) & 0x7F, (w >> 14) & 0x7F
    if (w >> 28) in RRR:
        return "%s $%d,$%d,$%d,$%d" % (RRR[w >> 28], (w >> 21) & 0x7F, ra, rb, w & 0x7F)
    if (w >> 25) in (0x08, 0x09, 0x21):
        if (w >> 25) == 0x21:
            return "ila $%d,0x%x" % (rt, (w >> 7) & 0x3FFFF)
        return "hbr*"
    op11 = w >> 21
    if op11 in RR:
        n = RR[op11]
        if n in ("rdch", "rchcnt"):
            return "%s $%d,ch%d" % (n, rt, ra)
        if n == "wrch":
            return "wrch ch%d,$%d" % (ra, rt)
        if n == "stop":
            return "stop 0x%x" % (w & 0x3FFF)
        if n.endswith("i") and n not in ("bi", "fi"):
            return "%s $%d,$%d,%d" % (n, rt, ra, sx(rb, 7))
        return "%s $%d,$%d,$%d" % (n, rt, ra, rb)
    op9 = w >> 23
    if op9 in RI16:
        n = RI16[op9]
        i16 = sx((w >> 7) & 0xFFFF, 16)
        if n in ("br", "brsl", "brz", "brnz", "brhz", "brhnz", "lqr", "stqr"):
            return "%s $%d,0x%05x" % (n, rt, (pc + (i16 << 2)) & 0x3FFFF)
        if n in ("lqa", "stqa", "bra", "brasl"):
            return "%s $%d,0x%05x" % (n, rt, (((w >> 7) & 0xFFFF) << 2) & 0x3FFFF)
        return "%s $%d,0x%x" % (n, rt, (w >> 7) & 0xFFFF)
    op10 = w >> 22
    if op10 in RI8:
        return "%s $%d,$%d,%d" % (RI8[op10], rt, ra, (w >> 14) & 0xFF)
    op8 = w >> 24
    if op8 in RI10:
        return "%s $%d,$%d,%d" % (RI10[op8], rt, ra, sx((w >> 14) & 0x3FF, 10))
    return "?? %08x" % w


def main():
    d = open(sys.argv[1], "rb").read()
    lo, hi = int(sys.argv[2], 16), int(sys.argv[3], 16)
    for pc in range(lo, hi, 4):
        w = struct.unpack_from(">I", d, pc)[0]
        print("%05x  %08x  %s" % (pc, w, dis(pc, w)))


if __name__ == "__main__":
    main()
