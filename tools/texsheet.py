#!/usr/bin/env python3
# Contact sheet of dumped textures (GT6_BTN_DUMP files): decodes the top mip of A8R8G8B8 / DXT formats and
# writes a BMP, plus an index of what sits where.
# usage: texsheet.py <dump folder> <out.bmp> [max size]
import glob, os, re, struct, sys

def expand565(c):
    r, g, b = (c >> 11) & 31, (c >> 5) & 63, c & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))

def dxt_block(d, o, fmt):
    """One 4x4 block as 16 RGBA tuples. fmt: 0x86 DXT1, 0x87 DXT3, 0x88 DXT5."""
    alpha = [255] * 16
    if fmt == 0x87:
        bits = int.from_bytes(d[o:o + 8], 'little')
        alpha = [((bits >> (4 * i)) & 15) * 17 for i in range(16)]
        o += 8
    elif fmt == 0x88:
        a0, a1 = d[o], d[o + 1]
        bits = int.from_bytes(d[o + 2:o + 8], 'little')
        tab = [a0, a1] + ([((6 - i) * a0 + (i + 1) * a1) // 7 for i in range(6)] if a0 > a1 else [((4 - i) * a0 + (i + 1) * a1) // 5 for i in range(4)] + [0, 255])
        alpha = [tab[(bits >> (3 * i)) & 7] for i in range(16)]
        o += 8
    c0, c1 = struct.unpack('<HH', d[o:o + 4])
    bits = struct.unpack('<I', d[o + 4:o + 8])[0]
    p0, p1 = expand565(c0), expand565(c1)
    if c0 > c1 or fmt != 0x86:
        pal = [p0, p1, tuple((2 * a + b) // 3 for a, b in zip(p0, p1)), tuple((a + 2 * b) // 3 for a, b in zip(p0, p1))]
    else:
        pal = [p0, p1, tuple((a + b) // 2 for a, b in zip(p0, p1)), (0, 0, 0)]
    out = []
    for i in range(16):
        k = (bits >> (2 * i)) & 3
        a = alpha[i]
        if fmt == 0x86 and c0 <= c1 and k == 3:
            a = 0
        out.append(pal[k] + (a,))
    return out

def decode(path, w, h, fmt, pitch):
    d = open(path, 'rb').read()
    px = [(0, 0, 0, 0)] * (w * h)
    if fmt in (0x86, 0x87, 0x88):
        size = 8 if fmt == 0x86 else 16
        o = 0
        for by in range((h + 3) // 4):
            for bx in range((w + 3) // 4):
                if o + size > len(d): return px
                b = dxt_block(d, o, fmt)
                o += size
                for y in range(4):
                    for x in range(4):
                        X, Y = bx * 4 + x, by * 4 + y
                        if X < w and Y < h: px[Y * w + X] = b[y * 4 + x]
        return px
    if fmt == 0x85:  # A8R8G8B8, stored big-endian; swizzled when there's no pitch
        def morton(x, y):
            r = 0; b = 0; xb = 0; yb = 0; lw = w; lh = h
            while lw > 1 or lh > 1:
                if lw > 1:
                    r |= ((x >> xb) & 1) << b; b += 1; xb += 1; lw >>= 1
                if lh > 1:
                    r |= ((y >> yb) & 1) << b; b += 1; yb += 1; lh >>= 1
            return r
        for y in range(h):
            for x in range(w):
                o = (y * pitch + x * 4) if pitch else morton(x, y) * 4
                if o + 4 <= len(d):
                    a, r, g, b = d[o:o + 4]
                    px[y * w + x] = (r, g, b, a)
    return px

def bmp(path, w, h, rows):
    pad = b'\0' * ((4 - w * 3 % 4) % 4)
    size = (w * 3 + len(pad)) * h
    with open(path, 'wb') as f:
        f.write(b'BM' + struct.pack('<IHHI', 54 + size, 0, 0, 54) + struct.pack('<IiiHHIIiiII', 40, w, -h, 1, 24, 0, size, 2835, 2835, 0, 0))
        for r in rows:
            b = bytearray(r)
            b[0::3], b[2::3] = r[2::3], r[0::3]
            f.write(bytes(b) + pad)

folder, out = sys.argv[1], sys.argv[2]
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 64
items = []
for f in sorted(glob.glob(os.path.join(folder, '*.bin'))):
    m = re.match(r'([0-9a-f]{16})_(\d+)x(\d+)_f([0-9a-f]+)_m(\d+)_p(\d+)\.bin', os.path.basename(f))
    h, w, ht, fmt, mips, pitch = m.group(1), int(m.group(2)), int(m.group(3)), int(m.group(4), 16), int(m.group(5)), int(m.group(6))
    if w < 20 or ht < 20 or w > limit or ht > limit or fmt not in (0x85, 0x86, 0x87, 0x88): continue
    items.append((f, h, w, ht, fmt, mips, pitch))
cell, scale = limit + 8, 2
cols = 16
rows_n = (len(items) + cols - 1) // cols
W, H = cols * cell * scale, rows_n * cell * scale
canvas = [bytearray([70, 70, 90] * W) for _ in range(H)]
index = []
for i, (f, h, w, ht, fmt, mips, pitch) in enumerate(items):
    px = decode(f, w, ht, fmt, pitch)
    cx, cy = (i % cols) * cell * scale + 4, (i // cols) * cell * scale + 4
    for y in range(ht):
        for x in range(w):
            r, g, b, a = px[y * w + x]
            r, g, b = [(c * a + bg * (255 - a)) // 255 for c, bg in zip((r, g, b), (70, 70, 90))]
            for sy in range(scale):
                row = canvas[cy + y * scale + sy]
                for sx in range(scale):
                    o = (cx + x * scale + sx) * 3
                    row[o:o + 3] = bytes((r, g, b))
    index.append(f'r{i // cols} c{i % cols}: {h} {w}x{ht} f{fmt:02x} m{mips} p{pitch}')
bmp(out, W, H, canvas)
open(out + '.txt', 'w').write('\n'.join(index))
print(len(items), 'textures,', W, 'x', H)
