"""Find NUL-terminated strings containing a substring in EMAIN's data, then code referencing them.

usage: findstr.py <substring> [max hits]
"""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
needle = sys.argv[1].encode()
limit = int(sys.argv[2]) if len(sys.argv) > 2 else 20


def sx16(v):
    return v - 0x10000 if v & 0x8000 else v


# read the rodata/data range as bytes
lo, hi = 0x01100000, 0x01600000
data = bytearray()
for a in range(lo, hi, 4):
    try:
        data += img.r32(a).to_bytes(4, "big")
    except Exception:
        data += b"\0\0\0\0"
hits = []
pos = data.find(needle)
while pos >= 0 and len(hits) < limit:
    start = data.rfind(b"\0", 0, pos) + 1
    end = data.find(b"\0", pos)
    hits.append((lo + start, data[start:end].decode("latin-1")))
    pos = data.find(needle, end)
for a, s in hits:
    print("%08x: %s" % (a, s))
targets = {a for a, _ in hits}
for f in funcs:
    for r0, r1 in f["ranges"]:
        regs = {}
        for p in range(r0, r1, 4):
            w = img.r32(p)
            o = ppc.opcd(w)
            if o == 15 and ppc.rA(w) == 0:
                regs[ppc.rD(w)] = (w & 0xFFFF) << 16
            elif o == 14 and ppc.rA(w) in regs:
                a = (regs[ppc.rA(w)] + sx16(w & 0xFFFF)) & 0xFFFFFFFF
                if a in targets:
                    print("  ref %08x in f_%08x -> %08x" % (p, f["start"], a))
