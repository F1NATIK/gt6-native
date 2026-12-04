"""Turns the scenery data unpacked from the Track Path Editor app into editor\\scenery_<theme>.json:
bounds, a 512x512 height grid, a 256x256 surface zone grid (the rail group attr per cell, 254 = no entry, 255 = none) and the rail groups.
usage: extract_scenery.py <folder with the scenery files from your own copy of the app> [output folder, default editor\]"""
import base64, json, os, struct, sys
import xml.etree.ElementTree as ET

if len(sys.argv) < 2:
    raise SystemExit(__doc__)
SRC = sys.argv[1]
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "editor")
# theme id, name, coursemaker, heightmap, rail_def: from the app's own asset table (files/scenery<id>/...)
THEMES = [
    (1, "deathvalley", "765fb1a0", "359aeb73", "69200602"),
    (2, "eifel", "0327ce05", "a8b1e792", "f705875b"),
    (3, "andalusia", "d71517d7", "3c9fc867", "de936d38"),
    (5, "eifel_flat", "cfe1e8ba", "9bacceb1", "e216b65d"),
]
GRID_H, GRID_Z = 512, 256


def half(h):
    s = -1.0 if h & 0x8000 else 1.0
    e = (h >> 10) & 31
    f = h & 1023
    if e == 0:
        return s * f / 1024.0 / 16384.0
    return s * (1 + f / 1024.0) * 2.0 ** (e - 15)


def floats(e):
    return [float(x.text) for x in e]


def items(g, tag):
    out = []
    for it in g.find(tag):
        v = [x.text for x in it]
        out.append({"name": v[0], "uuid": v[1], "p": float(v[2]), "flip": int(v[3])})
    return out


os.makedirs(OUT, exist_ok=True)
for tid, name, cm_id, hm_id, rail_id in THEMES:
    cm = ET.parse(os.path.join(SRC, cm_id + "_coursemaker.xml")).getroot()
    t = cm.find("Terrain")
    lo, hi = floats(t.find("aabb_min")), floats(t.find("aabb_max"))
    d = open(os.path.join(SRC, hm_id + "_heightmap_mobile.bin"), "rb").read()
    w, h = struct.unpack_from("<II", d, 16)
    mn, mx = struct.unpack_from("<2f", d, 24)
    raw = struct.unpack_from("<%dH" % (w * h), d, 40)
    step = w // GRID_H
    # store metres relative to the range, 16-bit
    grid = bytearray()
    for y in range(GRID_H):
        for x in range(GRID_H):
            v = half(raw[y * step * w + x * step])
            v = min(max(v, 0.0), 1.0)
            grid += struct.pack("<H", int(v * 65535 + 0.5))
    ta = cm.find("TerrainAttr")
    vs = [floats(v) for v in ta.find("Vertex")]
    tri = list(ta.find("SurfaceAttrTriangle"))
    zone = bytearray([255]) * (GRID_Z * GRID_Z)  # the first triangle over a cell says if it's off limits, later layers give the terrain
    touched = bytearray(GRID_Z * GRID_Z)
    sx, sy = GRID_Z / (hi[0] - lo[0]), GRID_Z / (hi[1] - lo[1])
    counts = {}
    for k in range(0, len(tri) - 1, 2):
        a, b, c = [vs[int(i.text)] for i in tri[k]]
        attr = int(tri[k + 1].text)
        counts[attr] = counts.get(attr, 0) + 1
        ax, ay, bx, by, cx, cy = (a[0] - lo[0]) * sx, (a[2] - lo[1]) * sy, (b[0] - lo[0]) * sx, (b[2] - lo[1]) * sy, (c[0] - lo[0]) * sx, (c[2] - lo[1]) * sy
        den = (by - cy) * (ax - cx) + (cx - bx) * (ay - cy)
        if abs(den) < 1e-9:
            continue
        for y in range(max(0, int(min(ay, by, cy))), min(GRID_Z, int(max(ay, by, cy)) + 2)):
            for x in range(max(0, int(min(ax, bx, cx))), min(GRID_Z, int(max(ax, bx, cx)) + 2)):
                px, py = x + 0.5, y + 0.5
                u = ((by - cy) * (px - cx) + (cx - bx) * (py - cy)) / den
                v = ((cy - ay) * (px - cx) + (ax - cx) * (py - cy)) / den
                if u >= 0 and v >= 0 and u + v <= 1:
                    cell = y * GRID_Z + x
                    if not touched[cell] and attr == 32768:
                        zone[cell] = 254
                    elif zone[cell] != 254:
                        zone[cell] = attr.bit_length() - 1 if 0 < attr < 32768 else 255
                    touched[cell] = 1
    rail = ET.parse(os.path.join(SRC, rail_id + "_rail_def.xml")).getroot()
    units = {}
    for u in rail.find("railUnits"):
        units[u.find("uuid").text] = {"len": float(u.find("unitLength").text), "cp": float(u.find("checkpoint").text), "rot": [int(x.text) for x in u.find("decoratedRailRot")],
                                      "type": int(u.find("type").text), "kind": int(u.find("decoratedRailType").text), "dt": [int(x.text) for x in u.find("dispositionType")],
                                      "dA": floats(u.find("dispositionA")), "dB": floats(u.find("dispositionB"))}
    groups = {}
    for g in rail.find("railGroups"):
        groups[g.find("name").text.replace("GT_CRSMK_Grp_", "")] = {
            "attr": int(g.find("attr").text),
            **{k: items(g, k) for k in ("itemTransition", "itemLoop", "itemRandom", "itemRight", "itemLeft", "itemTransitionDeco")}}
    detail = {k.tag: float(k.text) for k in rail.find("railDetail")}
    hs, hr = [], []
    for i, c in enumerate(cm.find("HomeStraight")):
        if c.tag == "position":
            p = floats(c)
            hs.append([p[0], p[2], p[1]])
        elif c.tag == "rotation":
            hr.append(float(c.text))
    out = {"id": tid, "name": name, "bounds": [lo[0], lo[1], hi[0], hi[1]], "elev": [mn, mx], "hgrid": GRID_H, "heights": base64.b64encode(bytes(grid)).decode(),
           "zgrid": GRID_Z, "zones": base64.b64encode(bytes(zone)).decode(), "units": units, "groups": groups, "detail": detail, "starts": hs, "rotations": hr,
           "kinds": [int(x.text) for x in rail.find("decorationRailType").find("usage")]}
    with open(os.path.join(OUT, "scenery_%s.json" % name), "w") as f:
        json.dump(out, f, separators=(",", ":"))
    print(name, "bounds", lo, hi, "elev", mn, mx, "tris", len(tri) // 2, "attrs", counts, "groups", {k: v["attr"] for k, v in groups.items()}, "detail", detail, "starts", len(hs), "size", os.path.getsize(os.path.join(OUT, "scenery_%s.json" % name)))
    print("  zone cells:", {z: zone.count(bytes([z])) for z in set(zone)})
