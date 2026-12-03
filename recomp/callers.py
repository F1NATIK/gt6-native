"""List call sites (bl) that target the given addresses."""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
targets = {int(a, 16) for a in sys.argv[1:]}
for f in funcs:
    for lo, hi in f["ranges"]:
        for a in range(lo, hi, 4):
            w = img.r32(a)
            b = ppc.classify(a, w)
            if b.kind in ("b", "bc") and b.target in targets:
                print("%08x in f_%08x: %s %08x" % (a, f["start"], "bl" if b.link else "b", b.target))
