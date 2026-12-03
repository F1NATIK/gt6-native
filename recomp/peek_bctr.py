import json, sys, collections
sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc, dis
img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
code = [(lo, hi) for lo, hi in img.exec_sections()]
n = 0
sites = []
for lo, hi in code:
    ws = img.words(lo, hi)
    for i, w in enumerate(ws):
        a = lo + 4 * i
        b = ppc.classify(a, w)
        if b.kind == "ctr" and not b.link:
            sites.append(a)
print("bctr sites:", len(sites))
# pattern histogram of the 6 instructions before
hist = collections.Counter()
for a in sites:
    seq = tuple(dis.dis(p, img.r32(p)).split()[0] for p in range(a - 24, a + 4, 4))
    hist[seq] += 1
for k, v in hist.most_common(12):
    print(v, " ; ".join(k))
for a in sites[:6] + sites[200:203]:
    print("----", hex(a))
    for p in range(a - 48, a + 8, 4):
        print("  %08x  %08x  %s" % (p, img.r32(p), dis.dis(p, img.r32(p))))
