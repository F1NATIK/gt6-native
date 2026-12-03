import struct, glob, os, math, sys
d = r"C:\GT6 RECOMP-tpe\scratch\crsdump"
out = sys.argv[1] if len(sys.argv) > 1 else None
ok = 0
def lists(b):
    # every (recsize 8, count) header at an even offset from 0x80 whose points are smooth
    o = 0x80
    while o + 4 <= len(b):
        rs, cnt = struct.unpack(">HH", b[o:o + 4])
        if rs == 8 and 20 <= cnt and o + 4 + cnt * 8 <= len(b):
            pts = [struct.unpack(">hhhh", b[o + 4 + 8 * i:o + 12 + 8 * i]) for i in range(cnt)]
            pts = [(x / 4, y / 4, z / 4) for x, y, z, f in pts]
            steps = [math.dist(pts[i][::2], pts[i + 1][::2]) for i in range(cnt - 1)]
            if max(steps) < 40:
                yield o, pts, sum(steps), math.dist(pts[0][::2], pts[-1][::2])
                o += 4 + cnt * 8
                continue
        o += 2
for f in sorted(glob.glob(d + r"\crs_c*.map")):
    b = open(f, "rb").read()
    name = os.path.basename(f)[4:-4]
    if b[:4] != b"MMAP":
        continue
    found = list(lists(b))
    if not found:
        print(name, "none"); continue
    # the longest closed list is the track
    found.sort(key=lambda t: (t[3] < 30, t[2]), reverse=True)
    o, pts, length, close = found[0]
    ok += 1
    print(name, "lists %d  used @%x pts %d len %.0f close %.1f" % (len(found), o, len(pts), length, close))
    if out and length > 300:
        n = len(pts) | (0x80000000 if close > 30 else 0)
        with open(os.path.join(out, name + ".map"), "wb") as w:
            w.write(struct.pack("<I", n))
            for x, y, z in pts: w.write(struct.pack("<ff", x, z))
print("ok", ok)
