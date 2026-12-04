// Course generation for GT6: control points to a .ted file, and everything the editor needs to know about a course.
// No page code here, so it can run on its own. Map coordinates are the course file's: x, y in metres.
"use strict";
const TedGen = (() => {
  const DIV = 8;              // metres per height sample at most (as the game's own files)
  const DATETIME = 0xB98748F0;
  const ROAD_LIFT = 0.8;      // the road sits this far above the terrain
  const RUNOFF_RADIUS = 250;  // corners tighter than this get run-off road pieces
  // Andalusia's corner groups name the other side: without this its run-off stood on the inside, and folded across the road in tight corners
  const RUNOFF_FLIP = { andalusia: true };

  function decodeScenery(j) {
    const bin = s => Uint8Array.from(atob(s), c => c.charCodeAt(0));
    const hb = bin(j.heights);
    return Object.assign(j, { h16: new Uint16Array(hb.buffer, hb.byteOffset, hb.length >> 1), z8: bin(j.zones) });
  }
  function terrain(s, x, y) {
    const n = s.hgrid, b = s.bounds;
    const fx = Math.min(Math.max((x - b[0]) / (b[2] - b[0]) * n - 0.5, 0), n - 1.001);
    const fy = Math.min(Math.max((y - b[1]) / (b[3] - b[1]) * n - 0.5, 0), n - 1.001);
    const ix = fx | 0, iy = fy | 0, u = fx - ix, v = fy - iy, h = s.h16;
    const a = h[iy * n + ix], c = h[iy * n + ix + 1], d = h[(iy + 1) * n + ix], e = h[(iy + 1) * n + ix + 1];
    const t = (a + (c - a) * u) * (1 - v) + (d + (e - d) * u) * v;
    return t / 65535 * (s.elev[1] - s.elev[0]) + s.elev[0];
  }
  function zone(s, x, y) {
    const n = s.zgrid, b = s.bounds;
    const ix = Math.floor((x - b[0]) / (b[2] - b[0]) * n), iy = Math.floor((y - b[1]) / (b[3] - b[1]) * n);
    return ix < 0 || iy < 0 || ix >= n || iy >= n ? 254 : s.z8[iy * n + ix];
  }

  // ---- layout: corners are arcs fitted to the corners of the control polygon -------------------
  // course: {loop, width, pts: [{x, y, r, dz}], bank}. Result: a list of pieces, each {line} or {arc}.
  function layout(c) {
    const P = c.pts, n = P.length, min = c.loop ? 3 : 2;
    if (n < min) return { pieces: [], length: 0, corners: [] };
    const idx = i => (i + n) % n;
    const dir = (a, b) => { const dx = b.x - a.x, dy = b.y - a.y, l = Math.hypot(dx, dy) || 1e-6; return { x: dx / l, y: dy / l, l }; };
    const corner = [];
    for (let i = 0; i < n; i++) {
      if (!c.loop && (i === 0 || i === n - 1)) { corner.push(null); continue; }
      const a = dir(P[idx(i - 1)], P[i]), b = dir(P[i], P[idx(i + 1)]);
      const cross = a.x * b.y - a.y * b.x, dot = a.x * b.x + a.y * b.y, turn = Math.atan2(cross, dot);
      if (Math.abs(turn) < 0.01) { corner.push(null); continue; }
      const r = Math.max(P[i].r || 60, 1);
      corner.push({ turn, r, t: r * Math.tan(Math.abs(turn) / 2), a, b });
    }
    // shrink corners that don't fit on their edges
    const edges = c.loop ? n : n - 1;
    for (let pass = 0; pass < 4; pass++)
      for (let i = 0; i < edges; i++) {
        const u = corner[i], v = corner[idx(i + 1)], l = dir(P[i], P[idx(i + 1)]).l;
        const need = (u ? u.t : 0) + (v ? v.t : 0);
        if (need > l * 1.0005) {
          const f = l * 0.9995 / need;
          for (const q of [u, v]) if (q) { q.t *= f; q.r *= f; q.clipped = true; }
        }
      }
    const pieces = [];
    const seg = (x0, y0, x1, y1, i) => { const l = Math.hypot(x1 - x0, y1 - y0); if (l > 0.01) pieces.push({ kind: "line", x0, y0, x1, y1, len: l, at: i }); };
    const start = c.loop ? 1 : 0;
    const a0 = dir(P[0], P[1]);
    let x = P[0].x + a0.x * (corner[0] ? corner[0].t : 0), y = P[0].y + a0.y * (corner[0] ? corner[0].t : 0);
    const sx = x, sy = y, count = c.loop ? n : n - 1;
    for (let k = 1; k <= count; k++) {
      const i = k % n, q = corner[i];
      const e = dir(P[k - 1], P[i]);
      const ex = q ? P[i].x - e.x * q.t : (c.loop && k === count ? sx : P[i].x);
      const ey = q ? P[i].y - e.y * q.t : (c.loop && k === count ? sy : P[i].y);
      seg(x, y, ex, ey, k - 1);
      x = ex; y = ey;
      if (q) {
        const left = q.turn > 0;  // left in map terms is what the file calls clockwise (its y runs down the map)
        const nx = left ? -q.a.y : q.a.y, ny = left ? q.a.x : -q.a.x;
        const cx = x + nx * q.r, cy = y + ny * q.r;
        const a0 = Math.atan2(y - cy, x - cx), half = q.turn / 2;
        const mx = cx + q.r * Math.cos(a0 + half), my = cy + q.r * Math.sin(a0 + half);
        const ax = P[i].x + q.b.x * q.t, ay = P[i].y + q.b.y * q.t;
        const len = q.r * Math.abs(half);
        pieces.push({ kind: "arc", part: 1, x0: x, y0: y, x1: mx, y1: my, cx, cy, r: q.r, cw: left, len, a0, da: half, at: i });
        pieces.push({ kind: "arc", part: 2, x0: mx, y0: my, x1: ax, y1: ay, cx, cy, r: q.r, cw: left, len, a0: a0 + half, da: half, at: i });
        x = ax; y = ay;
      }
    }
    let length = 0;
    for (const p of pieces) { p.s = length; length += p.len; }
    return { pieces, length, corners: corner, start: { x: sx, y: sy } };
  }
  function pointAt(p, t) {  // t in 0..1 along a piece
    if (p.kind === "line") return { x: p.x0 + (p.x1 - p.x0) * t, y: p.y0 + (p.y1 - p.y0) * t };
    const a = p.a0 + p.da * t;
    return { x: p.cx + p.r * Math.cos(a), y: p.cy + p.r * Math.sin(a) };
  }

  // ---- heights: terrain under the road, smoothed; the user's offsets on top --------------------
  function heights(c, s, L) {
    const P = c.pts, pts = [];
    for (const p of L.pieces) {
      const div = Math.max(1, Math.ceil(p.len / DIV));
      p.div = div;
      for (let k = 0; k < div; k++) pts.push(pointAt(p, k / div));
    }
    const last = L.pieces[L.pieces.length - 1];
    pts.push(c.loop ? pts[0] : pointAt(last, 1));
    const n = pts.length;
    let z = pts.map(q => terrain(s, q.x, q.y) + ROAD_LIFT);
    if (c.prof && c.prof.length > 1) {  // heights the track carries with it: an opened file's, or a real place's
      const m = c.prof.length - 1;
      let at = 0, i = 0;
      const ds = [];
      for (const p of L.pieces) for (let k = 0; k < p.div; k++) { ds[i++] = at; at += p.len / p.div; }
      ds[i] = at;
      z = pts.map((_, j) => { const f = ds[j] / (L.length || 1) * m, k = Math.min(Math.floor(f), m - 1); return c.prof[k] + (c.prof[k + 1] - c.prof[k]) * (f - k); });
    } else if (c.flat) z = z.map(() => z.reduce((a, b) => a + b, 0) / n);
    // the user's height at each control point, or a recorded drive's: spread along the road
    const off = new Float32Array(n);
    const marks = [];  // [sample index, height offset]
    let sampleIdx = 0;
    for (const p of L.pieces) {
      if (p.kind === "arc" && p.part === 2) marks.push([sampleIdx, P[p.at % P.length].dz || 0]);
      sampleIdx += p.div;
    }
    if (!c.loop) { marks.unshift([0, P[0].dz || 0]); marks.push([n - 1, P[P.length - 1].dz || 0]); }
    if (marks.length) {
      for (let i = 0; i < n; i++) {
        let a = null, b = null;
        for (const m of marks) { if (m[0] <= i) a = m; if (m[0] >= i && !b) b = m; }
        if (c.loop) {
          if (!a) a = [marks[marks.length - 1][0] - (n - 1), marks[marks.length - 1][1]];
          if (!b) b = [marks[0][0] + (n - 1), marks[0][1]];
        } else { a = a || b; b = b || a; }
        const t = b[0] === a[0] ? 0 : (i - a[0]) / (b[0] - a[0]);
        off[i] = a[1] + (b[1] - a[1]) * t;
      }
    }
    z = z.map((v, i) => v + off[i]);
    // smooth, wrapping on a loop
    const w = Math.max(1, Math.round((c.smooth === undefined ? 60 : c.smooth) / DIV));
    for (let pass = 0; pass < (c.prof ? 0 : 2); pass++) {
      const o = z.slice(), m = c.loop ? n - 1 : n;
      for (let i = 0; i < m; i++) {
        let sum = 0, cnt = 0;
        for (let j = -w; j <= w; j++) {
          const q = c.loop ? (i + j + m) % m : i + j;
          if (q >= 0 && q < m) { sum += o[q]; cnt++; }
        }
        z[i] = sum / cnt;
      }
      if (c.loop) z[n - 1] = z[0];
    }
    return z;
  }

  // ---- road pieces, from the scenery's rail groups ---------------------------------------------
  const sigOf = c => JSON.stringify([c.loop, c.width, c.paint, c.pts.map(p => [Math.round(p.x * 10), Math.round(p.y * 10), Math.round(p.r * 10)])]);
  function groupFor(s, attr) {
    let best = null;
    for (const name in s.groups) {
      const g = s.groups[name];
      if (g.attr !== attr) continue;
      if (attr === 9 && !g.itemRandom.length && !g.itemLoop.length) continue;
      if (!best || g.itemRandom.length > best.itemRandom.length) best = g;
    }
    return best;
  }
  function rng(seed) { let x = seed >>> 0 || 1; return () => (x = (x * 1664525 + 1013904223) >>> 0) / 4294967296; }
  function pick(g, r) {
    if (g.itemRandom.length) {
      let total = 0, u = r();
      for (const i of g.itemRandom) total += i.p;
      u *= total;
      for (const i of g.itemRandom) { u -= i.p; if (u <= 0) return i; }
      return g.itemRandom[g.itemRandom.length - 1];
    }
    return g.itemLoop[0];
  }
  function unitLen(s, i) { return s.units[i.uuid].len; }

  // A list of road pieces along the course, in plain (flat) distance. Then the caller maps them to the file's distance.
  function roads(c, s, L, r) {
    const out = [], total = L.length;
    // An opened file keeps its own road pieces until the road is changed.
    if (c.keep && c.keep.sig === sigOf(c)) {
      for (const q of c.keep.list) out.push({ uuid: q.u, flag: q.flag, a: q.a * total, b: q.b * total, attr: 0 });
      return { list: out, startPos: c.keep.start * total, goalPos: c.keep.goal * total };
    }
    const put = (list, from, to, fix) => {
      let sum = 0;
      for (const i of list) sum += unitLen(s, i);
      if (!sum || to - from < 1) return;
      const k = (to - from) / sum;
      let v = from;
      for (const i of list) {
        const e = v + unitLen(s, i) * k;
        out.push({ uuid: i.uuid, flag: (i.flip ? 1 : 0) | (fix ? 2 : 0) | (i.wall || 0) << 8, a: v, b: e, attr: i.attr });
        v = e;
      }
    };
    const fill = (from, to) => {
      // divide by the surface zone every 100 m, then each run gets its group's pieces
      let v = from;
      while (to - v > 10) {
        const at = v + 20, q = (() => { let s0 = 0; for (const p of L.pieces) { if (at <= p.s + p.len) return pointAt(p, (at - p.s) / p.len); } return L.start; })();
        const pz = paintAt(c, L, at), zv = pz !== null ? pz : zone(s, q.x, q.y);
        const g = settingsGroup(s, zv) || ((zv & 255) < 254 && groupFor(s, zv & 255)) || groupFor(s, 9) || groupFor(s, 7);
        if (!g) return;
        const it = pick(g, r), ln = unitLen(s, it);
        let end = v + ln;
        if (to - end < ln * 0.5) end = to;
        put([it], v, Math.min(end, to));
        v = Math.min(end, to);
      }
    };
    let pos = 0, startPos = 0, goalPos = 0;
    if (c.loop) {
      const home = groupFor(s, 8), list = home ? home.itemTransition : [], first = L.pieces[0];
      const want = list.reduce((a, i) => a + unitLen(s, i), 0), len = Math.min(first.len, want);
      put(list, 0, len, true);
      let cur = 0;
      for (const i of list) { const u = s.units[i.uuid]; if (u.cp > 0) startPos = cur + u.cp; cur += u.len; }
      startPos *= len / (want || 1);
      pos = len;
    } else {
      const g = groupFor(s, 15), list = g ? g.itemTransition : [], first = L.pieces[0];
      const want = list.reduce((a, i) => a + unitLen(s, i), 0), len = Math.min(first.len, want);
      put(list, 0, len, true);
      let cur = 0;
      for (const i of list) { const u = s.units[i.uuid]; if (u.cp > 0) startPos = cur + u.cp; cur += u.len; }
      startPos *= len / (want || 1);
      pos = len;
    }
    let goalStart = total;
    let goalList = [], goalLen = 0;
    if (!c.loop) {
      const g = groupFor(s, 16);
      goalList = g ? g.itemTransition : [];
      goalLen = goalList.reduce((a, i) => a + unitLen(s, i), 0);
      goalStart = Math.max(pos, total - goalLen);
      let cur = 0, off = 0;
      for (const i of goalList) { const u = s.units[i.uuid]; if (u.cp > 0) off = cur + u.cp; cur += u.len; }
      goalPos = goalStart + off;
    }
    // corners with run-off, straight stretches between
    for (let k = 0; k < L.pieces.length; k++) {
      const p = L.pieces[k];
      if (p.kind === "arc" && p.part === 1) {
        const a = p.s, b = p.s + p.len * 2;
        if (b <= pos || a >= goalStart) { k++; continue; }
        // the map's run-off in corners: by itself on unpainted road, and on painted road that asks for it
        const pz = paintAt(c, L, (a + b) / 2), ps = pz === null ? null : unpackSide(pz);
        // not next to a tight corner: a run-off piece's ends reach onto the road beside it, and a tight one folds them across the road
        const clearEnds = !L.pieces.some(q => q !== p && q.kind === "arc" && q.r < 100 && q.r !== p.r && q.s < b + 30 && q.s + q.len > a - 30);
        const g = p.r < RUNOFF_RADIUS && clearEnds && (pz === null || (ps.sand && !ps.barrier)) ? groupFor(s, p.cw !== !!RUNOFF_FLIP[s.key] ? 10 : 11) : null;  // the file's clockwise is the game's right
        if (g && b - a >= 60) {
          if (a > pos) fill(pos, a);
          const ends = g.itemTransition;
          const mid = [];
          const loopLen = g.itemLoop.length ? unitLen(s, g.itemLoop[0]) : 100;
          const endsLen = ends.reduce((q, i) => q + unitLen(s, i), 0);
          const reps = Math.max(0, Math.round((b - Math.max(a, pos) - endsLen) / loopLen));
          for (let n = 0; n < reps && g.itemLoop.length; n++) mid.push(g.itemLoop[0]);
          put([ends[0], ...mid, ends[1]].filter(Boolean), Math.max(a, pos), Math.min(b, goalStart));
          pos = Math.min(b, goalStart);
        }
        k++;
      }
    }
    if (pos < goalStart) fill(pos, goalStart);
    if (!c.loop) put(goalList, goalStart, total);
    return { list: out, startPos, goalPos };
  }

  // ---- what can stand beside the road --------------------------------------------------------
  // Each side of the road has two lanes for objects. A unit's dt says which: 1 the kerb, 2 lane A, 3 lane B, 4 both.
  // Road pieces keep parts of the lanes clear (their dA and dB: the stretch that's free, left then right).
  const MAX_OBJECTS = 1000;   // the old app's limit
  const OBJECT_NAMES = { 0: "Plants", 1: "Tree", 2: "Trees", 3: "Flowers", 4: "Cactus", 5: "Cacti", 7: "Buildings", 8: "Rocks", 10: "Power lines", 11: "Street lights",
    12: "Gate", 13: "Grandstand", 14: "Marshal post", 15: "Big screen", 16: "Banner", 18: "Wide gate", 19: "Crowd", 20: "Billboard" };
  const isGate = u => u.kind === 12 || u.kind === 18;
  const lanesOf = (u, side) => { const t = u.dt[side]; return t === 2 ? [0] : t === 3 ? [1] : t === 4 ? [0, 1] : []; };
  function objectKinds(s) {
    const out = [];
    for (const kind of s.kinds) {
      if (!OBJECT_NAMES[kind]) continue;  // kerbs and cliffs follow the road, so they aren't single objects
      const units = Object.keys(s.units).filter(id => { const u = s.units[id]; return u.kind === kind && (u.dt[0] >= 2 || u.dt[1] >= 2); });
      if (units.length) out.push({ kind, name: kind === 7 && s.key !== "andalusia" ? "Tent" : OBJECT_NAMES[kind], units });
    }
    return out;
  }
  // Styles of road to paint. Each scenery has its own, and only ones with pieces to lay.
  function zoneStyles(s) {
    const names = { 0: "Forest", 3: "Town", 4: "Cliff", 5: "Rocky", 7: "Desert", 9: s.key === "deathvalley" ? "Mountain" : "Open" };
    return Object.keys(names).map(Number).filter(a => { const g = groupFor(s, a); return g && (g.itemRandom.length || g.itemLoop.length); }).map(attr => ({ attr, name: names[attr] }));
  }
  // Trackside settings for a painted stretch, packed above the zone's number in its paint value. They use road pieces and
  // objects the map's own zones never lay, which the game side changes as they load (runtime/core/rail_open.cpp). In a game
  // without that they're plain road with a barrier and hillside trees, so a course still works anywhere.
  // wall: 0 the default (Wide), 1 to 4 Tight, Normal, Wide, Very wide. The course file carries it in the pieces' flags.
  // kerbs: 0 none, 1 on the inside of each corner, 2 both sides. sand: the map's own run-off pieces in corners (Normal barrier only).
  // arrows: arrow boards on the outside of each corner, just behind the wall (rail_open.cpp builds them).
  const packSide = o => (o.barrier || 0) + 4 * (o.grass ? 0 : 1) + 8 * (o.trees || 0) + 32 * (o.rocks || 0) + 128 * (o.wall || 0) + 1024 * (o.kerbs || 0) + 4096 * (o.sand ? 1 : 0) + 8192 * (o.arrows ? 1 : 0);
  const unpackSide = z => { const v = z >> 8; return { barrier: v & 3, grass: !(v & 4), trees: (v >> 3) & 3, rocks: (v >> 5) & 3, wall: (v >> 7) & 7, kerbs: (v >> 10) & 3, sand: (v >> 12) & 1, arrows: (v >> 13) & 1 }; };
  // The two roadside models that carry the arrow boards, left then right: cliff pieces no zone or item lays, which
  // rail_open.cpp turns into copies of Death Valley's own arrow boards. Death Valley only (Eifel and Andalusia were tried
  // and shelved). They're placed unturned on both sides, as the boards in them are already made for their side. Corners
  // tighter than this get them.
  const ARROW_HOSTS = { deathvalley: ["DR_AutoCliff_L_S_b", "DR_AutoCliff_R_S_b"] };
  const ARROW_RADIUS = 250;
  function arrowUnits(s) {
    if (s.arrowUnits !== undefined) return s.arrowUnits;
    const names = ARROW_HOSTS[s.key], found = {};
    if (names) for (const n in s.groups) for (const i of s.groups[n].itemTransitionDeco || []) if (names.indexOf(i.name) >= 0 && s.units[i.uuid]) found[i.name] = i.uuid;
    const ids = names ? names.map(n => found[n]) : [];
    return s.arrowUnits = ids.length === 2 && ids.every((id, side) => id && s.units[id].dt[side] >= 2) ? ids : null;
  }
  // The wall's distance past the road's edge for each choice, as runtime/core/rail_open.cpp stands it.
  const WALLS = [null, 1.5, 4, 7, 10], DEFAULT_WALL = 3;
  const wallOf = set => !set || !set.barrier ? 5 : set.barrier === 1 ? 1.5 : WALLS[set.wall || DEFAULT_WALL];
  function trackside(s) {
    if (s.trackside !== undefined) return s.trackside;
    const used = {};
    for (const n in s.groups) for (const list of ["itemTransition", "itemLoop", "itemRandom", "itemRight", "itemLeft", "itemTransitionDeco"]) for (const i of s.groups[n][list] || []) used[i.uuid] = 1;
    const spare = Object.keys(s.units).filter(id => { const u = s.units[id]; return !used[id] && u.kind === 0 && !u.dt[0] && !u.dt[1]; });
    const ofKind = (k, test) => Object.keys(s.units).filter(id => s.units[id].kind === k && test(s.units[id]));
    let out = null;
    if ((s.key === "eifel" || s.key === "eifel_flat") && spare.length >= 2) {
      const spareCorners = Object.keys(s.groups).map(n => s.groups[n]).filter(g => g.attr === 11 && g.itemLoop.length);
      if (spareCorners.length > 1) out = { open: spare[1], bare: spare[0], close: spareCorners[1].itemLoop[0].uuid,
        trees: { 1: ofKind(17, u => u.len === 100), 2: ofKind(2, u => u.dt[0] === 4 || u.dt[1] === 4), 3: ofKind(2, u => u.dt[0] === 3) },
        rocks: { 1: ofKind(9, u => u.len === 100), 2: ofKind(9, u => u.len === 50).slice(0, 1), 3: ofKind(9, u => u.len === 50).slice(1, 2) } };
    } else if (s.key === "andalusia" && spare.length >= 3) {
      out = { open: spare[1], bare: spare[0], close: spare[2], rocks: { 1: ofKind(8, u => u.dt[0] === 2), 2: ofKind(8, u => u.dt[0] === 4), 3: ofKind(8, u => u.dt[0] === 3) } };
    }
    return s.trackside = out;
  }
  function settingsGroup(s, z) {
    const set = unpackSide(z), t = trackside(s);
    if (!t || !set.barrier) return null;
    const uuid = set.barrier === 1 ? t.close : set.grass ? t.open : t.bare;
    return { attr: z & 255, itemRandom: [], itemLoop: [{ uuid, flip: 0, attr: z & 255, wall: set.barrier === 2 ? set.wall || DEFAULT_WALL : 0 }], itemTransition: [] };
  }
  function paintAt(c, L, at) {
    if (!c.paint) return null;
    const f = at / L.length;
    for (const p of c.paint) if (f >= p.a && f < p.b) return p.z;
    return null;
  }
  function occupied(s, road) {
    const occ = [[[], []], [[], []]];
    for (const q of road.list) {
      const u = s.units[q.uuid], len = q.b - q.a, k = len / u.len;
      [u.dA, u.dB].forEach((d, lane) => {
        const w = d.map(v => v * k), o = q.flag & 1 ? [len - w[3], len - w[2], len - w[1], len - w[0]] : w;
        for (const side of [0, 1]) {
          const from = o[side * 2], to = o[side * 2 + 1];
          if (from > 0) occ[side][lane].push([q.a, q.a + Math.min(from, len)]);
          if (to < len - 0.01) occ[side][lane].push([q.a + Math.max(to, 0), q.b]);
        }
      });
    }
    return occ;
  }
  const clear = (list, a, b) => list.every(r => b <= r[0] + 1.5 || a >= r[1] - 1.5);  // a little give: a file's neighbours touch, and its slopes shorten them on the map
  // The lanes a unit needs: its own, and for a gate across the road, lane A on both sides.
  function needs(u, side) {
    const n = lanesOf(u, side).map(l => [side, l]);
    if (isGate(u)) { const o = 1 - side; if (!n.some(x => x[0] === o && x[1] === 0)) n.push([o, 0]); if (!n.some(x => x[0] === side && x[1] === 0)) n.push([side, 0]); }
    return n;
  }
  function fits(s, L, occ, taken, u, side, a, b) {
    if (!u.dt[side] || a < 0 || b > L.length) return false;
    return needs(u, side).every(([sd, l]) => clear(occ[sd][l], a, b) && clear(taken[sd][l], a, b));
  }
  function mark(u, side, taken, a, b) { for (const [sd, l] of needs(u, side)) taken[sd][l].push([a, b]); }
  const emptyLanes = () => [[[], []], [[], []]];
  const item = (s, uuid, side, a, b) => ({ uuid, side, a, b, rot: s.units[uuid].rot[side] || 0, track: s.units[uuid].dt[side] - 2 + side * 3 });

  // Trackside decorations: the ones placed by hand, then the stretch's group fills in at density 0..1.
  function decos(c, s, L, road, r) {
    const res = [], d = c.deco === undefined ? 0.6 : c.deco;
    const occ = occupied(s, road), taken = emptyLanes();
    let dropped = 0;
    (c.items || []).forEach((it, idx) => {
      const u = s.units[it.u];
      if (!u) { dropped++; return; }
      const mid = it.f * L.length, a = mid - u.len / 2, b = mid + u.len / 2;
      if (it.ft !== undefined && c.keep && c.keep.sig === sigOf(c)) {  // an opened file's own object, where the file has it
        res.push({ uuid: it.u, side: it.side, a, b, rot: it.fr, track: it.ft, hand: idx });
        return;
      }
      if (res.length >= MAX_OBJECTS || !fits(s, L, occ, taken, u, it.side, a, b)) { dropped++; return; }
      mark(u, it.side, taken, a, b);
      res.push(Object.assign(item(s, it.u, it.side, a, b), { hand: idx }));
    });
    // Curbing: 25 m pieces on the road's edge, which have their own lane (6 left, 7 right). Never on the home straight.
    const noCurb = c.loop ? road.list.filter(x => x.flag & 2).reduce((a, x) => Math.max(a, x.b), 0) : 0;
    const curbs = [[], []];
    // a painted stretch's kerbs: along each corner, on the inside (cw is a left turn) or both sides
    const autoCurbs = [];
    for (const p of L.pieces) {
      if (p.kind !== "arc" || p.part !== 1) continue;
      const len = p.len * 2, mid = p.s + p.len, pz = paintAt(c, L, mid), set = pz === null ? null : unpackSide(pz);
      if (!set || !set.kerbs) continue;
      const inside = p.cw ? 0 : 1;
      for (const side of set.kerbs === 2 ? [inside, 1 - inside] : [inside]) autoCurbs.push({ side, f: mid / L.length, len, auto: true });
    }
    (c.curbs || []).concat(autoCurbs).forEach(cb => {
      const id = curbUnit(s, cb.side), u = s.units[id];
      if (!u) { if (!cb.auto) dropped++; return; }
      const n = Math.max(1, Math.round((cb.len || 100) / u.len)), from = cb.f * L.length - n * u.len / 2;
      for (let k = 0; k < n; k++) {
        const a = from + k * u.len, b = a + u.len;
        if (a < noCurb || b > L.length || res.length >= MAX_OBJECTS || !clear(curbs[cb.side], a, b)) continue;
        curbs[cb.side].push([a, b]);
        res.push({ uuid: id, side: cb.side, a, b, rot: u.rot[cb.side] || 0, track: 6 + cb.side, curb: true });
      }
    });
    // a painted stretch's arrow boards: along the outside of each corner, not with its run-off, which has its own barrier
    const arrows = arrowUnits(s);
    for (const p of arrows ? L.pieces : []) {
      if (p.kind !== "arc" || p.part !== 1 || p.r >= ARROW_RADIUS) continue;
      const len = p.len * 2, mid = p.s + p.len, pz = paintAt(c, L, mid), set = pz === null ? null : unpackSide(pz);
      if (!set || !set.arrows || set.sand) continue;
      const side = p.cw ? 1 : 0, id = arrows[side], u = s.units[id];
      const n = Math.max(1, Math.round(len / u.len)), from = mid - n * u.len / 2;
      for (let k = 0; k < n; k++) {
        const a = from + k * u.len, b = a + u.len;
        if (a < noCurb || b > L.length || res.length >= MAX_OBJECTS) continue;
        mark(u, side, taken, a, b);
        res.push(Object.assign(item(s, id, side, a, b), { rot: 0, arrows: true }));
      }
    }
    const handTaken = taken.map(x => x.map(y => y.slice()));
    const pieceAtS = at => { for (const p of L.pieces) if (at <= p.s + p.len) return pointAt(p, (at - p.s) / p.len); return L.start; };
    const home = groupFor(s, 8);
    const skipUntil = c.loop && home ? road.list.filter(x => x.flag & 2).reduce((a, x) => Math.max(a, x.b), 0) : 0;
    // automatic objects stay out of tight corners, where their lanes swing over the road
    const tightSpans = L.pieces.filter(p => p.kind === "arc" && p.r < 40).map(p => [p.s - 10, p.s + p.len + 10]);
    // a painted stretch's own trees and rocks. Near and all rocks stand just behind the wall (rail_open.cpp), but with the normal
    // barrier Near trees are Middle, and Middle trees stand still at 5 m past the edge, so behind a Wide or Very wide wall they're Far.
    const ownObjects = (pz, side) => {
      const t = trackside(s), set = pz === null ? null : unpackSide(pz);
      if (!t || !set) return [];
      const tr = set.trees === 1 && !set.barrier ? 2 : set.trees === 2 && wallOf(set) >= 7 ? 3 : set.trees;
      const tree = t.trees && t.trees[tr], rock = t.rocks && t.rocks[set.rocks];
      return [[tree, 100], [rock, 90]].filter(x => x[0]).map(([list, gap]) => [list.filter(id => s.units[id].dt[side] >= 2), gap]).filter(x => x[0].length);
    };
    for (const side of [0, 1]) {
      for (const lane of [0, 1]) {   // trees and rocks may share ground, so each only keeps clear of its own and of hand-placed items
        const own = emptyLanes();
        let v = skipUntil + 20;
        while (v < L.length - 60 && res.length < MAX_OBJECTS) {
          const pz = paintAt(c, L, v), entry = ownObjects(pz, side)[lane];
          if (!entry) { v += 20; continue; }
          const id = entry[0][Math.floor(r() * entry[0].length)], un = s.units[id];
          const blocked = tightSpans.some(t => v + un.len > t[0] && v < t[1]) || !needs(un, side).every(([sd, l]) => clear(handTaken[sd][l], v, v + un.len) && clear(own[sd][l], v, v + un.len));
          if (v + un.len > L.length - 10 || paintAt(c, L, v + un.len - 1) !== pz || blocked) { v += 20; continue; }
          mark(un, side, own, v, v + un.len);
          res.push(item(s, id, side, v, v + un.len));
          v += un.len + (entry[1] === 90 ? 30 + r() * 80 : 0);
        }
      }
    }
    for (const side of d > 0 ? [0, 1] : []) {
      let v = skipUntil + 20;
      while (v < L.length - 60 && res.length < MAX_OBJECTS) {
        const q = pieceAtS(v), pz = paintAt(c, L, v), zv = pz !== null ? pz & 255 : zone(s, q.x, q.y);
        const g = (zv < 254 && groupFor(s, zv)) || groupFor(s, 9) || groupFor(s, 7);
        const list = (g ? (side ? g.itemRight : g.itemLeft) : []).filter(i => { const u = s.units[i.uuid]; return u && u.dt[side] >= 2; });
        if (!list.length || r() > d || (pz !== null && pz >> 8)) { v += 60; continue; }
        let u = r(), tot = 0;
        for (const i of list) tot += i.p;
        let it = list[0];
        for (const i of list) { u -= i.p / tot; if (u <= 0) { it = i; break; } }
        const un = s.units[it.uuid];
        if (v + un.len > L.length - 10 || tightSpans.some(t => v + un.len > t[0] && v < t[1]) || !fits(s, L, occ, taken, un, side, v, v + un.len)) { v += 20; continue; }
        mark(un, side, taken, v, v + un.len);
        res.push(item(s, it.uuid, side, v, v + un.len));
        v += un.len;
      }
    }
    res.sort((x, y) => x.a - y.a);
    return { list: res, occ, handTaken, dropped };
  }

  function curbUnit(s, side) { return Object.keys(s.units).find(id => s.units[id].kind === 6 && s.units[id].dt[side] === 1); }

  // The nearest free place for a hand-placed object to this centre, or null. skip: an item's index to leave out, when moving it.
  function findSpot(c, s, b, uuid, side, mid, skip) {
    const u = s.units[uuid], L = b.L;
    if (!u || !b.occ || !u.dt[side]) return null;
    const taken = emptyLanes();
    (c.items || []).forEach((it, i) => {
      const o = s.units[it.u];
      if (i !== skip && o) { const m = it.f * L.length; mark(o, it.side, taken, m - o.len / 2, m + o.len / 2); }
    });
    for (let off = 0; off <= Math.max(u.len * 1.5, 30); off += 5) {
      for (const at of off ? [mid - off, mid + off] : [mid]) {
        if (fits(s, L, b.occ, taken, u, side, at - u.len / 2, at + u.len / 2)) return at;
      }
    }
    return null;
  }

  // ---- checks --------------------------------------------------------------------------------
  const BRIDGE_CLEARANCE = 6;  // metres between two stretches of road that cross
  // Without the launcher's Long courses setting the game can crash while loading a long or winding course: its collision tree
  // outgrows a fixed array (tools/patch_course_tree.py). These are the lengths raced safely without it. With it, 33 km loads
  // on Eifel and Eifel Flat, and 40 and 50 km crash while loading whatever the setting. editor_host.inc's save_refusal holds the same limits.
  const MAX_LENGTH = 33000;
  let longCourses = null;   // the setting, or null when the PC can't be reached to ask
  const setLongCourses = v => { longCourses = v; };
  const safeLength = (s, c) => s && s.key === "eifel_flat" ? 15000 : c && c.pts.length > 30 ? 18000 : 30000;
  const lengthLimit = (s, c) => longCourses ? MAX_LENGTH : safeLength(s, c);
  // Raced at every road width: 15 m is clean. The game itself still loads and drives 8 m, but roadside objects then stand across the road.
  const minRadius = () => 15;
  function check(c, s, L, z) {
    const problems = [], warnings = [], result = { problems, warnings, spans: [] };
    const P = c.pts;
    if (P.length < (c.loop ? 3 : 2)) { problems.push("Add more points: a course needs at least " + (c.loop ? 3 : 2) + "."); return result; }
    const first = L.pieces[0];
    if (!first || first.kind !== "line") problems.push("The course has to start on a straight.");
    const homeG = groupFor(s, c.loop ? 8 : 15);
    const want = homeG ? homeG.itemTransition.reduce((a, i) => a + s.units[i.uuid].len, 0) : 0;
    if (c.loop && first && first.len < want * 0.7) problems.push("The home straight is " + Math.round(first.len) + " m. It needs at least " + Math.round(want * 0.7) + " m.");
    const minLen = c.loop ? Math.max(want * 1.5, 1000) : 1000;
    if (L.length < minLen) problems.push("The course is " + Math.round(L.length) + " m. It needs at least " + Math.round(minLen) + " m.");
    const spans = [];   // the stretches to show in red: {a, b, kind} in metres along the road
    const minR = minRadius(s, c.width);
    let tight = 0, clipped = 0;
    for (const q of L.corners) if (q) { if (q.r < minR) tight++; if (q.clipped) clipped++; }
    for (const p of L.pieces) if (p.kind === "arc" && p.r < minR) spans.push({ a: p.s, b: p.s + p.len, kind: "tight" });
    if (tight) problems.push(tight + (tight > 1 ? " corners are" : " corner is") + " too tight: the radius has to be at least " + Math.round(minR) + " m.");
    if (clipped) warnings.push(clipped + (clipped > 1 ? " corners were" : " corner was") + " shrunk to fit between its neighbours.");
    // outside the area, and crossing itself
    const samp = [];
    for (const p of L.pieces) { const n = Math.max(1, Math.ceil(p.len / 20)); for (let k = 0; k < n; k++) { const q = pointAt(p, k / n); q.s = p.s + p.len * k / n; samp.push(q); } }
    let out = 0, noEntry = 0;
    const b = s.bounds, m = 50;
    const mark = (at, kind) => { const l = spans[spans.length - 1]; if (l && l.kind === kind && at - l.b < 45) l.b = at + 20; else spans.push({ a: at, b: at + 20, kind }); };
    for (const q of samp) {
      if (q.x < b[0] + m || q.x > b[2] - m || q.y < b[1] + m || q.y > b[3] - m) { out++; mark(q.s, "out"); }
      else if (zone(s, q.x, q.y) === 254) { noEntry++; mark(q.s, "off"); }
    }
    if (out) problems.push("Part of the course is outside this scenery's area.");
    if (noEntry) (c.freeArea ? warnings : problems).push("About " + Math.round(noEntry * 20) + " m of the course is in the no-entry area (shown dark red).");
    const gap = c.width + 10;
    const zAlong = at => { const f = at / L.length * (z.length - 1), k = Math.min(Math.floor(f), z.length - 2); return z[k] + (z[k + 1] - z[k]) * (f - k); };
    const hits = [];
    for (let i = 0; i < samp.length; i += 2)
      for (let j = i + 6; j < samp.length; j += 2) {
        if (c.loop && i + samp.length - j < 6) continue;
        if (Math.hypot(samp[i].x - samp[j].x, samp[i].y - samp[j].y) < gap && !(z && Math.abs(zAlong(samp[i].s) - zAlong(samp[j].s)) >= BRIDGE_CLEARANCE)) { hits.push(samp[i].s, samp[j].s); break; }
      }
    if (hits.length) problems.push("The course crosses or touches itself. Roads must stay " + Math.round(gap) + " m apart.");
    hits.sort((u, v) => u - v);
    for (const h of hits) mark(h, "overlap");
    const lim = lengthLimit(s, c);
    if (L.length > MAX_LENGTH) problems.push("The course is " + (L.length / 1000).toFixed(1) + " km. The limit is " + MAX_LENGTH / 1000 + " km.");
    else if (L.length > lim) (longCourses === false ? problems : warnings).push("The course is " + (L.length / 1000).toFixed(1) + " km. Over " + lim / 1000 + " km here, it needs Long courses on in the launcher's Track Editor page, or the game may crash while loading it.");
    if (L.length > lim) spans.push({ a: lim, b: L.length, kind: "long" });
    result.spans = spans;
    if (z) {
      let grade = 0;
      for (let i = 1; i < z.length; i++) grade = Math.max(grade, Math.abs(z[i] - z[i - 1]) / DIV);
      if (grade > 0.25) warnings.push("Steepest slope is " + Math.round(grade * 100) + "%. Over 25% is hard to drive.");
    }
    return result;
  }

  // ---- the file ------------------------------------------------------------------------------
  function build(c, s) {
    const L = layout(c);
    if (!L.pieces.length) return { L, stats: { length: 0, corners: 0, straight: 0, elevation: 0, points: c.pts.length }, check: check(c, s, L) };
    const z = heights(c, s, L);
    const r = rng(c.seed || 1234567);
    const road = roads(c, s, L, r);
    const deco = decos(c, s, L, road, r);
    // along the course in 3D, per piece
    let idx = 0, v = 0, total = 0;
    const rows = [];
    const bank = c.bank === undefined ? 1 : c.bank;
    const banks = [];
    for (let i = 0; i < L.pieces.length; i++) {
      const p = L.pieces[i];
      const b = p.kind === "arc" ? (p.cw ? -1 : 1) * Math.min(4, 180 * bank / Math.max(p.r, 20)) * Math.min(bank, 1) : 0;
      banks.push(b);
    }
    const trans = [];
    for (let i = 0; i < L.pieces.length; i++) {
      const next = L.pieces[(i + 1) % L.pieces.length];
      const here = L.pieces[i];
      const same = banks[i] === banks[(i + 1) % banks.length];
      trans.push(same ? 0 : Math.min(15, here.len * 0.4, next.len * 0.4));
    }
    const vTable = [];
    for (let i = 0; i < L.pieces.length; i++) {
      const p = L.pieces[i];
      let vlen = 0;
      const step = p.len / p.div;
      for (let k = 0; k < p.div; k++) {
        const a = z[idx + k], d = z[idx + k + 1];
        vlen += Math.hypot(step, d - a);
      }
      const prev = c.loop || i > 0 ? trans[(i - 1 + trans.length) % trans.length] : 0;
      const next = c.loop || i < L.pieces.length - 1 ? trans[i] : 0;
      rows.push([banks[i], prev, next, p.div, idx, v, vlen]);
      vTable.push([p.s, p.len, v, vlen]);
      v += vlen;
      idx += p.div;
    }
    total = v;
    const to3d = s0 => {
      for (const t of vTable) if (s0 <= t[0] + t[1]) return t[2] + (s0 - t[0]) / t[1] * t[3];
      return total;
    };
    const cps = [];
    cps.push([0, L.pieces[0].x0, L.pieces[0].y0, 0, 0]);
    for (const p of L.pieces) {
      if (p.kind === "line") cps.push([0, p.x1, p.y1, 0, 0]);
      else cps.push([(p.cw ? 0x80000000 : 0) + p.part, p.x1, p.y1, p.cx, p.cy]);
    }
    if (c.loop) { const l = cps[cps.length - 1]; l[1] = L.pieces[0].x0; l[2] = L.pieces[0].y0; }
    const checks = [];
    let next = 1000;
    for (const p of L.pieces) { const at = to3d(p.s); if (at >= next) { checks.push(at); next = at + 1000; } }
    if (!checks.length) checks.push(c.loop ? total / 2 : (to3d(road.startPos) + to3d(road.goalPos)) / 2);
    const rr = road.list.map(q => ({ uuid: q.uuid, flag: q.flag, a: to3d(q.a), b: to3d(q.b) }));
    const dd = deco.list.map(q => ({ uuid: q.uuid, rot: q.rot, a: to3d(q.a), b: to3d(q.b), track: q.track }));
    let straight = 0;
    for (const p of L.pieces) if (p.kind === "line") straight = Math.max(straight, p.len);
    const hi = Math.max(...z), lo = Math.min(...z);
    let corners = 0;
    for (const q of L.corners) if (q) corners++;
    const checked = check(c, s, L, z);
    if (deco.dropped) checked.warnings.push(deco.dropped + (deco.dropped > 1 ? " objects don't" : " object doesn't") + " fit where they are now, so " + (deco.dropped > 1 ? "they" : "it") + " won't be built.");
    return {
      L, z, cps, banks: rows, heights: z, checks, roads: rr, decos: dd, total, straight, range: hi - lo, cornerCount: corners,
      start: to3d(road.startPos), goal: c.loop ? 0 : to3d(road.goalPos), startFlat: road.startPos, homeEnd: c.loop ? road.list.filter(x => x.flag & 2).reduce((a, x) => Math.max(a, x.b), 0) : 0,
      stats: { length: total, corners, straight, elevation: hi - lo, points: c.pts.length, objects: dd.length },
      check: checked, placed: deco.list, occ: deco.occ,
    };
  }
  function toFile(c, s, b) {
    const hdr = 0x4C + 80;
    const size = hdr + b.cps.length * 20 + b.banks.length * 28 + b.heights.length * 4 + b.checks.length * 4 + b.roads.length * 20 + b.decos.length * 24;
    const d = new DataView(new ArrayBuffer(size));
    "GT6TED".split("").forEach((ch, i) => d.setUint8(i, ch.charCodeAt(0)));
    let o = 8;
    const u = v => { d.setUint32(o, v >>> 0); o += 4; }, f = v => { d.setFloat32(o, v); o += 4; }, q = v => { d.setBigUint64(o, BigInt(v)); o += 8; };
    u(104); u(s.id); f(c.width); f(8); f(12); f(b.total); u(DATETIME); u(c.loop ? 1 : 0); u(0); u(0); f(b.straight); f(b.range); u(b.cornerCount);
    f(b.goal); f(b.start); u(0); u(0);
    const tables = [b.cps.length, 0, 0, 0, b.banks.length, b.heights.length, b.checks.length, b.roads.length, b.decos.length];
    const sizes = [20, 0, 0, 0, 28, 4, 4, 20, 24];
    let at = hdr;
    tables.forEach((n, i) => { u(at); u(n); at += n * sizes[i]; });
    o = hdr;
    for (const r of b.cps) { u(r[0]); f(r[1]); f(r[2]); f(r[3]); f(r[4]); }
    for (const r of b.banks) { f(r[0]); f(r[1]); f(r[2]); u(r[3]); u(r[4]); f(r[5]); f(r[6]); }
    for (const h of b.heights) f(h);
    for (const v of b.checks) f(v);
    for (const r of b.roads) { q(r.uuid); u(r.flag); f(r.a); f(r.b); }
    for (const r of b.decos) { q(r.uuid); u(r.rot); f(r.a); f(r.b); u(r.track); }
    return new Uint8Array(d.buffer);
  }
  // ---- reading a .ted file back -----------------------------------------------------------------
  const THEME_IDS = { 1: "deathvalley", 2: "eifel", 3: "andalusia", 5: "eifel_flat" };
  function parseFile(bytes) {
    const d = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    if (bytes.length < 0x80 || String.fromCharCode(...bytes.subarray(0, 6)) !== "GT6TED") throw new Error("that isn't a course file");
    const tab = [];
    for (let i = 0; i < 9; i++) tab.push([d.getUint32(0x4C + i * 8), d.getUint32(0x50 + i * 8)]);
    const rows = (i, size, read) => { const [off, n] = tab[i], out = []; if (off + n * size > bytes.length) throw new Error("that course file is cut short"); for (let k = 0; k < n; k++) out.push(read(off + k * size)); return out; };
    return {
      version: d.getUint32(8), scenery: d.getUint32(12), width: d.getFloat32(16), total: d.getFloat32(28), loop: d.getUint32(36) !== 0,
      start: d.getFloat32(64), goal: d.getFloat32(60),
      cps: rows(0, 20, o => { const t = d.getUint32(o); return { type: t & 3, cw: t >>> 31, x: d.getFloat32(o + 4), y: d.getFloat32(o + 8), cx: d.getFloat32(o + 12), cy: d.getFloat32(o + 16) }; }),
      banks: rows(4, 28, o => ({ bank: d.getFloat32(o), div: d.getUint32(o + 12), idx: d.getUint32(o + 16), v: d.getFloat32(o + 20), vlen: d.getFloat32(o + 24) })),
      heights: rows(5, 4, o => d.getFloat32(o)),
      roads: rows(7, 20, o => ({ uuid: d.getBigUint64(o).toString(), flag: d.getUint32(o + 8), a: d.getFloat32(o + 12), b: d.getFloat32(o + 16) })),
      decos: rows(8, 24, o => ({ uuid: d.getBigUint64(o).toString(), rot: d.getUint32(o + 8), a: d.getFloat32(o + 12), b: d.getFloat32(o + 16), track: d.getUint32(o + 20) })),
    };
  }
  // The file's road as pieces in map distance, each with its share of the 3D distance the other tables use.
  function filePieces(F) {
    const out = [];
    let flat = 0;
    for (let i = 1; i < F.cps.length; i++) {
      const a = F.cps[i - 1], q = F.cps[i], arc = q.type === 1 || q.type === 2, bk = F.banks[i - 1] || { vlen: 0, v: 0 };
      let p;
      if (arc) {
        const r = Math.hypot(q.x - q.cx, q.y - q.cy), a0 = Math.atan2(a.y - q.cy, a.x - q.cx);
        let da = Math.atan2(q.y - q.cy, q.x - q.cx) - a0;
        while (da > Math.PI) da -= 2 * Math.PI;
        while (da < -Math.PI) da += 2 * Math.PI;
        p = { arc: true, r, cx: q.cx, cy: q.cy, a0, da, x0: a.x, y0: a.y, x1: q.x, y1: q.y, len: Math.abs(da) * r };
      } else p = { arc: false, x0: a.x, y0: a.y, x1: q.x, y1: q.y, len: Math.hypot(q.x - a.x, q.y - a.y) };
      p.s = flat; p.v = bk.v; p.vlen = bk.vlen; p.bank = bk.bank; p.div = bk.div; p.idx = bk.idx;
      flat += p.len;
      out.push(p);
    }
    return { pieces: out, length: flat };
  }
  // Turns a parsed file back into a course this editor can work on: anchors, heights, items, curbing and painted zones.
  // Corners here are single arcs, so a file's two-part corner with different radii becomes two corners side by side.
  function fileToCourse(F, s, name) {
    const fp = filePieces(F), P = fp.pieces, notes = [];
    if (!P.length) throw new Error("that course file has no road in it");
    // arcs that belong together: the same centre and radius, one after another
    const parts = [];
    for (const p of P) {
      const l = parts[parts.length - 1];
      if (p.arc && l && l.arc && Math.hypot(l.cx - p.cx, l.cy - p.cy) < 0.5 && Math.abs(l.r - p.r) < 0.5 && Math.sign(l.da) === Math.sign(p.da)) { l.da += p.da; l.x1 = p.x1; l.y1 = p.y1; }
      else parts.push(Object.assign({}, p));
    }
    const corners = [];
    for (const a of parts) {
      if (!a.arc) { corners.push(null); continue; }
      // a corner with too much turn in it for one anchor (its tangents would hardly meet) goes in as two
      const n = Math.abs(a.da) > 2.7 ? 2 : 1;
      for (let i = 0; i < n; i++) {
        const half = a.da / n / 2, mid = a.a0 + a.da * (i + 0.5) / n, k = a.r / Math.cos(half);
        corners.push({ x: a.cx + k * Math.cos(mid), y: a.cy + k * Math.sin(mid), r: a.r });
      }
    }
    const first = P[0], last = P[P.length - 1], pts = [];
    const add = (x, y, r) => pts.push({ x, y, r: Math.round(r * 10) / 10 || 60, dz: 0 });
    if (!F.loop) add(first.x0, first.y0, 60);
    else if (!corners[corners.length - 1]) add(first.x0, first.y0, 60);  // a road that runs straight through the start
    for (const q of corners) if (q) add(q.x, q.y, q.r);
    if (!F.loop) add(last.x1, last.y1, 60);
    else if (corners[corners.length - 1]) pts.unshift(pts.pop());          // the anchor before the home straight comes first
    if (pts.length < 2) throw new Error("that course has too little road in it");
    const c = { name, theme: s.key, loop: F.loop, width: F.width, bank: 0.5, deco: 0, smooth: 10, flat: false, seed: 1234567, pts, items: [], paint: [], curbs: [] };
    // bank: the setting closest to what the file has in its corners
    const bs = P.filter(p => p.arc && p.r > 0).map(p => Math.abs(p.bank));
    if (bs.length) { const ok = P.filter(p => p.arc && p.r > 45); if (ok.length) { const v = ok.map(p => Math.abs(p.bank) * p.r / 180).sort((a, b) => a - b)[ok.length >> 1]; c.bank = Math.round(Math.min(1, Math.sqrt(Math.max(0, v))) * 20) / 20; } }
    // heights: kept as the file has them, along the road
    const N = Math.max(8, Math.ceil(fp.length / DIV));
    const prof = new Array(N + 1);
    const zAt = at => {
      for (const p of P) if (at <= p.s + p.len || p === last) {
        const t = Math.max(0, Math.min(1, (at - p.s) / (p.len || 1))) * p.div, i = Math.min(Math.floor(t), p.div - 1), u = t - i;
        const a = F.heights[p.idx + i], b = F.heights[p.idx + i + 1];
        return b === undefined ? a : a + (b - a) * u;
      }
      return 0;
    };
    for (let i = 0; i <= N; i++) prof[i] = Math.round(zAt(fp.length * i / N) * 100) / 100;
    c.prof = prof;
    // 3D distance to a fraction of the road
    const frac = v => {
      for (const p of P) if (v <= p.v + p.vlen || p === last) return Math.max(0, Math.min(1, (p.s + (v - p.v) / (p.vlen || 1) * p.len) / fp.length));
      return 1;
    };
    // objects and curbing
    const runs = [[], []], arrowSpans = [], arrowIds = arrowUnits(s) || [];
    let unknown = 0;
    for (const o of F.decos) {
      const u = s.units[o.uuid];
      if (!u) { unknown++; continue; }
      if (arrowIds.indexOf(o.uuid) >= 0) { arrowSpans.push([frac(o.a), frac(o.b)]); continue; }
      if (o.track === 6 || o.track === 7 || u.kind === 6) { runs[o.track === 7 ? 1 : 0].push([frac(o.a), frac(o.b)]); continue; }
      if (OBJECT_NAMES[u.kind]) c.items.push({ u: o.uuid, k: u.kind, side: o.track >= 3 ? 1 : 0, f: frac((o.a + o.b) / 2), ft: o.track, fr: o.rot });
      else unknown++;
    }
    runs.forEach((list, side) => {
      list.sort((a, b) => a[0] - b[0]);
      let cur = null;
      const end = () => { if (cur) c.curbs.push({ f: (cur[0] + cur[1]) / 2, side, len: Math.max(25, Math.round((cur[1] - cur[0]) * fp.length)) }); };
      for (const r of list) { if (cur && r[0] - cur[1] < 5 / fp.length) cur[1] = Math.max(cur[1], r[1]); else { end(); cur = r.slice(); } }
      end();
    });
    // road pieces: whichever style each one belongs to, as painted stretches. Corner and start pieces come back by themselves.
    const attrOf = {};
    for (const g in s.groups) for (const list of ["itemRandom", "itemLoop"]) for (const i of s.groups[g][list] || []) attrOf[i.uuid] = i.attr !== undefined ? i.attr : s.groups[g].attr;
    const ts = trackside(s);
    if (ts) { attrOf[ts.open] = 9 + 256 * packSide({ barrier: 2, grass: true }); attrOf[ts.bare] = 9 + 256 * packSide({ barrier: 2, grass: false }); attrOf[ts.close] = 9 + 256 * packSide({ barrier: 1, grass: false }); }
    const styles = zoneStyles(s).map(x => x.attr), road = F.roads.slice().sort((a, b) => a.a - b.a);
    let missing = 0;
    for (const q of road) {
      if (!s.units[q.uuid]) missing++;
      const z0 = attrOf[q.uuid], z = z0 !== undefined && z0 >> 8 && unpackSide(z0).barrier === 2 ? z0 + 256 * 128 * ((q.flag >> 8) & 7) : z0;  // a no-barrier piece's wall
      if (q.flag & 2 || z === undefined || styles.indexOf(z & 255) < 0) continue;
      const a = frac(q.a), b = frac(q.b), l = c.paint[c.paint.length - 1];
      // only what differs from what this spot would get by itself
      const at = (a + b) / 2 * fp.length, pc = P.find(p => at <= p.s + p.len) || last, t = (at - pc.s) / (pc.len || 1);
      const mx = pc.arc ? pc.cx + pc.r * Math.cos(pc.a0 + pc.da * t) : pc.x0 + (pc.x1 - pc.x0) * t, my = pc.arc ? pc.cy + pc.r * Math.sin(pc.a0 + pc.da * t) : pc.y0 + (pc.y1 - pc.y0) * t;
      const zv = zone(s, mx, my), auto = zv < 254 && groupFor(s, zv) ? zv : groupFor(s, 9) ? 9 : 7;
      if (z === auto) continue;
      if (l && l.z === z && a - l.b < 1e-4) l.b = b; else c.paint.push({ a, b, z });
    }
    // arrow boards come back as the setting on the stretch they stand beside, or on a stretch of its own
    for (const [a, b] of arrowSpans) {
      const m = (a + b) / 2, on = c.paint.find(p => m >= p.a && m < p.b);
      if (on) { if (!unpackSide(on.z).arrows) on.z += 256 * 8192; continue; }
      const at = m * fp.length, pc = P.find(p => at <= p.s + p.len) || last, t = (at - pc.s) / (pc.len || 1);
      const mx = pc.arc ? pc.cx + pc.r * Math.cos(pc.a0 + pc.da * t) : pc.x0 + (pc.x1 - pc.x0) * t, my = pc.arc ? pc.cy + pc.r * Math.sin(pc.a0 + pc.da * t) : pc.y0 + (pc.y1 - pc.y0) * t;
      const zv = zone(s, mx, my), auto = zv < 254 && groupFor(s, zv) ? zv : groupFor(s, 9) ? 9 : 7;
      const l = c.paint.find(p => p.z === auto + 256 * 8192 && Math.abs(p.b - a) < 1e-4);
      if (l) l.b = Math.max(l.b, b); else c.paint.push({ a: Math.max(0, a), b: Math.min(1, b), z: auto + 256 * 8192 });
    }
    c.paint.sort((x, y) => x.a - y.a);
    if (!missing) { c.keep = { list: road.map(q => ({ u: q.uuid, flag: q.flag, a: frac(q.a), b: frac(q.b) })), start: frac(F.start), goal: F.loop ? 0 : frac(F.goal) }; c.keep.sig = sigOf(c); }
    if (unknown) notes.push(unknown + (unknown > 1 ? " objects" : " object") + " this editor doesn't know were left out.");
    if (missing) notes.push(missing + " road pieces this scenery doesn't know were replaced.");
    return { course: c, notes, stats: { pieces: P.length, corners: corners.filter(q => q).length, items: c.items.length, curbs: c.curbs.length, paint: c.paint.length } };
  }
  // A file's own theme key, or null.
  const fileTheme = F => THEME_IDS[F.scenery] || null;

  return { decodeScenery, terrain, zone, layout, pointAt, build, check, toFile, objectKinds, zoneStyles, trackside, packSide, unpackSide, WALLS, DEFAULT_WALL, wallOf, findSpot, curbUnit, arrowUnits, MAX_OBJECTS, parseFile, fileToCourse, fileTheme, filePieces, THEME_IDS, minRadius, lengthLimit, setLongCourses };
})();
if (typeof module !== "undefined") module.exports = TedGen;
