"""Disassemble a module function from its OPD (or code address) until the first blr.

usage: modfn.py <prefix> <opd-or-code hex> [max instructions]
"""
import json
import struct
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import dis

prefix, a = sys.argv[1], int(sys.argv[2], 16)
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 200
meta = json.load(open(prefix + ".json"))
d = open(prefix + ".bin", "rb").read()
base = meta["base"]


def r32(p):
    return struct.unpack_from(">I", d, p - base)[0]


code = r32(a)
if base <= code < base + len(d) and r32(a + 4) == meta["toc"]:
    print("OPD %08x -> code %08x" % (a, code))
    a = code
for i in range(limit):
    p = a + 4 * i
    w = r32(p)
    print("  %08x  %08x  %s" % (p, w, dis.dis(p, w)))
    if w == 0x4E800020 and len(sys.argv) <= 3:
        break
