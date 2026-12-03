"""Disassemble around an address in a relocated module image (prx.py output).

usage: modwhere.py <prefix> <hexaddr> [context]
"""
import json
import struct
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import dis

prefix, a = sys.argv[1], int(sys.argv[2], 16)
ctx = int(sys.argv[3]) if len(sys.argv) > 3 else 12
meta = json.load(open(prefix + ".json"))
d = open(prefix + ".bin", "rb").read()
base = meta["base"]
for p in range(a - 4 * ctx, a + 4 * ctx, 4):
    if p < base or p + 4 > base + len(d):
        continue
    w = struct.unpack_from(">I", d, p - base)[0]
    print("%s %08x  %08x  %s" % ("=>" if p == a else "  ", p, w, dis.dis(p, w)))
