// Race rewind (not in the original game): pause the race, press L1 (or R on the keyboard) once for each second to go
// back, R1 (or F) to take a second off again, then unpause: every car is put back where it was.
//
// GT6's car physics runs on its own PPU thread, one step every frame (60 a second), all cars in f_0048b05c (its caller
// f_001f7ed4 is in another translated file, so the linker's --wrap puts rewind_step in front of it). At the start of
// a step nothing is half-updated, so that is where the race state is copied into a ring (every RING_EVERY steps) and
// where a rewind is put back. While the game is paused no step runs; the rewind asked for in the pause is applied by
// the first step after it.
//
// What is copied (found with GT6_REWIND_PROBE, below: guest memory that changes while racing, 6 cars):
//   car state S = [[racer obj + 16] + 12], S .. S+0x1420 (physics, engine, fuel, RTA; the car object at S+0x1188)
//   racer object (racer record vtable +20), obj .. obj+0x770 (position obj+0x3e0, angles obj+0x3f0)
//   racer record, [[race+16]+2576]+4 + i*1744, 1744 bytes (the race's copy of position, progress)
// GT6_REWIND_EXTRA="lo-hi,..." (hex) adds ranges, a test aid.
//
// GT6_REWIND_PROBE=1: in a race, logs the physics thread, every car's state address, and which guest memory changes
// while racing (and, with GT6_REWIND_PAUSE=<s after racing began>, while paused), into rewind_*.bin / the log.
// GT6_REWIND_TEST="<s>:<back s>,...": that many seconds into the race, rewinds as if asked in a pause (a test aid).
#include "core/rewind.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "core/fuelmap.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"

namespace {

const bool g_probe = getenv("GT6_REWIND_PROBE") != nullptr;
std::atomic<u64> g_phys_calls{0};
std::mutex g_s_mtx;
std::set<u32> g_s_seen;
std::atomic<u64> g_race_seen_us{0};

bool ok(u32 a, u32 size = 4) { return a >= 0x10000 && vm::is_committed(a, size); }
u32 rd(u32 a) { return ok(a) ? vm_r32(a) : 0; }
float rf(u32 a) {
    u32 v = rd(a);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// ---- the rewind ------------------------------------------------------------------------------------------------

const int STEPS_PER_S = 60, RING_EVERY = 3;
const u32 S_SIZE = 0x1420, OBJ_SIZE = 0x770, REC_SIZE = 1744, OBJ_POS = 0x3e0;

struct Range {
    u32 addr, size;
};
struct Entry {
    u64 step;
    std::vector<u8> data;
};

const u32 W_CLOCK = 0x10ba0;  // the race clock: 50 a step (a third of a ms), found with GT6_REWIND_DIAG
extern std::atomic<u32> g_clock_addr;
const u32 W_STEPS = 432;  // in the race world object (f_0048b05c's r3): the step count its time is made from (stands still in a pause)
std::atomic<u32> g_world_now{0};
std::mutex g_found_mtx;
std::vector<u32> g_found;  // GT6_REWIND_DIAG: the places that follow the race clock, added to the snapshot (a test)
std::mutex g_mtx;               // regions, ring and the request (physics thread vs race widget and pad threads)
std::vector<Range> g_regions;   // what a snapshot holds, for the race in g_race
u32 g_race, g_regions_bytes;
std::vector<Entry> g_ring;      // oldest first
std::atomic<u64> g_step{0};     // physics steps in this race
std::atomic<u64> g_step_us{0};  // when the last step started
std::atomic<int> g_back{0};     // seconds asked for in the pause (0: none)
std::atomic<u64> g_done_us{0};  // when a rewind was last applied (for the note on screen)
std::atomic<int> g_done_s{0};
std::atomic<u32> g_player_pos{0};

size_t ring_max() { return (size_t)g_settings.rewind_seconds * STEPS_PER_S / RING_EVERY + 2; }

// Seconds of race the ring holds now (what a rewind can reach).
int held_seconds() {
    std::lock_guard<std::mutex> l(g_mtx);
    if (g_ring.size() < 2) return 0;
    return (int)((g_ring.back().step - g_ring.front().step) / STEPS_PER_S);
}

void log_pos(const char* what) {
    u32 p = g_player_pos.load();
    if (p && ok(p, 12)) LOGI("rewind: %s: player at %.2f %.2f %.2f (step %llu)", what, rf(p), rf(p + 4), rf(p + 8), (unsigned long long)g_step.load());
}

std::atomic<u64> g_engine{0};   // engine updates (every car, every step that moves the cars)
std::atomic<u64> g_adv_us{0};   // when the cars last moved
std::atomic<int> g_now_back{0}; // a rewind to apply at once, outside a pause (GT6_REWIND_TEST)
int g_applied;                  // seconds put back so far in this pause
size_t g_applied_k;             // ...from this ring entry
bool g_pause_snapped;

void put_back(size_t k) {
    const Entry& e = g_ring[k];
    size_t at = 0;
    for (const Range& r : g_regions) {
        if (ok(r.addr, r.size)) memcpy(g_mem + r.addr, &e.data[at], r.size);
        at += r.size;
    }
}
size_t entry_for(int back) {  // the newest snapshot at least `back` seconds before the newest one
    const u64 newest = g_ring.back().step, d = (u64)back * STEPS_PER_S, want = newest > d ? newest - d : 0;
    size_t k = 0;
    for (size_t i = 0; i < g_ring.size(); i++)
        if (g_ring[i].step <= want) k = i;
    return k;
}
void snapshot(u64 n) {
    Entry e;
    if (g_ring.size() >= ring_max()) {
        e = std::move(g_ring.front());
        g_ring.erase(g_ring.begin());
    }
    e.step = n;
    e.data.resize(g_regions_bytes);
    size_t at = 0;
    for (const Range& r : g_regions) {
        if (!ok(r.addr, r.size)) {
            g_ring.clear();
            return;
        }
        memcpy(&e.data[at], g_mem + r.addr, r.size);
        at += r.size;
    }
    g_ring.push_back(std::move(e));
}
void rewound(double s, const char* how) {
    g_done_us.store(host_time_us());
    g_done_s.store((int)(s + 0.5));
    LOGI("rewind: back %.1f s (%s), %u bytes", s, how, g_regions_bytes);
}

// Physics thread, start of every step. It is also called while the game is paused, but then the cars don't move (no
// engine update in the step before): a pause takes one snapshot of how things stand, and each second asked for is put
// back at once (so the picture can show it); unpausing keeps what was put back and forgets what came after it.
u64 last_engine;
bool step() {  // true: something was put back in a pause, run one step so the picture shows it
    if (!g_settings.rewind) return false;
    const u64 now = host_time_us();
    g_step_us.store(now, std::memory_order_relaxed);
    const u64 eng = g_engine.load(std::memory_order_relaxed);
    const bool moved = eng != last_engine;
    last_engine = eng;
    if (moved) g_adv_us.store(now, std::memory_order_relaxed);
    if (!gt6_fuelmap_in_race()) return false;
    std::lock_guard<std::mutex> l(g_mtx);
    if (g_regions.empty()) return false;
    if (moved) {
        if (g_applied > 0 && g_applied_k < g_ring.size()) {  // unpaused after a rewind
            rewound((g_ring.back().step - g_ring[g_applied_k].step) / (double)STEPS_PER_S, "in a pause");
            g_ring.resize(g_applied_k + 1);
        }
        g_applied = 0;
        g_back.store(0);
        g_pause_snapped = false;
        int now_back = g_now_back.exchange(0);
        if (now_back > 0 && !g_ring.empty()) {
            size_t k = entry_for(now_back);
            put_back(k);
            rewound((g_ring.back().step - g_ring[k].step) / (double)STEPS_PER_S, "test");
            g_ring.resize(k + 1);
        }
        const u64 n = g_step.fetch_add(1) + 1;
        if (n % RING_EVERY == 0) snapshot(n);
        return false;
    }
    // paused
    if (!g_pause_snapped) {
        g_pause_snapped = true;
        const u64 n = g_step.fetch_add(1) + 1;  // (how things stand: the newest snapshot, so going forward again ends here)
        snapshot(n);
        g_applied = 0;
    }
    const int back = g_back.load();
    if (back != g_applied && !g_ring.empty()) {
        size_t k = back > 0 ? entry_for(back) : g_ring.size() - 1;
        put_back(k);
        g_applied = back;
        g_applied_k = k;
        LOGI("rewind: in the pause, %d s back (%.1f s)", back, (g_ring.back().step - g_ring[k].step) / (double)STEPS_PER_S);
        return true;
    }
    return false;
}
// After the one step run for the picture: the cars are put back again (the step moved them 1/60 s), and its engine
// updates don't count as the race going on.
void after_preview() {
    std::lock_guard<std::mutex> l(g_mtx);
    if (g_applied_k < g_ring.size()) put_back(g_applied_k);
    last_engine = g_engine.load(std::memory_order_relaxed);
}
// Race widget thread: the cars of this race (each ~250 ms; a new race starts a new ring).
u32 vcall(PPUContext& c, u8* m, u32 obj, u32 slot, u32 arg = 0) {
    u32 opd = rd(rd(obj) + slot);
    if (!ok(opd, 8)) return 0;
    c.r[3] = obj;
    c.r[4] = arg;
    c.r[2] = vm_r32(opd + 4);
    ppu_call(c, m, vm_r32(opd));
    return (u32)c.r[3];
}
void find_regions(PPUContext& c, u8* m, u32 widget) {
    const u32 SELF_RING = 0xb18, SELF_RACE = 2676, RACE_LIST = 16, LIST_RACERS = 2576, RACERS_BASE = 4;
    u32 self = rd(widget + 12) - SELF_RING, race = rd(self + SELF_RACE), iface = rd(self + 0x20b50);
    if (!ok(race, 32)) return;
    int local = -1, entries = ok(iface) ? (int)vcall(c, m, iface, 20) : 0;  // the local player's slot, as the HUD finds it
    for (int i = 0; i < entries && i < 64 && local < 0; i++) {
        u32 e = vcall(c, m, iface, 40, i);
        if (e && (vcall(c, m, e, 28) & 0xff)) local = i;
    }
    u32 list = rd(rd(race + RACE_LIST) + LIST_RACERS), racers = rd(list + RACERS_BASE);
    int n = std::min((int)rd(rd(list + 52) + 24), 32);
    if (!racers || n <= 0) return;
    std::vector<Range> rs;
    u32 player_pos = 0;
    for (int i = 0; i < n; i++) {
        u32 rec = racers + i * REC_SIZE, obj = vcall(c, m, rec, 20), car = rd(obj + 16), s = rd(car + 12);
        if (!ok(rec, REC_SIZE) || !ok(obj, OBJ_SIZE) || !ok(s, S_SIZE)) return;  // (not all set up yet)
        rs.push_back({rec, REC_SIZE});
        rs.push_back({obj, OBJ_SIZE});
        rs.push_back({s, S_SIZE});
        if (i == local) player_pos = obj + OBJ_POS;
    }
    if (u32 w = g_world_now.load(); ok(w + W_STEPS)) {  // the race's step count and the times made from it
        rs.push_back({w + W_STEPS, 4});
        if (ok(w + W_CLOCK)) rs.push_back({w + W_CLOCK, 4});
        if (u32 ca = g_clock_addr.load(); ok(ca, 8)) rs.push_back({ca, 8});  // (what the HUD shows: race and lap time, so they move in the pause too)
        if (u32 d = rd(w + 16); ok(d + 16, 16)) rs.push_back({d + 16, 16});
    }
    {
        static const char* which = getenv("GT6_REWIND_CLOCK_PLACES");  // "from-to" of the places found, by index
        std::lock_guard<std::mutex> fl(g_found_mtx);
        size_t from = which ? (size_t)atoi(which) : 0, to = which && strchr(which, '-') ? (size_t)atoi(strchr(which, '-') + 1) : 0;
        for (size_t i = from; i < to && i < g_found.size(); i++)
            if (ok(g_found[i])) rs.push_back({g_found[i], 4});
    }
    static const char* extra = getenv("GT6_REWIND_EXTRA");
    for (const char* p = extra; p && *p;) {
        u32 lo = (u32)strtoul(p, nullptr, 16);
        const char* dash = strchr(p, '-');
        if (!dash) break;
        u32 hi = (u32)strtoul(dash + 1, nullptr, 16);
        if (hi > lo && ok(lo, hi - lo)) rs.push_back({lo, hi - lo});
        const char* comma = strchr(dash, ',');
        if (!comma) break;
        p = comma + 1;
    }
    std::sort(rs.begin(), rs.end(), [](const Range& a, const Range& b) { return a.addr < b.addr; });
    u32 bytes = 0;
    for (const Range& r : rs) bytes += r.size;
    std::lock_guard<std::mutex> l(g_mtx);
    bool same = race == g_race && rs.size() == g_regions.size();
    for (size_t i = 0; same && i < rs.size(); i++) same = rs[i].addr == g_regions[i].addr && rs[i].size == g_regions[i].size;
    if (same) return;
    g_regions = rs;
    g_regions_bytes = bytes;
    g_race = race;
    g_ring.clear();
    g_step.store(0);
    g_back.store(0);
    g_player_pos.store(player_pos);
    LOGI("rewind: race %08x, %d cars, %zu ranges, %u bytes a snapshot, %d s kept", race, n, rs.size(), bytes, g_settings.rewind_seconds);
}

bool paused() {  // in a race whose cars have not moved for a moment
    const u64 t = g_adv_us.load(std::memory_order_relaxed);
    return gt6_fuelmap_in_race() && t && host_time_us() - t > 200000;
}

void ask(int d) {
    int held = held_seconds();
    int v = std::max(0, std::min(held, g_back.load() + d));
    g_back.store(v);
    LOGI("rewind: %d s asked (%d s held)", v, held);
}

void test_steps() {
    static const char* spec = getenv("GT6_REWIND_TEST");
    static int done;
    static u64 race_us;
    static u32 race_seen;
    if (!spec) return;
    if (g_race != race_seen) race_seen = g_race, race_us = host_time_us(), done = 0;
    if (!race_us) return;
    double t = (host_time_us() - race_us) / 1e6;
    int i = 0;
    for (const char* p = spec; *p; i++) {
        double when = atof(p);
        const char* colon = strchr(p, ':');
        if (!colon) break;
        int back = atoi(colon + 1);
        if (i >= done && t >= when) {
            done = i + 1;
            log_pos("before the test rewind");
            LOGI("rewind test: %.1f s into the race, back %d s", t, back);
            g_now_back.store(back);
        }
        const char* comma = strchr(colon, ',');
        if (!comma) break;
        p = comma + 1;
    }
}

// ---- GT6_REWIND_DIAG=1: what the step is called with (racing / paused), and where the race clock lives ------------
const bool g_diag = getenv("GT6_REWIND_DIAG") != nullptr;
std::atomic<u32> g_clock_addr{0};  // the HUD record's race time, ms (+4: lap time)
std::atomic<u32> g_world{0};

void diag_step(u32 w, u32 t) {
    static u64 said;
    static int was = -1;
    g_world.store(w);
    const u64 now = host_time_us();
    const int p = paused() ? 1 : 0;
    {   // what is different in a pause: bytes of the world, its time object and the step's argument that held still
        // over two looks while racing and are different half a second into a pause
        static std::vector<u8> a, b, cur;
        static u64 look_us, pause_us;
        static bool told;
        const u32 d0 = rd(w + 16);
        const u32 blk[][2] = {{w, 2048}, {d0, 512}, {t, 64}, {rd(t + 4), 256}};
        auto grab = [&](std::vector<u8>& v) {
            v.clear();
            for (auto& x : blk) {
                const size_t at = v.size();
                v.resize(at + x[1]);
                if (ok(x[0], x[1])) memcpy(&v[at], g_mem + x[0], x[1]);
            }
        };
        if (!p) {
            pause_us = 0, told = false;
            if (gt6_fuelmap_in_race() && now - look_us > 1500000) look_us = now, a = b, grab(b);
        } else if (!told && a.size() == b.size() && !a.empty()) {
            if (!pause_us) pause_us = now;
            if (now - pause_us > 500000) {
                told = true;
                grab(cur);
                std::string line;
                char s[48];
                size_t base = 0;
                int bi = 0;
                for (size_t i = 0; i < cur.size(); i++) {
                    while (bi < 4 && i >= base + blk[bi][1]) base += blk[bi][1], bi++;
                    if (a[i] == b[i] && cur[i] != b[i]) snprintf(s, sizeof(s), " %c+%zu:%02x>%02x", "wdtq"[bi], i - base, b[i], cur[i]), line += s;
                    if (line.size() > 900) LOGI("rewind diag: in a pause:%s", line.c_str()), line.clear();
                }
                LOGI("rewind diag: in a pause:%s (end)", line.c_str());
            }
        }
    }
    if (p == was && now - said < 2000000) return;
    said = now, was = p;
    u32 d = rd(w + 16), ca = g_clock_addr.load();
    LOGI("rewind diag: paused %d world %08x r4 %08x [r4+0..28] %x %x %x %x %x %x %x %x | d %08x t %llx prev %llx d+64 %x d+120 %x d+136 %x d+327 %x d+337 %x | w+32 %x w+36 %x w+68 %x w+76 %x w+1728 %x w+1732 %x w+1745 %x w+1747 %x w+1748 %x w+1754 %x w+1864 %x | clock %u",
         p, w, t, rd(t), rd(t + 4), rd(t + 8), rd(t + 12), rd(t + 16), rd(t + 20), rd(t + 24), rd(t + 28), d, ok(d, 32) ? (unsigned long long)vm_r64(d + 16) : 0ull,
         ok(d, 32) ? (unsigned long long)vm_r64(d + 24) : 0ull, rd(d + 64), rd(d + 120), rd(d + 136), ok(d + 327, 1) ? g_mem[d + 327] : 0, ok(d + 337, 1) ? g_mem[d + 337] : 0, rd(w + 32),
         ok(w + 36, 1) ? g_mem[w + 36] : 0, rd(w + 68), rd(w + 76), rd(w + 1728), rd(w + 1732), ok(w, 2000) ? g_mem[w + 1745] : 0, ok(w, 2000) ? g_mem[w + 1747] : 0, rd(w + 1748),
         ok(w, 2000) ? g_mem[w + 1754] : 0, rd(w + 1864), ca ? rd(ca) : 0);
}

// Addresses whose value follows the race clock, in several forms, over three looks.
const char* const KINDS[] = {"ms32", "us64", "steps32", "sec f32", "sec f64", "us32", "ms64"};
bool as_ms(u32 a, int kind, double& ms) {
    if (!ok(a, 8)) return false;
    const u32 v = vm_r32(a);
    const u64 q = vm_r64(a);
    float f;
    double d;
    memcpy(&f, &v, 4), memcpy(&d, &q, 8);
    switch (kind) {
        case 0: ms = v; return true;
        case 1: ms = (double)q / 1000; return (a & 7) == 0;
        case 2: ms = v * 1000.0 / 60; return true;
        case 3: ms = (double)f * 1000; return f == f;
        case 4: ms = d * 1000; return (a & 7) == 0 && d == d;
        case 5: ms = v / 1000.0; return true;
        default: ms = (double)q; return (a & 7) == 0;
    }
}
// Anything that counts with the race clock, in whatever unit: over three looks while racing its value grows by the same
// amount for each ms of the clock; and it stands still in a pause. (GT6_REWIND_DIAG=2)
double val(u32 a, int kind) {  // 0 u32, 1 u64, 2 f32, 3 f64
    const u32 v = vm_r32(a);
    const u64 q = vm_r64(a);
    float f;
    double d;
    memcpy(&f, &v, 4), memcpy(&d, &q, 8);
    return kind == 0 ? (double)v : kind == 1 ? (double)q : kind == 2 ? (double)f : d;
}
void diag_thread() {
    struct Cand {
        u32 addr;
        int kind;
        double v1, t1, v2, t2, k, vp;
    };
    std::vector<Cand> cs;
    std::vector<u32> pages;
    std::vector<u8> data;
    std::vector<double> pt;
    int stage = 0;
    u64 r0 = 0, pause_us = 0;
    const u32 ranges[][2] = {{0x00010000, 0x10000000}, {0x20000000, 0x40000000}, {0x50000000, 0x70000000}};
    for (;;) {
        Sleep(100);
        const u32 ca = g_clock_addr.load();
        if (!ca || !gt6_fuelmap_in_race() || rd(ca) < 3000) continue;
        const u64 now = host_time_us();
        if (paused()) {
            if (stage == 3) stage = 4, pause_us = now;
            else if (stage == 4 && now - pause_us > 1000000) {
                for (Cand& x : cs) x.vp = ok(x.addr, 8) ? val(x.addr, x.kind) : -1;
                stage = 5;
            } else if (stage == 5 && now - pause_us > 2500000) {
                std::string line;
                char b[96];
                size_t n = 0;
                for (const Cand& x : cs) {
                    if (!ok(x.addr, 8) || val(x.addr, x.kind) != x.vp) continue;
                    n++;
                    snprintf(b, sizeof(b), " %08x:%c k%.5g=%.9g", x.addr, "uqfd"[x.kind], x.k, x.vp);
                    line += b;
                    if (line.size() > 900) LOGI("rewind diag: counts with the clock:%s", line.c_str()), line.clear();
                }
                LOGI("rewind diag: counts with the clock:%s (%zu of %zu stand still in the pause; clock %u)", line.c_str(), n, cs.size(), rd(ca));
                stage = 6;
            }
            continue;
        }
        if (!r0) r0 = now;
        const double t = (now - r0) / 1e6;
        if (stage == 0 && t > 5) {
            for (auto& r : ranges)
                for (u64 pg = r[0]; pg < r[1]; pg += 4096)
                    if (vm::is_committed((u32)pg, 4096)) pages.push_back((u32)pg);
            data.resize(pages.size() * (size_t)4096);
            pt.resize(pages.size());
            for (size_t i = 0; i < pages.size(); i++) pt[i] = rd(ca), memcpy(&data[i * 4096], g_mem + pages[i], 4096);
            LOGI("rewind diag: first look, %zu pages", pages.size());
            stage = 1;
        } else if (stage == 1 && t > 10) {
            for (size_t i = 0; i < pages.size(); i++) {
                if (!vm::is_committed(pages[i], 4096)) continue;
                const double t2 = rd(ca);
                const u8* old = &data[i * 4096];
                if (!memcmp(old, g_mem + pages[i], 4096)) continue;
                for (u32 o = 0; o + 8 <= 4096; o += 4)
                    for (int k = 0; k < 4; k++) {
                        if ((k & 1) && (o & 7)) continue;
                        const u32 a = pages[i] + o;
                        u8 tmp[8];
                        memcpy(tmp, old + o, 8);
                        u32 v32 = (u32)tmp[0] << 24 | tmp[1] << 16 | tmp[2] << 8 | tmp[3];
                        u64 v64 = (u64)v32 << 32 | ((u32)tmp[4] << 24 | tmp[5] << 16 | tmp[6] << 8 | tmp[7]);
                        float f;
                        double d;
                        memcpy(&f, &v32, 4), memcpy(&d, &v64, 8);
                        const double v1 = k == 0 ? (double)v32 : k == 1 ? (double)v64 : k == 2 ? (double)f : d, v2 = val(a, k);
                        if (!(v2 > v1) || !(t2 > pt[i]) || !(v1 == v1) || !(v2 - v1 < 1e15) || !(v1 > -1e15)) continue;
                        cs.push_back({a, k, v1, pt[i], v2, t2, (v2 - v1) / (t2 - pt[i]), 0});
                    }
            }
            std::vector<u8>().swap(data);
            LOGI("rewind diag: second look, %zu grew", cs.size());
            stage = 2;
        } else if (stage == 2 && t > 17) {
            std::vector<Cand> keep;
            for (Cand& x : cs) {
                if (!ok(x.addr, 8)) continue;
                const double t3 = rd(ca), v3 = val(x.addr, x.kind), want = x.v2 + x.k * (t3 - x.t2), slack = x.k * 50 + (v3 - x.v1) * 0.002;
                if (v3 > x.v2 && v3 >= want - slack && v3 <= want + slack) keep.push_back(x);
            }
            cs = keep;
            LOGI("rewind diag: third look, %zu count with the clock", cs.size());
            stage = 3;
        }
    }
}

// ---- the probe ---------------------------------------------------------------------------------------------------

struct Snap {
    std::vector<u32> pages;
    std::vector<u8> data;
};

// committed 4 KB pages of the areas game data lives in (not video, stacks, SPU local stores or RSX registers)
void take(Snap& s) {
    s.pages.clear();
    s.data.clear();
    const u32 ranges[][2] = {{0x00010000, 0x10000000}, {0x20000000, 0x40000000}, {0x50000000, 0xC0000000}};
    for (auto& r : ranges)
        for (u64 a = r[0]; a < r[1]; a += 4096)
            if (vm::is_committed((u32)a, 4096)) s.pages.push_back((u32)a);
    s.data.resize((size_t)s.pages.size() * 4096);
    for (size_t i = 0; i < s.pages.size(); i++) memcpy(&s.data[i * 4096], g_mem + s.pages[i], 4096);
}

// pages of `a` that differ from memory now: file of {u32 page, u8 mask[512], (with_data) u8 before[4096], u8 now[4096]}
void diff(const Snap& a, const char* file, bool with_data, const char* what) {
    FILE* f = fopen(file, "wb");
    size_t pages = 0, bytes = 0;
    u8 mask[512], now[4096];
    for (size_t i = 0; i < a.pages.size(); i++) {
        u32 p = a.pages[i];
        if (!vm::is_committed(p, 4096)) continue;
        memcpy(now, g_mem + p, 4096);
        const u8* old = &a.data[i * 4096];
        if (!memcmp(old, now, 4096)) continue;
        memset(mask, 0, sizeof(mask));
        for (int k = 0; k < 4096; k++)
            if (old[k] != now[k]) mask[k >> 3] |= 1 << (k & 7), bytes++;
        pages++;
        if (f) {
            fwrite(&p, 4, 1, f);
            fwrite(mask, 1, 512, f);
            if (with_data) fwrite(old, 1, 4096, f), fwrite(now, 1, 4096, f);
        }
    }
    if (f) fclose(f);
    LOGI("rewind probe: %s: %zu of %zu pages changed (%zu bytes)", what, pages, a.pages.size(), bytes);
}

void probe_thread() {
    Snap a;
    const double pause_at = getenv("GT6_REWIND_PAUSE") ? atof(getenv("GT6_REWIND_PAUSE")) : 0;
    int stage = 0;
    u64 last_calls = 0, last_log = 0, last_steps = 0, r0 = 0;
    for (;;) {
        Sleep(50);
        u64 now = host_time_us();
        if (now - last_log >= 1000000) {
            u64 calls = g_phys_calls.load(), steps = g_step.load();
            LOGI("rewind probe: engine updates %llu, physics steps %llu in the last second, in race %d", (unsigned long long)(calls - last_calls),
                 (unsigned long long)(steps - last_steps), (int)gt6_fuelmap_in_race());
            last_calls = calls, last_steps = steps, last_log = now;
        }
        if (!r0 && g_race_seen_us.load() && gt6_fuelmap_in_race() && !paused() && g_step.load() > 0) r0 = now, LOGI("rewind probe: racing from here");
        if (!r0) continue;
        double t = (now - r0) / 1e6;
        if (stage == 0 && t >= 30) {
            take(a);
            stage = 1;
        } else if (stage == 1 && t >= 31) {
            diff(a, "rewind_race1.bin", true, "racing, 1 s");
            stage = 2;
        } else if (stage == 2 && t >= 40) {
            diff(a, "rewind_race10.bin", false, "racing, 10 s");
            stage = 3;
        } else if (stage == 3 && pause_at > 0 && t >= pause_at) {
            take(a);
            stage = 4;
        } else if (stage == 4 && t >= pause_at + 1) {
            diff(a, "rewind_pause1.bin", false, "paused, 1 s");
            stage = 5;
        } else if (stage == 5 && t >= pause_at + 5) {
            diff(a, "rewind_pause5.bin", false, "paused, 5 s");
            stage = 6;
        }
    }
}

}  // namespace

// f_0048b05c: all cars' physics, once a step (called from f_001f7ed4 in another translated file)
extern "C" void __real__Z10f_0048b05cR10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_0048b05cR10PPUContextPh(PPUContext& c, u8* m) {
    const u32 w = (u32)c.r[3];
    g_world_now.store(w, std::memory_order_relaxed);
    const bool preview = step();
    if (g_diag) diag_step(w, (u32)c.r[4]);
    static const bool no_preview = getenv("GT6_REWIND_NO_PREVIEW") != nullptr;
    static int preview_left;
    static const int preview_steps = getenv("GT6_REWIND_PREVIEW_STEPS") ? atoi(getenv("GT6_REWIND_PREVIEW_STEPS")) : 1;
    if (preview) preview_left = preview_steps;
    if (preview_left > 0 && !no_preview && paused() && ok(w + W_STEPS)) {
        preview_left--;
        // what a pause sets (GT6_REWIND_DIAG's "in a pause" line), lifted for this one step
        static const int how = getenv("GT6_REWIND_PREVIEW_HOW") ? atoi(getenv("GT6_REWIND_PREVIEW_HOW")) : 15;
        const u32 d = rd(w + 16);
        const u32 at[4] = {w + 60, w + 68, w + 1736, d + 88}, run[4] = {1, 0, 0, 0};
        u32 was[4];
        u8 was8 = 0;
        for (int i = 0; i < 4; i++) {
            if (!(how >> i & 1) || !ok(at[i])) continue;
            if (i == 2) was8 = g_mem[at[i]], g_mem[at[i]] = 0;
            else was[i] = vm_r32(at[i]), vm_w32(at[i], run[i]);
        }
        const u64 e0 = g_engine.load();
        vm_w32(w + W_STEPS, vm_r32(w + W_STEPS) + 1);  // (the step's time comes from this count; the pause holds it still)
        __real__Z10f_0048b05cR10PPUContextPh(c, m);
        for (int i = 0; i < 4; i++) {
            if (!(how >> i & 1) || !ok(at[i])) continue;
            if (i == 2) g_mem[at[i]] = was8;
            else vm_w32(at[i], was[i]);
        }
        if (g_diag) LOGI("rewind diag: preview step (how %d), %llu engine updates", how, (unsigned long long)(g_engine.load() - e0));
        after_preview();
        return;
    }
    preview_left = 0;
    __real__Z10f_0048b05cR10PPUContextPh(c, m);
}

void rewind_phys_car(u32 s) {
    g_engine.fetch_add(1, std::memory_order_relaxed);
    if (!g_probe) return;
    g_phys_calls.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> l(g_s_mtx);
    if (g_s_seen.size() < 64) g_s_seen.insert(s);
}

void rewind_race_tick(PPUContext& c, u8* m, u32 widget, u32 ctx) {
    if (!g_settings.rewind) return;
    {
        const u32 rec = rd(ctx + 4);
        if (ok(rec, 200)) g_clock_addr.store(rec + 144);
    }
    if (!g_race_seen_us.load()) g_race_seen_us.store(host_time_us());
    static u64 last;
    const u64 now = host_time_us();
    if (now - last > 250000) {
        last = now;
        u64 r2 = c.r[2];
        find_regions(c, m, widget);
        c.r[2] = r2;
    }
    test_steps();
    static const bool trace = g_probe || getenv("GT6_REWIND_TEST");
    static u64 said;
    if (trace && now - said > 500000) {
        said = now;
        log_pos("trace");
    }
}

void rewind_pad(u16 d1, u16 d2) {
    (void)d1;
    if (!g_settings.rewind) return;
    static bool l1, r1, kr, kf;
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    const bool mine = pid == GetCurrentProcessId();
    const bool nl1 = d2 & 0x04, nr1 = d2 & 0x08;
    const bool nkr = mine && (GetAsyncKeyState('R') & 0x8000), nkf = mine && (GetAsyncKeyState('F') & 0x8000);
    if (paused()) {
        if ((nl1 && !l1) || (nkr && !kr)) ask(+1);
        if ((nr1 && !r1) || (nkf && !kf)) ask(-1);
    }
    l1 = nl1, r1 = nr1, kr = nkr, kf = nkf;
}

bool rewind_note(char* buf, int size) {
    if (!g_settings.rewind) return false;
    const int back = g_back.load();
    if (back > 0 && paused()) {
        snprintf(buf, size, "REWIND  %d s   \xC2\xB7   L1 / R key: back   R1 / F key: forward   \xC2\xB7   unpause to go", back);
        return true;
    }
    const u64 done = g_done_us.load();
    if (done && host_time_us() - done < 2000000) {
        snprintf(buf, size, "REWOUND  %d s", g_done_s.load());
        return true;
    }
    if (paused() && held_seconds() > 0) {
        snprintf(buf, size, "L1 / R key: rewind (up to %d s)", held_seconds());
        return true;
    }
    return false;
}

void rewind_init() {
    LOGI("rewind: %s, %d s", g_settings.rewind ? "on" : "off", g_settings.rewind_seconds);
    if (g_probe) std::thread(probe_thread).detach();
    if (g_diag) std::thread(diag_thread).detach();
}
