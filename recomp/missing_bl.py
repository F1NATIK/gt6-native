"""List direct-call (bl) targets inside analysed code that are not function starts.

usage: missing_bl.py [out.txt]   (writes the missing starts as hex, one per line)
"""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
starts = {f["start"] for f in funcs}
lo = min(starts)
hi = max(f["end"] for f in funcs)
missing = {}
for f in funcs:
    for a, b in f["ranges"]:
        for p in range(a, b, 4):
            w = img.r32(p)
            if (w >> 26) != 18 or (w & 3) != 1:  # bl (not ba / bla)
                continue
            d = w & 0x03FFFFFC
            if d & 0x02000000:
                d -= 0x04000000
            t = (p + d) & 0xFFFFFFFF
            if lo <= t < hi and t not in starts:
                missing.setdefault(t, []).append(p)
for t in sorted(missing):
    print("%08x  called from %s" % (t, " ".join("%08x" % c for c in missing[t][:4])))
print("%d missing call targets" % len(missing), file=sys.stderr)
if len(sys.argv) > 1:
    with open(sys.argv[1], "w") as o:
        for t in sorted(missing):
            o.write("%08x\n" % t)
