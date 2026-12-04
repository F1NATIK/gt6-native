// Trackside settings for user-created tracks. A map's road models and their definitions (crs/rNNN.rmdl and .rdef) come from
// the player's own game files. After they load, and before the game bends them onto the road, this changes the road pieces
// no map zone lays, which only the editor's Barrier and Grass settings use, and some roadside objects no zone lays either.
// In these models x is sideways from the centre line, with the road's edge at 5 at any road width. tools/patch_rail_open.py
// makes the call.
//
// Walls: a no-barrier stretch's wall distance is in its road pieces' flags in the course file (bits 8-10, see the editor's
// tedgen.js). The game builds a course's walls one placed piece at a time (tools/patch_rail_walls.py), and rail_wall_line
// stands that piece's wall where its stretch wants it. The trees and rocks this moves stand just behind the widest wall
// they're used beside on that course: one model is drawn for all of them, so they can't each follow their own stretch.
#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "core/common.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"

namespace {
// Where a no-barrier stretch's wall stands: Tight, Normal, Wide, Very wide, that is 1.5, 4, 7 and 10 m past the road's edge.
// The game's own is at 10, 5 m past it.
const float kWallChoices[] = {6.5f, 9.0f, 12.0f, 15.0f};
const int kDefaultWall = 2;  // a stretch that doesn't say: Wide
const float kGameWallX = 10.0f;
const float kBarrierX = 6.6f;

struct Road {
    const char* model;
    bool hide_barrier;
    float move_barrier;  // or stand it this far out
    bool hide_grass;
    bool hide_extras;    // trees and signs built into the piece
    float wall = 6.5f;   // with a barrier: its wall, just inside it
};
const Road kRoads[] = {
    {"|GT_RAIL_OBJS_FOREST_NORMAL_C|", true, 0, false, false},  // no barrier, with grass
    {"|GT_RAIL_OBJS_FOREST_NORMAL_B|", true, 0, true, true},    // no barrier, no grass
    {"|GT_RAIL_OBJS_NARROW_L_M|", false, kBarrierX, true, true},  // barrier close to the road
    {"|R07_BANK_REPEAT|", true, 0, false, false},
    {"|R07_BANK_START|", true, 0, true, true},
    {"|R07_BANK_END|", false, 0, true, true, 7.7f},  // its own barrier is already close, at about 7.9
};
const char* const kBarrier[] = {"g_rail", "grail", "guardrail", "gurdrail"};
const char* const kGrass[] = {"grass", "flowers"};
const char* const kExtras[] = {"forestline", "group14", "tree_cmp", "tmp01_"};

// Objects to stand `behind` the wall. Some sit on a bank that goes, as they're used here on flat ground.
struct Object {
    const char* model;
    const char* part;     // the parts that move; the model's others stay, or go if hide_rest
    float behind;
    float drop;
    bool hide_rest;
};
const Object kObjects[] = {
    {"|GT_RAIL_OBJS_DECO_HILL_B_TREE_M|", "forest1", 0.5f, 4.9f, true},  // near trees
    {"|SR18_Rocks_2|", "rocks", 0.5f, 0, false},                         // near rocks
    {"|SR17_Rocks_1|", "rocks", 4.5f, 0, false},                         // middle rocks
    {"|SR19_Rocks_3|", "rocks", 13.5f, 0, false},                        // far rocks
};

struct Rocks { const char* model; float behind; };
const Rocks kBanks[] = {
    {"|GT_RAIL_OBJS_DECO_HILL_A_TREE_M|", 0.5f},   // near
    {"|GT_RAIL_OBJS_DECO_HILL_A_TREE_F|", 4.5f},   // middle
    {"|GT_RAIL_OBJS_DECO_HILL_A_TREE_B|", 11.5f},  // far
};

// Arrow boards for the outside of corners, on Death Valley: its corner pieces have real arrow boards (red_arrow), close to
// the road and inside the wall. Two roadside models that no zone or editor item lays are placed by the editor along corners
// instead, one for each side of the road, unturned: their first part becomes a copy of the boards for that side, and the
// rest is hidden. They stand just behind the widest wall beside them, like the rocks.
// (Boards on Eifel and Andalusia, drawn with Death Valley's picture, were tried and shelved: scratch/arrows.)
// Death Valley's vertex layout: 36 bytes, the normal at 12, map coordinates at 28 and 32.
struct ArrowLayout { u32 stride, normal, uv0, uv1; };
const ArrowLayout kDvLayout = {36, 12, 28, 32};
const char* const kArrowHost[2] = {"|DR_AutoCliff_L_S_b|", "|DR_AutoCliff_R_S_b|"};  // left, right
// each side's boards come from the corner turning the other way, whose outside they're on
const char* const kArrowFrom[2] = {"|R04_curve_R_repeat_100m|", "|R04_curve_L_repeat_100m|"};
const float kArrowBehind = 0.5f;

bool has(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }
template <size_t N> bool any(const std::string& s, const char* const (&list)[N]) {
    return std::any_of(std::begin(list), std::end(list), [&](const char* w) { return has(s, w); });
}
float rf(u32 ea) { const u32 v = vm_r32(ea); float f; memcpy(&f, &v, 4); return f; }
void wf(u32 ea, float f) { u32 v; memcpy(&v, &f, 4); vm_w32(ea, v); }

// A mesh's vertex size isn't stored where it's easy to find: the largest that gives positions a road piece could have.
u32 vertex_size(u32 at, u32 count) {
    for (u32 st = 64; st >= 12; st -= 4) {
        bool ok = true;
        for (u32 i = 0; i < count && ok; i++) {
            const float x = rf(at + i * st), y = rf(at + i * st + 4), z = rf(at + i * st + 8);
            ok = fabsf(x) < 200 && y > -50 && y < 200 && z > -20 && z < 400;
        }
        if (ok) return st;
    }
    return 0;
}

// A moved object part, so a course can move it again: its vertices, the model it's in and where its inner edge is now.
// box: a part of our own also has its own box (see write_box), which moves with it.
struct Mover { u32 at, count, stride; std::string model; float behind, inner; u32 box = 0; };
std::vector<Mover> g_movers;

// A part's entry +0x28 points to eight corners around it: the cross-section (outer top, inner top, inner bottom, outer bottom
// as x goes on the +x side) at its far end, then at its near end. The game bends the part onto the road with them, so a
// part's vertices must lie inside its own: past them they're stretched without limit, and a flat one draws nothing.
void write_box(u32 box, u32 at, u32 count, u32 st) {
    float lo[3] = {1e9f, 1e9f, 1e9f}, hi[3] = {-1e9f, -1e9f, -1e9f};
    for (u32 v = 0; v < count; v++)
        for (int k = 0; k < 3; k++) { const float f = rf(at + v * st + 4 * k); lo[k] = std::min(lo[k], f); hi[k] = std::max(hi[k], f); }
    for (int k = 0; k < 3; k++) { lo[k] -= 0.05f; hi[k] += 0.05f; }  // never flat: a flat side divides by nothing
    const float xs[4] = {hi[0], lo[0], lo[0], hi[0]}, ys[4] = {hi[1], hi[1], lo[1], lo[1]};
    for (int e = 0; e < 2; e++)
        for (int c = 0; c < 4; c++) {
            const u32 p = box + (e * 4 + c) * 12;
            wf(p, xs[c]); wf(p + 4, ys[c]); wf(p + 8, e ? lo[2] : hi[2]);
        }
}

// Sideways by d, away from the road on each side.
void shift(const Mover& mv, float d) {
    for (u32 v = 0; v < mv.count; v++) {
        const u32 p = mv.at + v * mv.stride;
        const float x = rf(p);
        wf(p, x >= 0 ? x + d : x - d);
    }
    if (mv.box) write_box(mv.box, mv.at, mv.count, mv.stride);
}

// The parts' inner edge goes to `inner`, on each side.
bool stand_at(u32 mesh, u32 base, u32 size, float inner, float drop, const std::function<u32(u32)>& off, Mover* keep = nullptr) {
    const u32 count = vm_r32(mesh + 8), at = off(vm_r32(mesh + 0xC));
    if (!count || at >= size) return false;
    const u32 st = vertex_size(base + at, count);
    if (!st) return false;
    float pos = 1e9f, neg = 1e9f;
    for (u32 v = 0; v < count; v++) {
        const float x = rf(base + at + v * st);
        if (x >= 0) pos = std::min(pos, x); else neg = std::min(neg, -x);
    }
    for (u32 v = 0; v < count; v++) {
        const u32 p = base + at + v * st;
        const float x = rf(p);
        wf(p, x >= 0 ? x + inner - pos : x - inner + neg);
        if (drop) wf(p + 4, rf(p + 4) - drop);
    }
    if (keep) { keep->at = base + at; keep->count = count; keep->stride = st; keep->inner = inner; }
    return true;
}

// Eifel has no rock objects, but its hillside pieces have a rocky bank. This makes a low, lumpy bank of it, starting at `inner`.
bool make_rocks(u32 mesh, u32 base, u32 size, float inner, const std::function<u32(u32)>& off, Mover* keep) {
    const u32 count = vm_r32(mesh + 8), at = off(vm_r32(mesh + 0xC));
    if (!count || at >= size) return false;
    const u32 st = vertex_size(base + at, count);
    if (!st) return false;
    float near_x = 1e9f, z0 = 1e9f, z1 = -1e9f;
    for (u32 v = 0; v < count; v++) {
        near_x = std::min(near_x, fabsf(rf(base + at + v * st)));
        z0 = std::min(z0, rf(base + at + v * st + 8));
        z1 = std::max(z1, rf(base + at + v * st + 8));
    }
    for (u32 v = 0; v < count; v++) {
        const u32 p = base + at + v * st;
        const float x = rf(p), y = rf(p + 4), z = rf(p + 8), out = (fabsf(x) - near_x) * 0.45f;
        const float lump = sinf(z * 0.37f + x * 1.3f) * 0.9f + sinf(z * 0.91f - x * 0.7f) * 0.5f;
        wf(p, x >= 0 ? inner + out : -inner - out);
        const float ends = std::clamp(std::min(z - z0, z1 - z) / 12.0f, 0.0f, 1.0f);  // rounded off, so stretches don't end in a cliff
        wf(p + 4, y > 0.2f ? (y * 0.9f + lump) * ends : y);
    }
    keep->at = base + at; keep->count = count; keep->stride = st; keep->inner = inner;
    return true;
}

// Guest memory for each side's boards, kept from one course to the next.
struct ArrowMem { u32 verts = 0, inds = 0; };
const u32 kArrowBoxAt = 0xF000, kArrowMaxIndices = 0x4000;
ArrowMem g_arrow_mem[2];
bool arrow_mem(ArrowMem& mem) {
    if (!mem.verts) mem.verts = vm::alloc(vm::USER64K, 0x10000, 0x10000);
    if (!mem.inds) mem.inds = vm::alloc(vm::USER64K, 0x10000, 0x10000);
    return mem.verts && mem.inds;
}

// The part `mesh` takes `from`'s entry, so its surface and vertex layout, with these vertices and indices and a box of its own
// (in the index memory, after the indices). Returns the box.
u32 use_part(u32 mesh, u32 from, u32 base, u32 verts, u32 count, u32 st, u32 inds, u32 icount) {
    for (u32 w = 0; w < 0x30; w += 4) vm_w32(mesh + w, vm_r32(from + w));
    const u32 rebase = vm_r32(from + 0xC) >= base ? 0 : base;  // the file's own entries count from its start
    const u32 box = inds + kArrowBoxAt;
    write_box(box, verts, count, st);
    vm_w32(mesh + 8, count); vm_w32(mesh + 0xC, verts - rebase);
    vm_w32(mesh + 0x14, icount); vm_w32(mesh + 0x18, inds - rebase); vm_w32(mesh + 0x24, icount / 3);
    vm_w32(mesh + 0x28, box - (vm_r32(from + 0x28) >= base ? 0 : base));
    return box;
}

// One side's boards, as far as 50 m along the corner piece: Death Valley's 36-byte vertices (position, normal at 12, map
// coordinates at 28 and 32) as 9 words each, and their indices.
struct ArrowSrc { std::vector<u32> verts; std::vector<u16> inds; };
const u32 kDvWords = 9;
// r32/r16 read the part's data, wherever it is: at the vertices `at` and indices `io`.
template <class R32, class R16> bool cut_arrows(R32 r32, R16 r16, u32 at, u32 count, u32 io, u32 ic, float len, ArrowSrc& out) {
    out = {};
    std::map<u32, u32> remap;
    const auto zf = [&](u32 q) { const u32 v = r32(at + q * 36 + 8); float f; memcpy(&f, &v, 4); return f; };
    for (u32 t = 0; t + 3 <= ic && out.inds.size() + 3 <= kArrowMaxIndices; t += 3) {
        u32 q[3];
        bool in = true;
        for (int j = 0; j < 3; j++) { q[j] = r16(io + 2 * (t + j)); in = in && q[j] < count && zf(q[j]) >= 0 && zf(q[j]) <= len; }
        if (!in) continue;
        for (u32 j : q) {
            if (!remap.count(j)) {
                remap[j] = (u32)(out.verts.size() / kDvWords);
                for (u32 w = 0; w < kDvWords; w++) out.verts.push_back(r32(at + j * 36 + w * 4));
            }
            out.inds.push_back((u16)remap[j]);
        }
    }
    return !out.inds.empty() && out.verts.size() / kDvWords * 40 <= 0x10000;
}

// The boards into the part `mesh`, drawn with the part `with` (its surface and vertex layout L, whose first vertex gives
// what the boards don't have), moved out so their near edge is at `inner`.
bool build_arrows(u32 mesh, u32 with, u32 base, u32 size, const std::function<u32(u32)>& off, const ArrowLayout& L, const ArrowSrc& src,
                  float inner, ArrowMem& mem, Mover* keep) {
    const u32 n = (u32)(src.verts.size() / kDvWords), tmpl = base + off(vm_r32(with + 0xC));
    if (!n || tmpl - base >= size || !arrow_mem(mem)) return false;
    float near_x = 1e9f;
    for (u32 v = 0; v < n; v++) { float x; memcpy(&x, &src.verts[v * kDvWords], 4); near_x = std::min(near_x, fabsf(x)); }
    for (u32 v = 0; v < n; v++) {
        const u32 p = mem.verts + v * L.stride, *s = &src.verts[v * kDvWords];
        for (u32 w = 0; w < L.stride; w += 4) vm_w32(p + w, vm_r32(tmpl + w));
        for (u32 w = 0; w < 3; w++) vm_w32(p + w * 4, s[w]);
        vm_w32(p + L.normal, s[3]);
        for (u32 w = 4; w < kDvWords; w++) vm_w32(p + w * 4, s[w]);  // the rest of Death Valley's own: map coordinates and all
        const float x = rf(p);
        wf(p, x >= 0 ? x - near_x + inner : x + near_x - inner);
    }
    for (size_t i = 0; i < src.inds.size(); i++) vm_w16(mem.inds + 2 * (u32)i, src.inds[i]);
    keep->box = use_part(mesh, with, base, mem.verts, n, L.stride, mem.inds, (u32)src.inds.size());
    keep->at = mem.verts; keep->count = n; keep->stride = L.stride; keep->inner = inner;
    LOGI("rail_open: arrow boards: %zu indices, %u vertices", src.inds.size(), n);
    return true;
}

// Per loaded map: slot -> wall position for the definitions that load after the model file, the slots whose wall each
// stretch chooses, and each changed model's slot by name.
std::map<u32, float> g_walls;
std::set<u32> g_open;
std::map<std::string, u32> g_model_slot;
std::map<u64, u32> g_uuid_slot;  // from the definitions: a course file names pieces and objects by these
bool g_course_done;

void patch_model(u32 base) {
    const u32 size = vm_r32(base + 4), counts = vm_r32(base + 0x14), models = vm_r32(base + 0x10);
    const u32 meshes = counts >> 16, keys = counts & 0xffff;
    const std::function<u32(u32)> off = [base](u32 v) { return v >= base ? v - base : v; };
    const u32 model_names = off(vm_r32(base + 0x34)), table = off(vm_r32(base + 0x38)), names = off(vm_r32(base + 0x3C));
    if (size < 0x100000 || !meshes || meshes > 8000 || keys > 8000 || table >= size || names >= size || model_names >= size) return;
    const auto name_at = [&](u32 key_table, u32 k, u32* index) {
        const u32 at = off(vm_r32(base + key_table + k * 8));
        *index = vm_r32(base + key_table + k * 8 + 4);
        std::string s;
        for (u32 n = 0; at < size && n < 400; n++) {
            const char ch = (char)vm_r8(base + at + n);
            if (!ch) break;
            s += ch;
        }
        return s;
    };
    const float wall = kWallChoices[kDefaultWall];
    int hid = 0, moved = 0;
    std::vector<u32> arrow_parts[2];
    u32 arrow_from[2] = {0, 0};
    for (u32 k = 0; k < keys; k++) {
        u32 i;
        const std::string name = name_at(names, k, &i);
        if (i >= meshes) continue;
        std::string low = name;
        for (char& ch : low) ch = (char)tolower((unsigned char)ch);
        const u32 mesh = base + table + i * 0x30;
        for (int h = 0; h < 2; h++) {
            if (has(name, kArrowHost[h])) arrow_parts[h].push_back(mesh);
            if (!arrow_from[h] && has(name, kArrowFrom[h]) && has(low, "red_arrow") && !has(low, "_rail_devided")) arrow_from[h] = mesh;
        }
        for (const Road& r : kRoads) {
            if (!has(name, r.model)) continue;
            const bool barrier = any(low, kBarrier);
            if ((barrier && r.hide_barrier) || (r.hide_grass && any(low, kGrass)) || (!barrier && r.hide_extras && any(low, kExtras))) {
                vm_w32(mesh + 0x14, 0);  // no indices: nothing is drawn
                hid++;
            } else if (barrier && r.move_barrier) {
                if (stand_at(mesh, base, size, r.move_barrier, 0, off)) moved++;
            }
        }
        for (const Rocks& o : kBanks) {
            if (!has(name, o.model)) continue;
            Mover mv{0, 0, 0, o.model, o.behind, 0};
            if (has(low, "runoff")) { if (make_rocks(mesh, base, size, wall + o.behind, off, &mv)) { moved++; g_movers.push_back(mv); } }
            else { vm_w32(mesh + 0x14, 0); hid++; }
        }
        for (const Object& o : kObjects) {
            if (!has(name, o.model)) continue;
            Mover mv{0, 0, 0, o.model, o.behind, 0};
            if (has(low, o.part)) { if (stand_at(mesh, base, size, wall + o.behind, o.drop, off, &mv)) { moved++; g_movers.push_back(mv); } }
            else if (o.hide_rest) { vm_w32(mesh + 0x14, 0); hid++; }
        }
    }
    for (int h = 0; h < 2; h++) {
        if (arrow_parts[h].empty()) continue;
        // Death Valley's own boards, from the loaded model
        ArrowSrc own;
        const u32 f = arrow_from[h];
        if (f) cut_arrows([&](u32 a) { return vm_r32(base + a); }, [&](u32 a) { return vm_r16(base + a); }, off(vm_r32(f + 0xC)), vm_r32(f + 8),
                          off(vm_r32(f + 0x18)), vm_r32(f + 0x14), 50, own);
        Mover mv{0, 0, 0, kArrowHost[h], kArrowBehind, 0};
        const bool ok = f && build_arrows(arrow_parts[h][0], f, base, size, off, kDvLayout, own, wall + kArrowBehind, g_arrow_mem[h], &mv);
        if (ok) { moved++; g_movers.push_back(mv); }
        else LOGW("rail_open: no arrow boards for %s", kArrowHost[h]);
        for (size_t p = ok ? 1 : 0; p < arrow_parts[h].size(); p++) { vm_w32(arrow_parts[h][p] + 0x14, 0); hid++; }
    }
    for (u32 k = 0; k < std::min<u32>(models >> 16, 2000); k++) {
        u32 i;
        const std::string name = "|" + name_at(model_names, k, &i) + "|";
        for (const char* host : kArrowHost) if (has(name, host)) g_model_slot[host] = i;
        for (const Road& r : kRoads)
            if (has(name, r.model)) {
                g_walls[i] = r.hide_barrier ? wall : r.wall;
                if (r.hide_barrier) g_open.insert(i);
            }
        for (const Object& o : kObjects) if (has(name, o.model)) g_model_slot[o.model] = i;
        for (const Rocks& o : kBanks) if (has(name, o.model)) g_model_slot[o.model] = i;
    }
    if (hid || moved) LOGI("rail_open: model at %08x: %d parts hidden, %d moved, %zu walls to move", base, hid, moved, g_walls.size());
}

// A RAIL record: its uuid at +0x30, the piece's slot at +0x38, its two wall lines at +0x98 and +0xA0 as {points, count},
// each point 16 bytes.
int patch_walls(u32 rail) {
    const u32 slot = vm_r32(rail + 0x38) >> 16;
    g_uuid_slot[vm_r64(rail + 0x30)] = slot;
    const auto it = g_walls.find(slot);
    if (it == g_walls.end()) return 0;
    int done = 0;
    for (u32 line : {0x98u, 0xA0u}) {
        const u32 points = vm_r32(rail + line), count = vm_r32(rail + line + 4) & 0xffff;
        if (count == 0 || count > 256 || points - rail > 0x4000) continue;
        for (u32 i = 0; i < count; i++) {
            const float x = rf(points + i * 16);
            if (fabsf(x) > 50) continue;
            wf(points + i * 16, x >= 0 ? it->second : -it->second);
        }
        done++;
    }
    return done;
}

// The course being built, from its file in guest memory: each road piece's wall, by where it starts.
struct CoursePiece { float a, b, wall; u32 slot; };
std::vector<CoursePiece> g_course;
}  // namespace

// Calls fn for each mark found in guest memory, at every `step` bytes. It isn't known where the game loaded these.
static void scan_for(const char* mark, const std::function<void(u32)>& fn, u32 step = 16) {
    static std::vector<u8> buf(1 << 20);
    for (u64 a = 0x10000; a < 0xC0000000ull;) {
        MEMORY_BASIC_INFORMATION mi{};
        if (!VirtualQuery(g_mem + a, &mi, sizeof(mi))) break;
        const u64 next = (u64)((u8*)mi.BaseAddress - g_mem) + mi.RegionSize;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
            for (u64 at = a; at < next; at += buf.size()) {
                SIZE_T got = 0;
                if (!ReadProcessMemory(GetCurrentProcess(), g_mem + at, buf.data(), (SIZE_T)std::min<u64>(buf.size(), next - at), &got)) continue;
                for (u64 k = (step - (at % step)) % step; k + 16 <= got; k += step)
                    if (!memcmp(buf.data() + k, mark, 4)) fn((u32)(at + k));
            }
        a = next;
    }
}

// Finds the course file whose road list and objects are the placed pieces (count n at `pieces`, 64 bytes each), and reads each piece's
// wall from it. Then stands the moved trees and rocks just behind the widest wall each is used beside.
static void read_course(u32 pieces, u32 n) {
    g_course.clear();
    u32 ted = 0;
    scan_for("GT6T", [&](u32 at) {
        if (ted || vm_r16(at + 4) != 0x4544 || vm_r32(at + 8) != 104) return;  // "ED", version
        const u32 roads = vm_r32(at + 0x4C + 7 * 8), count = vm_r32(at + 0x50 + 7 * 8);
        if (count > n || count < 2 || roads > 0x100000) return;  // the road pieces come first, then the objects
        // most pieces are the file's in the same order, but not all (the game may split or skip one), so most must match
        u32 same = 0;
        for (u32 i = 0; i < count; i++)
            same += fabsf(rf(at + roads + i * 20 + 12) - rf(pieces + i * 64)) < 0.05f && fabsf(rf(at + roads + i * 20 + 16) - rf(pieces + i * 64 + 4)) < 0.05f;
        LOGI("rail_open: course file at %08x: %u of its %u road pieces where the game has them", at, same, count);
        if (same * 4 < count * 3) return;
        ted = at;
    }, 4);
    if (!ted) { LOGW("rail_open: course file not found, walls stay at their default"); return; }
    const u32 roads = ted + vm_r32(ted + 0x4C + 7 * 8), nr = vm_r32(ted + 0x50 + 7 * 8);
    for (u32 i = 0; i < nr; i++) {
        const u32 r = roads + i * 20, flag = vm_r32(r + 8), choice = (flag >> 8) & 7;
        const auto s = g_uuid_slot.find(vm_r64(r));
        const u32 slot = s == g_uuid_slot.end() ? 0xffff : s->second;
        const auto w = g_walls.find(slot);
        float wall = kGameWallX;
        if (g_open.count(slot)) wall = choice >= 1 && choice <= 4 ? kWallChoices[choice - 1] : kWallChoices[kDefaultWall];
        else if (w != g_walls.end()) wall = w->second;
        g_course.push_back({rf(r + 12), rf(r + 16), wall, slot});
    }
    std::sort(g_course.begin(), g_course.end(), [](const CoursePiece& x, const CoursePiece& y) { return x.a < y.a; });
    // each moved object's model: the widest wall beside any of its objects on this course
    std::map<u32, float> widest;
    const u32 decos = ted + vm_r32(ted + 0x4C + 8 * 8), nd = vm_r32(ted + 0x50 + 8 * 8);
    for (u32 i = 0; i < nd && i < 4000; i++) {
        const u32 d = decos + i * 24;
        const auto s = g_uuid_slot.find(vm_r64(d));
        if (s == g_uuid_slot.end()) continue;
        const float a = rf(d + 12), b = rf(d + 16);
        for (const CoursePiece& p : g_course)
            if (p.b > a && p.a < b) widest[s->second] = std::max(widest[s->second], p.wall);
    }
    int moved = 0;
    for (Mover& mv : g_movers) {
        const auto s = g_model_slot.find(mv.model);
        if (s == g_model_slot.end()) continue;
        const auto w = widest.find(s->second);
        if (w == widest.end()) continue;
        const float inner = w->second + mv.behind;
        if (fabsf(inner - mv.inner) > 0.01f) { shift(mv, inner - mv.inner); mv.inner = inner; moved++; }
    }
    int open = 0;
    for (const CoursePiece& p : g_course) open += g_open.count(p.slot) ? 1 : 0;
    LOGI("rail_open: course at %08x: %u road pieces, %d with their own wall; %d object parts moved", ted, nr, open, moved);
}

void f_00c91558(PPUContext& c, u8* m);
// The course builder (f_00c92390) reads one side's wall line for one placed piece: r4 is the line ({points, count}), r6 the
// piece, and its r31 the builder's state, whose first word points to the piece count (+80) and list (+84).
void rail_wall_line(PPUContext& c, u8* m) {
    const u32 state = vm_r32((u32)c.r[31]), n = vm_r32(state + 80), pieces = vm_r32(state + 84), piece = (u32)c.r[6];
    if (!g_course_done && (!g_walls.empty() || !g_movers.empty())) { g_course_done = true; read_course(pieces, n); }
    // the file's piece that starts here
    const float a = rf(piece);
    const auto it = std::lower_bound(g_course.begin(), g_course.end(), a - 0.05f, [](const CoursePiece& p, float v) { return p.a < v; });
    const size_t i = it - g_course.begin();
    if (i >= g_course.size() || fabsf(g_course[i].a - a) > 0.05f || !g_open.count(g_course[i].slot) || g_course[i].slot != vm_r16(piece + 28)) {
        f_00c91558(c, m);
        return;
    }
    // this piece's wall, put back after: every piece of this kind reads the same line
    const u32 line = (u32)c.r[4], points = vm_r32(line), count = std::min<u32>(vm_r32(line + 4) & 0xffff, 256);
    std::vector<u32> was(count);
    for (u32 k = 0; k < count; k++) {
        was[k] = vm_r32(points + k * 16);
        const float x = rf(points + k * 16);
        if (fabsf(x) <= 50) wf(points + k * 16, x >= 0 ? g_course[i].wall : -g_course[i].wall);
    }
    f_00c91558(c, m);
    for (u32 k = 0; k < count; k++) vm_w32(points + k * 16, was[k]);
}

// The road model file and its definitions are ready, and nothing has used them yet.
void rail_open_loaded() {
    g_walls.clear();
    g_open.clear();
    g_model_slot.clear();
    g_uuid_slot.clear();
    g_movers.clear();
    g_course.clear();
    g_course_done = false;
    if (!g_settings.local_server) return;
    scan_for("MDL3", patch_model);
    int found = 0, lines = 0;
    scan_for("RAIL", [&](u32 r) { found++; lines += patch_walls(r); });
    LOGI("rail_open: %d road definitions, %d wall lines moved", found, lines);
}
