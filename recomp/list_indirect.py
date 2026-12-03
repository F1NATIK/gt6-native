"""Show the unresolved (non-switch) bctr sites with the instructions in front of them."""
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import dis
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
for f in funcs:
    for lo, hi in f["ranges"]:
        for a in range(lo, hi, 4):
            w = img.r32(a)
            b = ppc.classify(a, w)
            if b.kind == "ctr" and not b.link and str(a) not in f["jts"]:
                print("---- bctr %08x in %08x..%08x" % (a, f["start"], f["end"]))
                for p in range(max(f["start"], a - 32), a + 4, 4):
                    print("   %08x  %s" % (p, dis.dis(p, img.r32(p))))
