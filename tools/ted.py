"""GT6 Track Path Editor course file (.ted): read and write. All values are big-endian.

Layout: an 80-byte header... see HEADER below, then nine (offset, count) table entries at 0x4C and 8 unused bytes, then the tables.
"""
import struct

MAGIC = b"GT6TED\0\0"
VERSION = 104
THEMES = {"deathvalley": 1, "eifel": 2, "andalusia": 3, "eifel_flat": 5}  # checked against the server's table in tests
SEG_LINE, SEG_ARC1, SEG_ARC2, SEG_NEARLY_STRAIGHT = 0, 1, 2, 3
CW = 0x80000000


class Ted:
    """Tables hold plain tuples:
    cps    (segtype, x, y, cx, cy)                                   20 bytes
    banks  (bank, shift_prev, shift_next, div_num, div_total, vpos, vlen)   28 bytes
    heights  float, one per division point
    checkpoints  float vpos
    roads  (uuid, flag, vpos_begin, vpos_end)                        20 bytes
    decos  (uuid, rot, vpos_begin, vpos_end, track)                  24 bytes
    """

    def __init__(self):
        self.version = VERSION
        self.scenery = 0
        self.road_width = self.track_width_a = self.track_width_b = 0.0
        self.length = 0.0
        self.datetime = 0
        self.is_loop = 1
        self.unk28 = self.unk2c = 0
        self.straight = self.height = 0.0
        self.corners = 0  # one-way: the goal position as a float is written here instead
        self.corners_raw = None
        self.unk3c = 0.0
        self.start_vpos = 0.0
        self.unk44 = self.unk48 = 0
        self.cps, self.unused1, self.unused2 = [], [], []
        self.unused3 = []
        self.banks, self.heights, self.checkpoints, self.roads, self.decos = [], [], [], [], []


def parse(b):
    if b[:8] != MAGIC:
        raise ValueError("not a GT6TED file")
    t = Ted()
    (t.version, t.scenery, t.road_width, t.track_width_a, t.track_width_b, t.length, t.datetime, t.is_loop, t.unk28, t.unk2c,
     t.straight, t.height, t.corners_raw, t.unk3c, t.start_vpos, t.unk44, t.unk48) = struct.unpack_from(">Iiffff IIII ff I f f II", b, 8)
    tab = struct.unpack_from(">18I", b, 0x4C)
    tab = list(tab)

    def rows(i, fmt):
        off, n = tab[i * 2], tab[i * 2 + 1]
        s = struct.calcsize(fmt)
        return [struct.unpack_from(fmt, b, off + k * s) for k in range(n)]

    t.cps = rows(0, ">Iffff")
    if tab[3] or tab[5] or tab[7]:
        raise ValueError("unused tables aren't empty")
    t.banks = rows(4, ">fffIIff")
    t.heights = [r[0] for r in rows(5, ">f")]
    t.checkpoints = [r[0] for r in rows(6, ">f")]
    off, n = tab[14], tab[15]
    t.roads = [struct.unpack_from(">QIff", b, off + k * 20) for k in range(n)]
    off, n = tab[16], tab[17]
    t.decos = [struct.unpack_from(">QIffI", b, off + k * 24) for k in range(n)]
    return t, tab


def write(t):
    body = bytearray()
    base = 0x4C + 80
    tab = []

    def table(rows, fmt):
        tab.extend([base + len(body), len(rows)])
        for r in rows:
            body.extend(struct.pack(fmt, *r))

    table(t.cps, ">Iffff")
    for _ in range(3):
        table([], ">I")
    table(t.banks, ">fffIIff")
    table([(h,) for h in t.heights], ">f")
    table([(c,) for c in t.checkpoints], ">f")
    table(t.roads, ">QIff")
    table(t.decos, ">QIffI")
    head = MAGIC + struct.pack(">Iiffff IIII ff I f f II", t.version, t.scenery, t.road_width, t.track_width_a, t.track_width_b, t.length,
                               t.datetime, t.is_loop, t.unk28, t.unk2c, t.straight, t.height,
                               t.corners if t.corners_raw is None else t.corners_raw, t.unk3c, t.start_vpos, t.unk44, t.unk48)
    return head + struct.pack(">18I", *tab) + b"\0" * 8 + bytes(body)
