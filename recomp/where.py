"""Inspect an address in EMAIN: containing function, nearby code, and data words that reference it.

usage: where.py <hexaddr> [context]
"""
import bisect
import json
import struct
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import dis
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
starts = [f["start"] for f in funcs]
a = int(sys.argv[1], 16)
ctx = int(sys.argv[2]) if len(sys.argv) > 2 else 12
i = bisect.bisect_right(starts, a) - 1
f = funcs[i]
reach = any(lo <= a < hi for lo, hi in f["ranges"])
print("in function %08x..%08x (reachable in analysis: %s)" % (f["start"], f["end"], reach))
for p in range(a - 4 * ctx, a + 4 * ctx, 4):
    w = img.r32(p)
    if w is None:
        continue
    mark = "=>" if p == a else "  "
    print("%s %08x  %08x  %s" % (mark, p, w, dis.dis(p, w)))
# data references
needle = struct.pack(">I", a)
d = img.d
refs = []
pos = 0
while True:
    pos = d.find(needle, pos)
    if pos < 0:
        break
    for va, fsz, msz, off, fl in img.segs:
        if off <= pos < off + fsz:
            refs.append(va + pos - off)
    pos += 1
print("data words equal to %08x at:" % a, [hex(r) for r in refs[:20]])
