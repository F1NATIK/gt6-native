"""List an ISO9660 image (PS3 disc) and check whether file data is readable (decrypted).

usage: iso_ls.py <iso> [max depth]
"""
import struct
import sys

SECTOR = 2048


def read(f, lba, n=SECTOR):
    f.seek(lba * SECTOR)
    return f.read(n)


def entries(f, lba, size):
    data = read(f, lba, size)
    i = 0
    while i < len(data):
        ln = data[i]
        if ln == 0:
            i = (i // SECTOR + 1) * SECTOR
            continue
        ext = struct.unpack_from("<I", data, i + 2)[0]
        sz = struct.unpack_from("<I", data, i + 10)[0]
        flags = data[i + 25]
        nl = data[i + 32]
        name = data[i + 33:i + 33 + nl]
        i += ln
        if name in (b"\0", b"\1"):
            continue
        yield name.decode("latin-1").split(";")[0], ext, sz, flags


def walk(f, lba, size, path, depth, maxd, out):
    for name, ext, sz, flags in entries(f, lba, size):
        p = path + "/" + name
        if flags & 2:
            out.append((p + "/", ext, sz))
            if depth < maxd:
                walk(f, ext, sz, p, depth + 1, maxd, out)
        else:
            out.append((p, ext, sz))


def main():
    iso = sys.argv[1]
    maxd = int(sys.argv[2]) if len(sys.argv) > 2 else 2
    f = open(iso, "rb")
    pvd = read(f, 16)
    print("PVD:", pvd[1:6], "volume:", pvd[40:72].decode("latin-1").strip())
    root = pvd[156:156 + 34]
    rlba, rsz = struct.unpack_from("<I", root, 2)[0], struct.unpack_from("<I", root, 10)[0]
    out = []
    walk(f, rlba, rsz, "", 0, maxd, out)
    for p, ext, sz in out[:80]:
        print("%-60s lba=%-9d size=%d" % (p, ext, sz))
    print("entries:", len(out))
    for p, ext, sz in out:
        if p.endswith("PARAM.SFO"):
            d = read(f, ext, 16)
            print("PARAM.SFO head:", d[:8], "(\\0PSF means decrypted/readable)")
    hdr = read(f, 0, 16)
    print("sector 0:", hdr.hex())


if __name__ == "__main__":
    main()
