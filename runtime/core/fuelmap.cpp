// Engine / fuel map (see fuelmap.h): maps 1-6, changed during a race with F7 / F8 or the HUD's MFD page.
//
// GT6's car physics runs on a PPU thread. The local player's car state S (= [racer car + 12], the struct that also
// holds the RTA values) gets its full-load torque at the current rpm from the torque curve in f_005b8810; the
// translated store of that value is patched (tools\patch_fuelmap.py on ppu_f014.cpp) to multiply it by
// fuelmap_torque_scale(S), so engine output, fuel burn and the game's derating all follow. The fuel burn in
// f_005bdf50 already scales with that torque; the car's burn multiplier S+0x7e4 adds fuel / power on top, so the total
// burn at the same throttle and rpm is the map's fuel factor. Runs from the in-race RTA widget update (descriptor
// chained in front of whatever hook was there before: the HUD's, the opponents' or the game's own).
#include "core/fuelmap.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/rewind.h"
#include "core/settings.h"

namespace {

const u32 DESC_RTA = 0x015e7098, F_CAST_CAR = 0x00d098bc;
enum : u32 { SELF_RING = 0xb18, SELF_RACE = 2676, SELF_IFACE = 0x20b50 };
enum : u32 { RACE_LIST = 16, LIST_RACERS = 2576, RACERS_BASE = 4, RACER_SIZE = 1744, RACER_CAR = 16 };


u32 g_next;
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
std::atomic<int> g_map{1};
std::atomic<unsigned long long> g_changed_us{0}, g_race_us{0};

bool ok(u32 a, u32 size = 4) { return a >= 0x10000 && vm::is_committed(a, size); }
u32 rd(u32 a) { return ok(a) ? vm_r32(a) : 0; }
float rf(u32 a) {
    u32 v = rd(a);
    float f;
    memcpy(&f, &v, 4);
    return f;
}
u32 vcall(PPUContext& c, u8* m, u32 obj, u32 slot, u32 arg = 0) {
    u32 opd = rd(rd(obj) + slot);
    if (!ok(opd, 8)) return 0;
    c.r[3] = obj;
    c.r[4] = arg;
    c.r[2] = vm_r32(opd + 4);
    ppu_call(c, m, vm_r32(opd));
    return (u32)c.r[3];
}
float vcallf(PPUContext& c, u8* m, u32 obj, u32 slot) {
    c.f[1].d = -9999;
    vcall(c, m, obj, slot);
    return (float)c.f[1].d;
}

const float POWER[7] = {1, 1.00f, 0.97f, 0.94f, 0.91f, 0.88f, 0.85f};
const float FUEL[7] = {1, 1.00f, 0.93f, 0.86f, 0.79f, 0.72f, 0.65f};

// The local player's car state S = [racer car + 12] (racer car = [racer obj + 16], the car the RTA functions take):
//   S+0x140..   RTA values (s8)          S+0x76c full-load torque at the current rpm (written by f_005b8810)
//   S+0x770     engine friction torque   S+0x774 engine speed, rad/s           S+0x7a8 engine output torque
//   S+0x7c8     tank, litres             S+0x7cc fuel, litres                  S+0x7e4 fuel burn multiplier (1.0)
enum : u32 { S_TORQUE = 0x76c, S_OMEGA = 0x774, S_OUT = 0x7a8, S_TANK = 0x7c8, S_FUEL = 0x7cc, S_BURN = 0x7e4 };
std::atomic<u32> g_player_s{0};
std::atomic<float> g_power{1.0f};
u32 g_race_seen, g_burn_written;
float g_burn_base = 1.0f;
u64 g_find_us, g_race_start_us;
u32 g_car_view;  // the telemetry's car object for the player (speed, rpm), for the test log

// Finds the local player's car state (and the race object, to see a new race).
u32 find_player(PPUContext& c, u8* m, u32 widget, u32* race_out) {
    u32 self = rd(widget + 12) - SELF_RING, iface = rd(self + SELF_IFACE), race = rd(self + SELF_RACE);
    *race_out = race;
    if (!ok(iface) || !ok(race, 32)) return 0;
    int n = (int)vcall(c, m, iface, 20), slot = -1;
    for (int i = 0; i < n && i < 64 && slot < 0; i++) {
        u32 e = vcall(c, m, iface, 40, i);
        if (e && (vcall(c, m, e, 28) & 0xff)) slot = i;
    }
    if (slot < 0) return 0;
    u32 list = rd(rd(race + RACE_LIST) + LIST_RACERS), racers = rd(list + RACERS_BASE);
    if (!racers) return 0;
    u32 robj = vcall(c, m, racers + slot * RACER_SIZE, 20), rcar = rd(robj + RACER_CAR), s = rd(rcar + 12);
    u32 obj = vcall(c, m, iface, 44, slot);
    g_car_view = 0;
    if (obj) {
        c.r[3] = obj;
        ppu_call(c, m, F_CAST_CAR);
        g_car_view = ok((u32)c.r[3], 32) ? (u32)c.r[3] : 0;
    }
    return ok(s, 0x800) ? s : 0;
}

// The fuel burn multiplier: the game's own value (base) times fuel / power, because the burn already follows the
// (scaled) torque: total burn at the same throttle and rpm = power * (fuel / power) = the map's fuel factor.
void apply_burn(u32 s) {
    if (!ok(s + S_BURN)) return;
    u32 cur = vm_r32(s + S_BURN);
    if (cur != g_burn_written) {  // the game set it (race start, or changed it): that is the base
        memcpy(&g_burn_base, &cur, 4);
    }
    int map = g_map.load(std::memory_order_relaxed);
    float want = g_burn_base * FUEL[map] / POWER[map];
    u32 bits;
    memcpy(&bits, &want, 4);
    if (bits != cur) vm_w32(s + S_BURN, bits);
    g_burn_written = bits;
}

// Testing aid: GT6_FUELMAP_AT="<s>:<map>,..." sets the map that many seconds after the race was first seen;
// GT6_FUELMAP_LOG=<s> logs speed, rpm, torque and fuel that often (and on every map change).
void test_steps(u64 now) {
    static const char* at = getenv("GT6_FUELMAP_AT");
    if (!at || !g_race_start_us) return;
    static int done;
    double t = (now - g_race_start_us) / 1e6;
    int i = 0;
    for (const char* p = at; *p; i++) {
        double when = atof(p);
        const char* colon = strchr(p, ':');
        if (!colon) break;
        int map = atoi(colon + 1);
        if (i >= done && t >= when) {
            done = i + 1;
            LOGI("fuelmap test: %.1f s into the race, map %d", t, map);
            gt6_fuelmap_set(map);
        }
        const char* comma = strchr(colon, ',');
        if (!comma) break;
        p = comma + 1;
    }
}

void test_log(PPUContext& c, u8* m, u32 s, u64 now, bool force) {
    static const double every = getenv("GT6_FUELMAP_LOG") ? atof(getenv("GT6_FUELMAP_LOG")) : 0;
    static u64 last;
    if (every <= 0 || (!force && now - last < (u64)(every * 1e6))) return;
    last = now;
    float speed = g_car_view ? vcallf(c, m, g_car_view, 196) : -1, rpm = g_car_view ? vcallf(c, m, g_car_view, 160) : -1;
    LOGI("fuelmap log: t %.2f map %d speed %.3f rpm %.0f torque %.2f out %.2f omega %.1f fuel %.4f burn %.4f (base %.3f)",
         (now - g_race_start_us) / 1e6, g_map.load(), speed, rpm, rf(s + S_TORQUE), rf(s + S_OUT), rf(s + S_OMEGA), rf(s + S_FUEL),
         rf(s + S_BURN), g_burn_base);
}

// F7 / F8: map down / up, while this game window has the keyboard.
void poll_keys() {
    static bool down7, down8;
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
    bool mine = pid == GetCurrentProcessId();
    bool k7 = mine && (GetAsyncKeyState(VK_F7) & 0x8000), k8 = mine && (GetAsyncKeyState(VK_F8) & 0x8000);
    if (k7 && !down7) gt6_fuelmap_step(-1);
    if (k8 && !down8) gt6_fuelmap_step(+1);
    down7 = k7, down8 = k8;
}

void tick(PPUContext& c, u8* m, u32 widget) {
    u64 now = host_time_us();
    g_race_us.store(now, std::memory_order_relaxed);
    if (now - g_find_us > 250000 || !g_player_s.load(std::memory_order_relaxed)) {
        g_find_us = now;
        u32 race = 0, s = find_player(c, m, widget, &race);
        if (race != g_race_seen) {  // a new race: back to map 1 (stock)
            g_race_seen = race;
            g_race_start_us = now;
            g_burn_written = 0;
            static const int start = getenv("GT6_FUELMAP_START") ? atoi(getenv("GT6_FUELMAP_START")) : 1;
            gt6_fuelmap_set(start);
            LOGI("fuelmap: new race %08x, player car state %08x, map %d", race, s, g_map.load());
        }
        if (s != g_player_s.load(std::memory_order_relaxed)) g_burn_written = 0;
        g_player_s.store(s, std::memory_order_relaxed);
    }
    u32 s = g_player_s.load(std::memory_order_relaxed);
    poll_keys();
    test_steps(now);
    if (s) {
        apply_burn(s);
        test_log(c, m, s, now, false);
    }
}

void hook_rta(PPUContext& c, u8* m) {
    if (!g_lock.test_and_set(std::memory_order_acquire)) {
        u64 r2 = c.r[2], r3 = c.r[3], r4 = c.r[4], r5 = c.r[5];
        double f1 = c.f[1].d;
        tick(c, m, (u32)r3);
        rewind_race_tick(c, m, (u32)r3, (u32)r4);
        c.r[2] = r2, c.r[3] = r3, c.r[4] = r4, c.r[5] = r5;
        c.f[1].d = f1;
        g_lock.clear(std::memory_order_release);
    }
    ppu_call(c, m, g_next);
}

}  // namespace

// Called by the patched f_005b8810 (generated ppu_f014.cpp, tools\patch_fuelmap.py) for every car, every physics step: the factor its full-load
// torque is stored with.
float fuelmap_torque_scale(u32 s) {
    rewind_phys_car(s);
    if (!s || s != g_player_s.load(std::memory_order_relaxed)) return 1.0f;
    float k = g_power.load(std::memory_order_relaxed);
    return k == 1.0f || !gt6_fuelmap_in_race() ? 1.0f : k;  // (out of a race the address may belong to another car)
}

void fuelmap_init() {
    if (g_next) return;
    g_next = vm_r32(DESC_RTA);
    vm_w32(DESC_RTA, vm_r32(ppu_register_host_fn(hook_rta)));
    LOGI("fuelmap: on (map %d)", g_map.load());
    rewind_init();
}

int gt6_fuelmap_get() { return g_map.load(std::memory_order_relaxed); }
void gt6_fuelmap_set(int v) {
    v = v < FUELMAP_MIN ? FUELMAP_MIN : v > FUELMAP_MAX ? FUELMAP_MAX : v;
    g_power.store(POWER[v], std::memory_order_relaxed);
    if (g_map.exchange(v) != v) {
        g_changed_us.store(host_time_us(), std::memory_order_relaxed);
        LOGI("fuelmap: map %d (power %.2f, fuel %.2f)", v, POWER[v], FUEL[v]);
    }
}
void gt6_fuelmap_step(int d) { gt6_fuelmap_set(gt6_fuelmap_get() + d); }
float gt6_fuelmap_power_of(int v) { return POWER[v < 1 ? 1 : v > 6 ? 6 : v]; }
float gt6_fuelmap_fuel_of(int v) { return FUEL[v < 1 ? 1 : v > 6 ? 6 : v]; }
float gt6_fuelmap_power() { return gt6_fuelmap_power_of(gt6_fuelmap_get()); }
float gt6_fuelmap_fuel() { return gt6_fuelmap_fuel_of(gt6_fuelmap_get()); }
unsigned long long gt6_fuelmap_changed_us() { return g_changed_us.load(std::memory_order_relaxed); }
bool gt6_fuelmap_in_race() {
    u64 t = g_race_us.load(std::memory_order_relaxed);
    return t && host_time_us() - t < 500000;
}
