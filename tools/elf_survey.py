"""Phase 1 survey of a decrypted PS3 PPU ELF (GT6 EMAIN).

Reports segments, sections, process/PRX params, imports by library,
.opd function descriptors and embedded SPU ELF images. Writes a JSON
report and extracts the SPU images. Standard library only.

usage: elf_survey.py <elf> <out_dir>
"""
import hashlib
import json
import os
import struct
import sys
import binascii

PT_NAMES = {1: "LOAD", 7: "TLS", 0x60000001: "PROC_PARAM", 0x60000002: "PRX_PARAM",
            0x700000A4: "SCE_PPURELA"}
SPU_MACHINE = 0x17


def u16(b, o): return struct.unpack_from(">H", b, o)[0]
def u32(b, o): return struct.unpack_from(">I", b, o)[0]
def u64(b, o): return struct.unpack_from(">Q", b, o)[0]


def cstr(b, o, limit=256):
    e = b.find(b"\0", o, o + limit)
    return b[o:e if e >= 0 else o + limit].decode("latin-1")


class Image:
    def __init__(self, data):
        self.d = data
        assert data[:4] == b"\x7fELF" and data[4] == 2 and data[5] == 2, "not ELF64 BE"
        self.entry = u64(data, 0x18)
        phoff, shoff = u64(data, 0x20), u64(data, 0x28)
        phentsize, phnum = u16(data, 0x36), u16(data, 0x38)
        shentsize, shnum, shstrndx = u16(data, 0x3A), u16(data, 0x3C), u16(data, 0x3E)
        self.machine = u16(data, 0x12)
        self.ph = []
        for i in range(phnum):
            o = phoff + i * phentsize
            t, flags, off, va, pa, fsz, msz, al = struct.unpack_from(">IIQQQQQQ", data, o)
            self.ph.append(dict(type=t, flags=flags, offset=off, vaddr=va, filesz=fsz, memsz=msz, align=al))
        self.sh = []
        if shoff and shnum:
            for i in range(shnum):
                o = shoff + i * shentsize
                name, t, flags, addr, off, size = struct.unpack_from(">IIQQQQ", data, o)
                self.sh.append(dict(name_off=name, type=t, flags=flags, addr=addr, offset=off, size=size))
            if shstrndx < len(self.sh):
                base = self.sh[shstrndx]["offset"]
                for s in self.sh:
                    s["name"] = cstr(data, base + s["name_off"])

    def read(self, va, n):
        for p in self.ph:
            if p["type"] == 1 and p["vaddr"] <= va and va + n <= p["vaddr"] + p["filesz"]:
                o = p["offset"] + va - p["vaddr"]
                return self.d[o:o + n]
        return None

    def r32(self, va):
        b = self.read(va, 4)
        return None if b is None else u32(b, 0)

    def str_at(self, va):
        for p in self.ph:
            if p["type"] == 1 and p["vaddr"] <= va < p["vaddr"] + p["filesz"]:
                return cstr(self.d, p["offset"] + va - p["vaddr"])
        return None

    def exec_ranges(self):
        return [(p["vaddr"], p["vaddr"] + p["memsz"]) for p in self.ph if p["type"] == 1 and p["flags"] & 1]


def parse_imports(img, start, end):
    libs = []
    va = start
    while va < end:
        hdr = img.read(va, 0x2C)
        size = hdr[0]
        if size == 0:
            break
        num_func, num_var = u16(hdr, 6), u16(hdr, 8)
        name = img.str_at(u32(hdr, 0x10)) or "?"
        nid_tab, stub_tab = u32(hdr, 0x14), u32(hdr, 0x18)
        funcs = []
        for i in range(num_func):
            funcs.append(dict(nid="0x%08x" % img.r32(nid_tab + 4 * i), stub="0x%x" % img.r32(stub_tab + 4 * i)))
        libs.append(dict(name=name, version=u16(hdr, 2), num_func=num_func, num_var=num_var, funcs=funcs))
        va += size
    return libs


def parse_exports(img, start, end):
    libs = []
    va = start
    while va < end:
        hdr = img.read(va, 0x1C)
        size = hdr[0]
        if size == 0:
            break
        num_func, num_var = u16(hdr, 6), u16(hdr, 8)
        name_va = u32(hdr, 0x10)
        libs.append(dict(name=(img.str_at(name_va) if name_va else "(main)"), num_func=num_func, num_var=num_var))
        va += size
    return libs


def find_opd(img):
    """PS3 .opd entries are 8 bytes: function address, TOC. Use the section if present,
    otherwise scan data segments for runs of (exec addr, shared toc) pairs."""
    sec = next((s for s in img.sh if s.get("name") == ".opd"), None)
    ex = img.exec_ranges()
    in_text = lambda a: any(lo <= a < hi for lo, hi in ex) and a % 4 == 0
    if sec:
        raw = img.read(sec["addr"], sec["size"])
        ents = [struct.unpack_from(">II", raw, i) for i in range(0, len(raw) - 7, 8)]
        return sec["addr"], ents, "section"
    best = (0, 0, [])
    for p in img.ph:
        if p["type"] != 1 or p["flags"] & 1:
            continue
        seg = img.d[p["offset"]:p["offset"] + p["filesz"]]
        i = 0
        while i + 8 <= len(seg):
            f, t = struct.unpack_from(">II", seg, i)
            if in_text(f) and t:
                j, run = i, []
                while j + 8 <= len(seg):
                    f2, t2 = struct.unpack_from(">II", seg, j)
                    if not (in_text(f2) and t2 == t):
                        break
                    run.append((f2, t2)); j += 8
                if len(run) > len(best[2]):
                    best = (p["vaddr"] + i, t, run)
                i = j if j > i else i + 8
            else:
                i += 8
    return best[0], best[2], "scan"


def find_spu_images(data):
    out, pos = [], 0
    while True:
        pos = data.find(b"\x7fELF\x01\x02\x01", pos)
        if pos < 0:
            break
        if u16(data, pos + 0x12) == SPU_MACHINE:
            phoff, shoff = u32(data, pos + 0x1C), u32(data, pos + 0x20)
            phnum, shnum, shentsize = u16(data, pos + 0x2C), u16(data, pos + 0x30), u16(data, pos + 0x2E)
            end = pos + 0x34
            for i in range(phnum):
                o = pos + phoff + i * 0x20
                end = max(end, pos + u32(data, o + 4) + u32(data, o + 0x10))
            if shoff and shnum:
                end = max(end, pos + shoff + shnum * shentsize)
            entry = u32(data, pos + 0x18)
            out.append(dict(file_offset=pos, size=end - pos, entry="0x%x" % entry, phnum=phnum))
        pos += 4
    return out


def main():
    path, out_dir = sys.argv[1], sys.argv[2]
    data = open(path, "rb").read()
    img = Image(data)
    os.makedirs(out_dir, exist_ok=True)
    rep = dict(file=path, size=len(data), sha256=hashlib.sha256(data).hexdigest(),
               crc32="0x%08x" % binascii.crc32(data), entry_opd="0x%x" % img.entry)
    ent = img.read(img.entry, 8)
    if ent:
        rep["entry_func"], rep["entry_toc"] = "0x%x" % u32(ent, 0), "0x%x" % u32(ent, 4)
    rep["segments"] = [dict(type=PT_NAMES.get(p["type"], hex(p["type"])), flags="%s%s%s" % (
        "R" if p["flags"] & 4 else "-", "W" if p["flags"] & 2 else "-", "X" if p["flags"] & 1 else "-"),
        vaddr="0x%x" % p["vaddr"], filesz=p["filesz"], memsz=p["memsz"]) for p in img.ph]
    rep["sections"] = [dict(name=s.get("name", ""), addr="0x%x" % s["addr"], size=s["size"]) for s in img.sh if s["size"]]

    pp = next((p for p in img.ph if p["type"] == 0x60000001), None)
    if pp:
        b = data[pp["offset"]:pp["offset"] + pp["filesz"]]
        rep["proc_param"] = dict(size=u32(b, 0), magic="0x%08x" % u32(b, 4), version="0x%x" % u32(b, 8),
                                 sdk_version="0x%08x" % u32(b, 12), primary_prio=u32(b, 16),
                                 primary_stacksize="0x%x" % u32(b, 20), malloc_pagesize="0x%x" % u32(b, 24),
                                 ppc_seg="0x%x" % u32(b, 28)) if len(b) >= 32 else None
    xp = next((p for p in img.ph if p["type"] == 0x60000002), None)
    if xp:
        b = data[xp["offset"]:xp["offset"] + xp["filesz"]]
        ls, le, ss, se = u32(b, 16), u32(b, 20), u32(b, 24), u32(b, 28)
        imports = parse_imports(img, ss, se)
        rep["exports"] = parse_exports(img, ls, le)
        rep["import_summary"] = sorted(((l["name"], l["num_func"], l["num_var"]) for l in imports), key=lambda x: -x[1])
        rep["import_func_total"] = sum(l["num_func"] for l in imports)
        json.dump(imports, open(os.path.join(out_dir, "imports.json"), "w"), indent=1)

    opd_va, opd, how = find_opd(img)
    funcs = sorted(set(f for f, _ in opd))
    rep["opd"] = dict(source=how, addr="0x%x" % opd_va, entries=len(opd), unique_funcs=len(funcs),
                      toc=("0x%x" % opd[0][1]) if opd else None)
    with open(os.path.join(out_dir, "opd_functions.txt"), "w") as f:
        f.writelines("0x%08x\n" % a for a in funcs)
    rep["text_bytes"] = sum(hi - lo for lo, hi in img.exec_ranges())

    spu = find_spu_images(data)
    sdir = os.path.join(out_dir, "spu")
    os.makedirs(sdir, exist_ok=True)
    for i, s in enumerate(spu):
        blob = data[s["file_offset"]:s["file_offset"] + s["size"]]
        s["sha256"] = hashlib.sha256(blob).hexdigest()[:16]
        s["file"] = "spu_%03d_%08x.elf" % (i, s["file_offset"])
        open(os.path.join(sdir, s["file"]), "wb").write(blob)
    rep["spu_images"] = dict(count=len(spu), total_bytes=sum(s["size"] for s in spu), images=spu)

    json.dump(rep, open(os.path.join(out_dir, "survey.json"), "w"), indent=1)
    short = {k: v for k, v in rep.items() if k not in ("spu_images",)}
    short["spu_images"] = dict(count=len(spu), total_bytes=rep["spu_images"]["total_bytes"])
    print(json.dumps(short, indent=1))


if __name__ == "__main__":
    main()
