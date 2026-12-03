"""Print a whole translated-function's guest disassembly (by any address inside it)."""
import bisect
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import dis
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
starts = [f["start"] for f in funcs]
for arg in sys.argv[1:]:
    a = int(arg, 16)
    f = funcs[bisect.bisect_right(starts, a) - 1]
    print("==== function %08x..%08x" % (f["start"], f["end"]))
    for lo, hi in f["ranges"]:
        for p in range(lo, hi, 4):
            w = img.r32(p)
            lab = "L" if p in f["labels"] else " "
            print("%s %08x  %08x  %s" % (lab, p, w, dis.dis(p, w)))
