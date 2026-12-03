"""Translate a relocated firmware module (from prx.py) to C++.

usage: module.py <prefix (path without .bin/.json)> <out dir> <import index offset>
"""
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import ppc
import ppu_analyze
import ppu_gen


def main():
    prefix, out_dir, imp_off = sys.argv[1], sys.argv[2], int(sys.argv[3])
    meta = json.load(open(prefix + ".json"))
    img = ppc.FlatImage(prefix + ".bin", meta)
    name = meta["name"]
    sym = "mod_" + "".join(ch if ch.isalnum() else "_" for ch in name)
    code = [(s["addr"], s["addr"] + s["filesz"]) for s in meta["segments"] if s["flags"] & 1]
    in_code = lambda a: any(lo <= a < hi for lo, hi in code) and a % 4 == 0
    toc = meta["toc"]
    starts = set()
    # exported functions are descriptors (code, toc)
    for e in meta["exports"]:
        if e["var"]:
            continue
        opd = int(e["addr"], 16)
        c = img.r32(opd)
        if c is not None and in_code(c):
            starts.add(c)
    # every descriptor in data segments that uses the module TOC
    for s in meta["segments"]:
        if s["flags"] & 1:
            continue
        for a in range(s["addr"], s["addr"] + s["filesz"] - 7, 4):
            c, t = img.r32(a), img.r32(a + 4)
            if t == toc and in_code(c):
                starts.add(c)
    stubs = {}
    for lib in meta["imports"]:
        for f in lib["funcs"]:
            stubs[int(f["stub"], 16)] = dict(lib=lib["name"], nid=f["nid"], index=len(stubs))
    starts |= set(stubs)
    data = ppu_analyze.analyze_module(img, code, starts, stubs, toc, 0)
    # export table + image description for the runtime loader
    ex = ["extern const PPUExport g_%s_exports[] = {" % sym]
    for e in meta["exports"]:
        ex.append('{"%s",%s,0x%s,%d},' % (e["lib"], e["nid"], e["addr"][2:], 1 if e["var"] else 0))
    if not meta["exports"]:
        ex.append('{"",0,0,0},')
    ex.append("};")
    ex.append("extern const u32 g_%s_export_count = %d;" % (sym, len(meta["exports"])))
    ex.append('extern const PPUModuleImage g_%s_image = {"%s", "%s.bin", 0x%x, 0x%x, %d};' %
              (sym, name, os.path.basename(prefix), meta["base"], meta["size"], imp_off))
    nstubs = len(stubs)
    nfuncs = len(data["functions"])
    ex.append("extern const PPUModule g_%s_module = {&g_%s_image, g_%s_funcs, %d, g_%s_imports, %d, g_%s_exports, %d, 0x%x};" %
              (sym, sym, sym, nfuncs, sym, nstubs, sym, len(meta["exports"]), toc))
    ex.append("static PPUModuleRegistrar g_%s_reg(&g_%s_module);" % (sym, sym))
    ppu_gen.generate(img, data, out_dir, per_file=1500, sym=sym, import_offset=imp_off, extra_table="\n".join(ex))
    print("module %s -> %s (symbol prefix g_%s_*)" % (name, out_dir, sym))


if __name__ == "__main__":
    main()
