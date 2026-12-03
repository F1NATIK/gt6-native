"""Relocate a decrypted PS3 PRX (firmware .sprx -> .prx/.elf) at a fixed base address.

Writes <out>.bin (flat image starting at the base) and <out>.json (segments, TOC, imports,
exports, module_start/stop) for the translator and the runtime loader.

usage: prx.py <decrypted prx> <base hex> <out prefix>
"""
import json
import struct
import sys

R_PPC64_ADDR32, R_PPC64_ADDR16_LO, R_PPC64_ADDR16_HI, R_PPC64_ADDR16_HA = 1, 4, 5, 6
R_PPC64_REL24, R_PPC64_REL14, R_PPC64_ADDR64, R_PPC64_REL64 = 10, 11, 38, 44
R_PPC64_ADDR16_LO_DS = 57
R_PPC64_REL32, R_PPC64_ADDR16_HIGHER, R_PPC64_ADDR16_HIGHEST = 26, 39, 41


def be16(d, o): return struct.unpack_from(">H", d, o)[0]
def be32(d, o): return struct.unpack_from(">I", d, o)[0]
def be64(d, o): return struct.unpack_from(">Q", d, o)[0]


def main():
    path, base, out = sys.argv[1], int(sys.argv[2], 16), sys.argv[3]
    d = open(path, "rb").read()
    assert d[:4] == b"\x7fELF" and d[4] == 2 and d[5] == 2, "not a decrypted ELF64 BE PRX"
    etype = be16(d, 0x10)
    phoff, phnum = be64(d, 0x20), be16(d, 0x38)
    phs = []
    for i in range(phnum):
        t, fl, off, va, pa, fsz, msz, al = struct.unpack_from(">IIQQQQQQ", d, phoff + i * 56)
        phs.append(dict(type=t, flags=fl, offset=off, vaddr=va, paddr=pa, filesz=fsz, memsz=msz, align=al))
    loads = [p for p in phs if p["type"] == 1]
    # place each loadable segment at base + its vaddr (keeps the module's own layout)
    seg_base = []
    end = base
    for p in loads:
        a = base + p["vaddr"]
        seg_base.append(a)
        end = max(end, a + p["memsz"])
    size = (end - base + 0xFFFF) & ~0xFFFF
    img = bytearray(size)
    for p, a in zip(loads, seg_base):
        img[a - base:a - base + p["filesz"]] = d[p["offset"]:p["offset"] + p["filesz"]]

    def w32(addr, v):
        struct.pack_into(">I", img, addr - base, v & 0xFFFFFFFF)

    def w16(addr, v):
        struct.pack_into(">H", img, addr - base, v & 0xFFFF)

    def r32(addr):
        return struct.unpack_from(">I", img, addr - base)[0]

    nrel = 0
    for p in phs:
        if p["type"] != 0x700000A4:
            continue
        for o in range(p["offset"], p["offset"] + p["filesz"], 24):
            off, unk, iv, ia, rtype, ptr = struct.unpack_from(">QHBBIQ", d, o)
            raddr = seg_base[ia] + off
            rdata = (seg_base[iv] + ptr) if iv != 0xFF else ptr
            if rtype == R_PPC64_ADDR32:
                w32(raddr, rdata)
            elif rtype == R_PPC64_ADDR16_LO:
                w16(raddr, rdata)
            elif rtype == R_PPC64_ADDR16_HI:
                w16(raddr, rdata >> 16)
            elif rtype == R_PPC64_ADDR16_HA:
                w16(raddr, (rdata >> 16) + (1 if rdata & 0x8000 else 0))
            elif rtype == R_PPC64_ADDR16_LO_DS:
                old = struct.unpack_from(">H", img, raddr - base)[0]
                w16(raddr, (old & 3) | (rdata & 0xFFFC))
            elif rtype == R_PPC64_REL24:
                v = r32(raddr)
                w32(raddr, (v & 0xFC000003) | ((rdata - raddr) & 0x03FFFFFC))
            elif rtype == R_PPC64_REL14:
                v = r32(raddr)
                w32(raddr, (v & 0xFFFF0003) | ((rdata - raddr) & 0xFFFC))
            elif rtype == R_PPC64_ADDR64:
                struct.pack_into(">Q", img, raddr - base, rdata)
            elif rtype == R_PPC64_REL64:
                struct.pack_into(">Q", img, raddr - base, (rdata - raddr) & 0xFFFFFFFFFFFFFFFF)
            elif rtype == R_PPC64_REL32:
                w32(raddr, rdata - raddr)
            elif rtype == 0:
                pass
            else:
                raise SystemExit("unhandled relocation type %d at %x" % (rtype, raddr))
            nrel += 1

    # module info: seg0 base + paddr - offset
    mi = seg_base[0] + loads[0]["paddr"] - loads[0]["offset"]
    rd = lambda a, n: bytes(img[a - base:a - base + n])
    name = rd(mi + 4, 28).split(b"\0")[0].decode()
    toc = r32(mi + 0x20)
    ent_s, ent_e, stub_s, stub_e = r32(mi + 0x24), r32(mi + 0x28), r32(mi + 0x2C), r32(mi + 0x30)

    def cstr(a):
        s = bytearray()
        while img[a - base]:
            s.append(img[a - base])
            a += 1
        return s.decode("latin-1")

    exports = []
    a = ent_s
    while a < ent_e:
        sz = img[a - base]
        if not sz:
            break
        nfunc, nvar = struct.unpack_from(">HH", img, a - base + 6)
        name_p, nid_p, addr_p = struct.unpack_from(">III", img, a - base + 0x10)
        lib = cstr(name_p) if name_p else ""
        for i in range(nfunc + nvar):
            exports.append(dict(lib=lib, nid="0x%08x" % r32(nid_p + 4 * i), addr="0x%x" % r32(addr_p + 4 * i),
                                var=i >= nfunc))
        a += sz
    imports = []
    a = stub_s
    while a < stub_e:
        sz = img[a - base]
        if not sz:
            break
        nfunc = struct.unpack_from(">H", img, a - base + 6)[0]
        name_p, nid_p, stub_p = struct.unpack_from(">III", img, a - base + 0x10)
        lib = cstr(name_p)
        funcs = [dict(nid="0x%08x" % r32(nid_p + 4 * i), stub="0x%x" % r32(stub_p + 4 * i)) for i in range(nfunc)]
        imports.append(dict(name=lib, num_func=nfunc, funcs=funcs))
        a += sz

    open(out + ".bin", "wb").write(img)
    meta = dict(name=name, base=base, size=size, toc=toc, module_info=mi, elf_type=etype,
                segments=[dict(addr=a, size=p["memsz"], filesz=p["filesz"], flags=p["flags"]) for p, a in zip(loads, seg_base)],
                exports=exports, imports=imports, relocations=nrel)
    json.dump(meta, open(out + ".json", "w"), indent=1)
    print("%s: base %08x size %x toc %08x, %d relocations, %d exports, %d import libs" %
          (name, base, size, toc, nrel, len(exports), len(imports)))
    for e in exports[:8]:
        print("  export", e)


if __name__ == "__main__":
    main()
