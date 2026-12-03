#!/usr/bin/env python3
# The pad diagram on Options > Wireless Controller > Configure Controls: one 460x720 DXT5 image with its labels and
# symbols drawn in. For each set this paints over them on a dump of the game's image, re-encodes the blocks that
# changed and writes only those to runtime/core/btnicons_diagram.inc, so no game art goes in the exe. It also writes
# one BMP per set for the preview. usage: make_diagram.py <btnicons folder> <out folder>
import glob, math, os, runpy, struct, sys
root, out = sys.argv[1], sys.argv[2]
os.makedirs(out, exist_ok=True)
tools = os.path.join(root, 'tools')
ns = {}
exec(open(os.path.join(tools, 'texsheet.py')).read().split('folder, out = sys.argv')[0], ns)
sys.argv = ['make_btnicons.py', root, os.path.join(out, 'unused.bmp')]
g = runpy.run_path(os.path.join(tools, 'make_btnicons.py'))
W, H = 460, 720
HASH = 0x7f097add48af78de
path = glob.glob(os.path.join(root, 'texdump*', format(HASH, '016x') + '*'))[0]
data = open(path, 'rb').read()
game = ns['decode'](path, W, H, 0x88, 0)
INK, GREEN, RED, BLUE, YELLOW = g['INK'], g['GREEN'], g['RED'], g['BLUE'], g['YELLOW']

# Where things are in the image, measured from it
BARS = {'l2': (124, 98), 'l1': (124, 162), 'r2': (334, 98), 'r1': (334, 162)}  # label centres
BAR_CLEAN_DX = 44  # the same row this far to the side is plain button
FACES = {'triangle': (334, 255), 'square': (294, 297), 'circle': (374, 297), 'cross': (334, 337)}
FACE_R, FACE_CLEAN = 18, 22
WORDS = {'select': (162, 415), 'start': (299, 415)}
ARROW = (299, 451)  # the Start button

SETS = {
    'ps4': {'select': 'SHARE', 'start': 'OPTIONS', 'button': 'pill'},
    'ps5': {'select': 'CREATE', 'start': 'OPTIONS', 'button': 'pill'},
    'xbox': {'l2': 'LT', 'l1': 'LB', 'r2': 'RT', 'r1': 'RB', 'select': 'VIEW', 'start': 'MENU', 'button': 'round',
             'cross': ('A', GREEN), 'circle': ('B', RED), 'square': ('X', BLUE), 'triangle': ('Y', YELLOW)},
    'plain_xbox': {'l2': 'LT', 'l1': 'LB', 'r2': 'RT', 'r1': 'RB', 'select': '-', 'start': '+', 'button': 'round',
                   'cross': ('A', INK), 'circle': ('B', INK), 'square': ('X', INK), 'triangle': ('Y', INK)},
    'plain_nintendo': {'l2': 'ZL', 'l1': 'L', 'r2': 'ZR', 'r1': 'R', 'select': '-', 'start': '+', 'button': 'round',
                       'cross': ('B', INK), 'circle': ('A', INK), 'square': ('Y', INK), 'triangle': ('X', INK)},
}

def draw_text(px, label, cx, cy, height, gap, stroke, colour):
    segs = g['text_segments'](label, cx, cy, height, gap)
    x0, x1 = int(min(min(a[0], b[0]) for a, b in segs) - stroke - 2), int(max(max(a[0], b[0]) for a, b in segs) + stroke + 2)
    y0, y1 = int(min(min(a[1], b[1]) for a, b in segs) - stroke - 2), int(max(max(a[1], b[1]) for a, b in segs) + stroke + 2)
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            hits = sum(any(g['seg_dist'](x + (sx + 0.5) / 4, y + (sy + 0.5) / 4, a, b) <= stroke for a, b in segs) for sy in range(4) for sx in range(4))
            if hits:
                c = hits / 16
                r, gr, b, a = px[y * W + x]
                na = a + (255 - a) * c
                px[y * W + x] = tuple(int((v * a * (1 - c) + t * 255 * c) / na) for v, t in zip((r, gr, b), colour)) + (int(na),)

def paint(sets):
    px = list(game)
    for name, (cx, cy) in BARS.items():
        if name in sets:
            for y in range(cy - 14, cy + 15):
                clean = px[y * W + cx - BAR_CLEAN_DX]
                for x in range(cx - 26, cx + 27):
                    px[y * W + x] = clean
            draw_text(px, sets[name], cx, cy, 15.0, 4.2, 1.35, INK)
    for name, (cx, cy) in FACES.items():
        if name in sets:
            for y in range(cy - FACE_R, cy + FACE_R + 1):
                for x in range(cx - FACE_R, cx + FACE_R + 1):
                    if math.hypot(x + 0.5 - cx, y + 0.5 - cy) <= FACE_R:
                        px[y * W + x] = px[y * W + cx - FACE_CLEAN]
            draw_text(px, sets[name][0], cx, cy, 22.0, 0, 2.0, sets[name][1])
    for name, (cx, cy) in WORDS.items():
        for y in range(cy - 11, cy + 12):
            for x in range(cx - 48, cx + 49):
                px[y * W + x] = (0, 0, 0, 0)
        label = sets[name]
        long = len(label) > 4
        draw_text(px, label, cx, cy, 13.0 if label in '-+' else 11.0, 3.4 if long else 3.8, 1.0 if long else 1.1, INK)
    # the Start button: the game's arrow goes, a plain button takes its place
    cx, cy = ARROW
    for y in range(cy - 24, cy + 25):
        for x in range(cx - 30, cx + 40):
            px[y * W + x] = (0, 0, 0, 0)
    pill = sets['button'] == 'pill'
    for y in range(cy - 24, cy + 25):
        for x in range(cx - 30, cx + 40):
            c = [0, 0, 0]
            cover = 0
            for sy in range(4):
                for sx in range(4):
                    fx, fy = x + (sx + 0.5) / 4, y + (sy + 0.5) / 4
                    d = g['rrect_dist'](fx, fy, cx - 20, cy - 12, cx + 20, cy + 12, 11) if pill else math.hypot(fx - cx, fy - cy) - 15
                    if d <= 0:
                        # as the Select button: a pale outer edge, a dark groove, then the face
                        face = (58, 58, 60) if d < -4.2 else (12, 12, 13) if d < -2.0 else (76, 76, 82)
                        lit = 1.2 if fy < cy - 4 and d < -4.2 else 1.0
                        for i in range(3):
                            c[i] += min(255, face[i] * lit)
                        cover += 1
            if cover:
                px[y * W + x] = (int(c[0] / cover), int(c[1] / cover), int(c[2] / cover), cover * 255 // 16)
    return px

def block_bytes(px, bx, by):
    return g['dxt5_block']([px[(by * 4 + y) * W + bx * 4 + x] for y in range(4) for x in range(4)])

def preview(name, px):
    BG = (34, 34, 36)
    rows = []
    for y in range(H):
        row = bytearray()
        for x in range(W):
            r, gr, b, a = px[y * W + x]
            row += bytes((c * a + q * (255 - a)) // 255 for c, q in zip((r, gr, b), BG))
        rows.append(row)
    g['bmp'](os.path.join(out, name + '.bmp'), W, H, rows)

preview('diagram_game', game)
lines = ['// Made by tools/make_diagram.py: the blocks of the Configure Controls diagram that change, per set.', '']
tables = []
for s in g['SETS']:
    px = paint(SETS[s])
    changed = []
    for by in range(H // 4):
        for bx in range(W // 4):
            if any(px[(by * 4 + y) * W + bx * 4 + x] != game[(by * 4 + y) * W + bx * 4 + x] for y in range(4) for x in range(4)):
                changed.append(((by * (W // 4) + bx), block_bytes(px, bx, by)))
    # what the game will show: the game's own blocks with these in place
    d = bytearray(data)
    for i, b in changed:
        d[i * 16:i * 16 + 16] = b
    tmp = os.path.join(out, 'tmp.bin')
    open(tmp, 'wb').write(d)
    preview('diagram_' + s, ns['decode'](tmp, W, H, 0x88, 0))
    lines.append(f'static const DiagramBlock diagram_{s}[{len(changed)}] = {{')
    for i, b in changed:
        lines.append(f'    {{{i}, {{' + ','.join(str(v) for v in b) + '}},')
    lines.append('};')
    tables.append(f'{{diagram_{s}, {len(changed)}}}')
    print(s, len(changed), 'blocks')
lines += ['', f'static const u64 DIAGRAM_HASH = 0x{HASH:016x}ull;', 'static const DiagramSet DIAGRAM_SETS[SET_COUNT] = {' + ', '.join(tables) + '};', '']
with open(os.path.join(root, 'runtime', 'core', 'btnicons_diagram.inc'), 'w', newline='\n') as f:
    f.write('\n'.join(lines))
