"""List direct `sc` sites in EMAIN with the syscall number loaded into r11 just before."""
import collections
import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
funcs = json.load(open(r"C:\GT6 RECOMP\analysis\phase2\functions.json"))["functions"]
cnt = collections.Counter()
sites = collections.defaultdict(list)
for f in funcs:
    for lo, hi in f["ranges"]:
        for a in range(lo, hi, 4):
            w = img.r32(a)
            if ppc.opcd(w) == 17:
                n = None
                for b in range(a - 4, max(lo, a - 64) - 4, -4):
                    x = img.r32(b)
                    if ppc.opcd(x) == 14 and ppc.rD(x) == 11 and ppc.rA(x) == 0:
                        n = ppc.simm(x)
                        break
                cnt[n] += 1
                sites[n].append(hex(a))
for n, k in sorted(cnt.items(), key=lambda t: (t[0] is None, t[0])):
    print(n, k, sites[n][:4])
