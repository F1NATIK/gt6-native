#!/usr/bin/env python3
# Draws the Xbox button icons (simple shapes and stroke letters, no outside art) at the size and in the format of
# GT6's own icons, and writes runtime/core/btnicons_art.inc plus a preview BMP.
# usage: make_btnicons.py <folder holding runtime\core> <preview.bmp>
# hash: fnv64 of the game's own icon as it reaches the GPU (GT6_BTN_DUMP names the files by it). 0: not seen yet,
# so the icon is drawn but not swapped.
import math, os, struct, sys

# Disc and pill as measured from ps_cross_bk.dds and ps_l1_bk.dds, tinted disc from ps_circle.dds
INK = (221, 221, 221)
FACE = (27, 27, 27)
GREEN, RED, BLUE, YELLOW = (92, 196, 72), (230, 70, 60), (84, 150, 240), (240, 204, 56)

SETS = ['ps4', 'ps5', 'xbox', 'plain_xbox', 'plain_nintendo']  # the same order as the SET_ names in btnicons.cpp

# Each game icon: shape, size, hash, then per set (label, colour); a set that isn't listed keeps the game's icon.
# 'tint' discs are white and tinted by the game, so the letter is a hole and has no colour.
def faces(xbox, colour, nintendo):
    return {'xbox': (xbox, colour), 'plain_xbox': (xbox, INK), 'plain_nintendo': (nintendo, INK)}

def bars(xbox, nintendo):
    return {'xbox': (xbox, INK), 'plain_xbox': (xbox, INK), 'plain_nintendo': (nintendo, INK)}

ICONS = [
    ('cross_bk', 'disc', (36, 36), 0x58d08129ea12c72b, faces('A', GREEN, 'B')),
    ('circle_bk', 'disc', (36, 36), 0x72c92f570692f917, faces('B', RED, 'A')),
    ('square_bk', 'disc', (36, 36), 0x937e32c0abfefede, faces('X', BLUE, 'Y')),
    ('triangle_bk', 'disc', (36, 36), 0xea87546e3a67a158, faces('Y', YELLOW, 'X')),
    ('l1_bk', 'pill', (44, 36), 0x2d88c895b6dac485, bars('LB', 'L')),
    ('r1_bk', 'pill', (44, 36), 0xfff6b3f22ff78f63, bars('RB', 'R')),
    ('l2_bk', 'pill', (44, 36), 0, bars('LT', 'ZL')),
    ('r2_bk', 'pill', (44, 36), 0, bars('RT', 'ZR')),
    ('select_bk', 'pill', (80, 36), 0x5df0a1be7f278e71,
     {'ps4': ('SHARE', INK), 'ps5': ('CREATE', INK), 'xbox': ('VIEW', INK), 'plain_xbox': ('-', INK), 'plain_nintendo': ('-', INK)}),
    ('circle', 'tint', (36, 36), 0xab05c99ef49648b5, {'xbox': ('B', None), 'plain_xbox': ('B', None), 'plain_nintendo': ('A', None)}),
    ('cross', 'tint', (36, 36), 0x0ad5b3fc74ab2f75, {'xbox': ('A', None), 'plain_xbox': ('A', None), 'plain_nintendo': ('B', None)}),
    # the race's own smaller ones: the Accelerate hint at the start, and a shoulder button
    ('race_cross', 'disc', (32, 32), 0xfd6bf94c1de969ff, faces('A', GREEN, 'B')),
    ('race_r1', 'pill', (48, 32), 0x54a81ed6c4482a89, bars('RB', 'R')),
]

# Stroke letters in a box 0..1 wide, 0..1 high (y down): lists of polylines.
def arc(cx, cy, rx, ry, a0, a1, n=10):
    return [(cx + rx * math.cos(math.radians(a0 + (a1 - a0) * i / n)), cy + ry * math.sin(math.radians(a0 + (a1 - a0) * i / n))) for i in range(n + 1)]

LETTERS = {
    'A': (0.92, [[(0, 1), (0.5, 0), (1, 1)], [(0.2, 0.64), (0.8, 0.64)]]),
    'B': (0.72, [[(0, 0), (0, 1)], [(0, 0)] + arc(0.56, 0.25, 0.44, 0.25, -90, 90) + [(0, 0.5)], [(0, 0.5)] + arc(0.52, 0.75, 0.48, 0.25, -90, 90) + [(0, 1)]]),
    'X': (0.86, [[(0, 0), (1, 1)], [(1, 0), (0, 1)]]),
    'Y': (0.86, [[(0, 0), (0.5, 0.52), (1, 0)], [(0.5, 0.52), (0.5, 1)]]),
    'L': (0.6, [[(0, 0), (0, 1), (1, 1)]]),
    'R': (0.72, [[(0, 0), (0, 1)], [(0, 0)] + arc(0.54, 0.27, 0.46, 0.27, -90, 90) + [(0, 0.54)], [(0.46, 0.54), (1, 1)]]),
    'T': (0.72, [[(0, 0), (1, 0)], [(0.5, 0), (0.5, 1)]]),
    'V': (0.8, [[(0, 0), (0.5, 1), (1, 0)]]),
    'I': (0.0, [[(0, 0), (0, 1)]]),
    'E': (0.6, [[(1, 0), (0, 0), (0, 1), (1, 1)], [(0, 0.5), (0.86, 0.5)]]),
    'W': (1.14, [[(0, 0), (0.25, 1), (0.5, 0.2), (0.75, 1), (1, 0)]]),
    'Z': (0.72, [[(0, 0), (1, 0), (0, 1), (1, 1)]]),
    'S': (0.68, [arc(0.5, 0.25, 0.5, 0.25, -30, -270) + arc(0.5, 0.75, 0.5, 0.25, -90, 150)]),
    'H': (0.72, [[(0, 0), (0, 1)], [(1, 0), (1, 1)], [(0, 0.5), (1, 0.5)]]),
    'C': (0.72, [arc(0.55, 0.5, 0.55, 0.5, -50, -310, 16)]),
    '-': (0.9, [[(0, 0.5), (1, 0.5)]]),
    '+': (1.0, [[(0, 0.5), (1, 0.5)], [(0.5, 0), (0.5, 1)]]),
    'M': (0.86, [[(0, 1), (0, 0), (0.5, 0.7), (1, 0), (1, 1)]]),
    'N': (0.72, [[(0, 1), (0, 0), (1, 1), (1, 0)]]),
    'O': (0.78, [arc(0.5, 0.5, 0.5, 0.5, 0, 360, 20)]),
    'P': (0.66, [[(0, 1), (0, 0)] + arc(0.56, 0.28, 0.44, 0.28, -90, 90) + [(0, 0.56)]]),
    'U': (0.72, [[(0, 0), (0, 0.66)] + arc(0.5, 0.66, 0.5, 0.34, 180, 0) + [(1, 0)]]),
}

# The Start ribbon at the top right of the menus (/image/gt6/home/icon/start.dds, 80x92, uncompressed): it has more to
# it than the other icons, so only its word changes, at run time (btnicons.cpp). A coverage mask per set, placed at
# RIBBON_X, RIBBON_Y; the set that isn't here is PS3, whose ribbon already says START.
RIBBON_HASH = 0xe400d715af3166aa
RIBBON_X, RIBBON_Y, RIBBON_W, RIBBON_H = 2, 34, 76, 16
RIBBON_INK = (0x16, 0x17, 0x2a)  # B G R, as the word is on the game's ribbon
RIBBON = {'ps4': 'OPTIONS', 'ps5': 'OPTIONS', 'xbox': 'MENU', 'plain_xbox': '+', 'plain_nintendo': '+'}

def ribbon_mask(label):
    height = 12.0 if label == '+' else 10.0
    segs = text_segments(label, RIBBON_W / 2, RIBBON_H / 2, height, 3.2)
    SS, mask = 4, []
    for y in range(RIBBON_H):
        for x in range(RIBBON_W):
            hits = sum(any(seg_dist(x + (sx + 0.5) / SS, y + (sy + 0.5) / SS, a, b) <= 1.05 for a, b in segs) for sy in range(SS) for sx in range(SS))
            mask.append(hits * 255 // (SS * SS))
    return mask

# The button drawn on the ribbon in place of the game's arrow: B G R A, placed at BADGE_X, BADGE_Y.
BADGE_X, BADGE_Y, BADGE_W, BADGE_H = 14, 52, 52, 32
BADGE_FACE, BADGE_LINE = (0x2a, 0x2a, 0x2c), (0xe0, 0xe0, 0xe0)
BADGES = {'ps4': 'options', 'ps5': 'options', 'xbox': 'menu', 'plain_xbox': 'plus', 'plain_nintendo': 'plus'}

def badge_art(kind):
    cx, cy = BADGE_W / 2, BADGE_H / 2
    if kind == 'options':  # a small pill with three short lines
        lines = [((cx - 7, cy + d), (cx + 7, cy + d)) for d in (-5, 0, 5)]
    elif kind == 'menu':  # round, three lines
        lines = [((cx - 6.5, cy + d), (cx + 6.5, cy + d)) for d in (-5, 0, 5)]
    else:  # round, a plus
        lines = [((cx - 7, cy), (cx + 7, cy)), ((cx, cy - 7), (cx, cy + 7))]
    width = 1.2 if kind != 'plus' else 1.6
    SS, art = 4, bytearray()
    for y in range(BADGE_H):
        for x in range(BADGE_W):
            total, cover = [0, 0, 0], 0
            for sy in range(SS):
                for sx in range(SS):
                    fx, fy = x + (sx + 0.5) / SS, y + (sy + 0.5) / SS
                    d = rrect_dist(fx, fy, cx - 20, cy - 11, cx + 20, cy + 11, 11) if kind == 'options' else math.hypot(fx - cx, fy - cy) - 13
                    if d <= 0:
                        c = BADGE_LINE if any(seg_dist(fx, fy, a, b) <= width for a, b in lines) else BADGE_FACE
                        for i in range(3):
                            total[i] += c[i]
                        cover += 1
            art += bytes(t // cover if cover else 0 for t in total) + bytes((cover * 255 // (SS * SS),))
    return bytes(art)

# The same steps as btnicons.cpp, on a dump of the ribbon, for the preview.
def ribbon_apply(data, mask, badge):
    d = bytearray(data)
    for y in range(RIBBON_H):
        for x in range(RIBBON_W):
            row = (RIBBON_Y + y) * 80
            o, src = (row + RIBBON_X + x) * 4, (row + 2 + x % 6) * 4
            c = mask[y * RIBBON_W + x]
            for i in range(3):
                d[o + i] = (d[src + i] * (255 - c) + RIBBON_INK[i] * c) // 255
    for y in range(BADGE_H):
        for x in range(BADGE_W):
            row = (BADGE_Y + y) * 80
            o, src, b = (row + BADGE_X + x) * 4, (row + 2 + x % 6) * 4, (y * BADGE_W + x) * 4
            for i in range(3):
                d[o + i] = (d[src + i] * (255 - badge[b + 3]) + badge[b + i] * badge[b + 3]) // 255
    return d

def seg_dist(px, py, a, b):
    dx, dy = b[0] - a[0], b[1] - a[1]
    t = max(0.0, min(1.0, ((px - a[0]) * dx + (py - a[1]) * dy) / (dx * dx + dy * dy or 1)))
    return math.hypot(px - a[0] - t * dx, py - a[1] - t * dy)

def text_segments(label, cx, cy, height, gap):
    total = sum(LETTERS[c][0] * height for c in label) + gap * (len(label) - 1)
    x = cx - total / 2
    segs = []
    for c in label:
        w, lines = LETTERS[c]
        for line in lines:
            pts = [(x + p[0] * w * height, cy - height / 2 + p[1] * height) for p in line]
            segs += list(zip(pts, pts[1:]))
        x += w * height + gap
    return segs

def rrect_dist(px, py, x0, y0, x1, y1, r):
    qx = abs(px - (x0 + x1) / 2) - ((x1 - x0) / 2 - r)
    qy = abs(py - (y0 + y1) / 2) - ((y1 - y0) / 2 - r)
    return math.hypot(max(qx, 0), max(qy, 0)) + min(max(qx, qy), 0) - r

def render(style, size, label, colour):
    w, h = size
    stroke = 1.45
    height = (13.0 if style == 'pill' else 14.5) * h / 36
    gap = 5.2 if style == 'pill' else 0
    if style == 'pill' and len(label) == 4:
        height = 12.0
    elif style == 'pill' and len(label) > 4:  # SHARE, CREATE: thinner to fit and stay open
        stroke, height, gap = 1.2, 11.0, 3.8
    segs = text_segments(label, w / 2, h / 2, height, gap)
    SS = 4
    px = []
    for y in range(h):
        for x in range(w):
            total = [0.0, 0.0, 0.0, 0.0]
            for sy in range(SS):
                for sx in range(SS):
                    fx, fy = x + (sx + 0.5) / SS, y + (sy + 0.5) / SS
                    ink = any(seg_dist(fx, fy, a, b) <= stroke for a, b in segs)
                    if style == 'tint':
                        d = math.hypot(fx - 18, fy - 18.5) - 15
                        c, a = (255, 255, 255), (0 if ink else 191) if d <= 0 else 0
                    else:
                        d = math.hypot(fx - w / 2, fy - h / 2) - (w / 2 - 1) if style == 'disc' else rrect_dist(fx, fy, 2, 3, w - 2, h - 3, 4)
                        if d > 0:
                            c, a = (0, 0, 0), 0
                        elif d > -1.9:
                            c, a = (0, 0, 0), 191
                        elif ink:
                            c, a = colour, 255
                        else:
                            c, a = FACE, 255
                    for i in range(3):
                        total[i] += c[i] * a
                    total[3] += a
            a = total[3] / (SS * SS)
            c = [round(total[i] / total[3]) if total[3] else 0 for i in range(3)]
            px.append((c[0], c[1], c[2], round(a)))
    return px

def to565(c):
    return ((c[0] * 31 + 127) // 255) << 11 | ((c[1] * 63 + 127) // 255) << 5 | ((c[2] * 31 + 127) // 255)

def from565(v):
    r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))

def dxt5_block(block):
    alphas = [p[3] for p in block]
    a0, a1 = max(alphas), min(alphas)
    if a0 == a1:
        abits = 0  # one value: index 0 everywhere
    else:
        tab = [a0, a1] + [((6 - i) * a0 + (i + 1) * a1) // 7 for i in range(6)]
        abits = 0
        for i, a in enumerate(alphas):
            k = min(range(8), key=lambda n: abs(tab[n] - a))
            abits |= k << (3 * i)
    # colour: the ends of the visible pixels along their widest channel mix
    vis = [p[:3] for p in block if p[3] > 0] or [(0, 0, 0)]
    lo = [min(v[i] for v in vis) for i in range(3)]
    hi = [max(v[i] for v in vis) for i in range(3)]
    axis = [hi[i] - lo[i] for i in range(3)]
    proj = lambda v: sum(v[i] * axis[i] for i in range(3))
    c0, c1 = to565(max(vis, key=proj)), to565(min(vis, key=proj))
    if c0 < c1:
        c0, c1 = c1, c0
    p0, p1 = from565(c0), from565(c1)
    pal = [p0, p1, tuple((2 * a + b) // 3 for a, b in zip(p0, p1)), tuple((a + 2 * b) // 3 for a, b in zip(p0, p1))]
    cbits = 0
    for i, p in enumerate(block):
        k = min(range(4), key=lambda n: sum((pal[n][j] - p[j]) ** 2 for j in range(3)))
        cbits |= k << (2 * i)
    return bytes((a0, a1)) + abits.to_bytes(6, 'little') + struct.pack('<HHI', c0, c1, cbits)

def dxt5(px, w, h):
    out = bytearray()
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            out += dxt5_block([px[(by + y) * w + bx + x] for y in range(4) for x in range(4)])
    return bytes(out)

def bmp(path, w, h, rows):
    pad = b'\0' * ((4 - w * 3 % 4) % 4)
    size = (w * 3 + len(pad)) * h
    with open(path, 'wb') as f:
        f.write(b'BM' + struct.pack('<IHHI', 54 + size, 0, 0, 54) + struct.pack('<IiiHHIIiiII', 40, w, -h, 1, 24, 0, size, 2835, 2835, 0, 0))
        for r in rows:
            b = bytearray(r)
            b[0::3], b[2::3] = r[2::3], r[0::3]
            f.write(bytes(b) + pad)

root, preview = sys.argv[1], sys.argv[2]
lines = ['// Made by tools/make_btnicons.py: button icons for other controllers, DXT5, one table row per game icon.', '']
rows = []
arts = {}  # the same picture in several sets is stored once
for name, shape, size, hash_, sets in ICONS:
    column = []
    for s in SETS:
        if s not in sets:
            column.append('nullptr')
            continue
        label, colour = sets[s]
        key = (shape, size, label, colour)
        if key not in arts:
            ident = f'art_{len(arts)}'
            arts[key] = ident
            data = dxt5(render(shape, size, label, colour), *size)
            lines.append(f'static const u8 {ident}[{len(data)}] = {{  // {name}: {label}')
            for i in range(0, len(data), 32):
                lines.append('    ' + ','.join(str(b) for b in data[i:i + 32]) + ',')
            lines.append('};')
        column.append(arts[key])
    n = (size[0] // 4) * (size[1] // 4) * 16
    rows.append(f'    {{{size[0]}, {size[1]}, 0x{hash_:016x}ull, {n}, {{{", ".join(column)}}}}},  // {name}')
    print(f'{name}: {size[0]}x{size[1]}', 'hash ' + format(hash_, '016x') if hash_ else 'hash not seen yet')
lines += ['', 'static const Icon ICONS[] = {'] + rows + ['};', '']
words = {}
for label in sorted(set(RIBBON.values())):
    words[label] = f'word_{len(words)}'
    mask = ribbon_mask(label)
    lines.append(f'static const u8 {words[label]}[{len(mask)}] = {{  // {label}')
    for i in range(0, len(mask), RIBBON_W):
        lines.append('    ' + ','.join(str(b) for b in mask[i:i + RIBBON_W]) + ',')
    lines.append('};')
lines += ['', f'static const u64 RIBBON_HASH = 0x{RIBBON_HASH:016x}ull;',
          f'static const int RIBBON_X = {RIBBON_X}, RIBBON_Y = {RIBBON_Y}, RIBBON_W = {RIBBON_W}, RIBBON_H = {RIBBON_H};',
          f'static const u8 RIBBON_INK[3] = {{{RIBBON_INK[0]}, {RIBBON_INK[1]}, {RIBBON_INK[2]}}};  // B G R',
          'static const u8* const RIBBON_WORDS[SET_COUNT] = {' + ', '.join(words[RIBBON[s]] for s in SETS) + '};', '']
for kind in sorted(set(BADGES.values())):
    art = badge_art(kind)
    lines.append(f'static const u8 badge_{kind}[{len(art)}] = {{')
    for i in range(0, len(art), BADGE_W * 4):
        lines.append('    ' + ','.join(str(b) for b in art[i:i + BADGE_W * 4]) + ',')
    lines.append('};')
lines += ['', f'static const int BADGE_X = {BADGE_X}, BADGE_Y = {BADGE_Y}, BADGE_W = {BADGE_W}, BADGE_H = {BADGE_H};',
          'static const u8* const RIBBON_BADGES[SET_COUNT] = {' + ', '.join('badge_' + BADGES[s] for s in SETS) + '};', '']
with open(os.path.join(root, 'runtime', 'core', 'btnicons_art.inc'), 'w', newline='\n') as f:
    f.write('\n'.join(lines))
print(len(arts), 'pictures')

# preview, 3 times size: one row per set, on the dark footer colour; tinted discs shown blue as on Close
S = 3
W = sum(i[2][0] * S + 10 for i in ICONS) + 10
H = len(SETS) * (36 * S + 10) + 10
BG = (20, 20, 22)
canvas = [bytearray(list(BG) * W) for _ in range(H)]
for row, s in enumerate(SETS):
    cx = 10
    for name, shape, size, hash_, sets in ICONS:
        if s in sets:
            px = render(shape, size, *sets[s])
            tint = (120, 170, 255) if shape == 'tint' else (255, 255, 255)
            cy = row * (36 * S + 10) + 10
            for y in range(size[1]):
                for x in range(size[0]):
                    r, g, b, a = px[y * size[0] + x]
                    c = bytes((v * t // 255 * a + q * (255 - a)) // 255 for v, t, q in zip((r, g, b), tint, BG))
                    for sy in range(S):
                        line = canvas[cy + y * S + sy]
                        for sx in range(S):
                            o = (cx + x * S + sx) * 3
                            line[o:o + 3] = c
        cx += size[0] * S + 10
bmp(preview, W, H, canvas)

# with a dump of the ribbon given: the game's ribbon and each new word, 3 times size
if len(sys.argv) > 3:
    data = open(sys.argv[3], 'rb').read()
    pics = [data] + [ribbon_apply(data, ribbon_mask(w), badge_art(k)) for w, k in (('OPTIONS', 'options'), ('MENU', 'menu'), ('+', 'plus'))]
    S, W, H = 3, 4 * (80 * 3 + 10) + 10, 92 * 3 + 20
    canvas = [bytearray(list(BG) * W) for _ in range(H)]
    for n, pic in enumerate(pics):
        for y in range(92 * S):
            for x in range(80 * S):
                o = (y // S * 80 + x // S) * 4
                canvas[10 + y][(10 + n * (80 * S + 10) + x) * 3:(10 + n * (80 * S + 10) + x) * 3 + 3] = bytes((pic[o + 2], pic[o + 1], pic[o]))
    bmp(os.path.splitext(preview)[0] + '_ribbon.bmp', W, H, canvas)
