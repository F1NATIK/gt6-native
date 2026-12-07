// Launcher options: a digital fuel readout and an MFD in the style of GT7's, drawn over the game's picture.
//
// The numbers come from the game's own telemetry function (f_00204bbc, GTService's "Simulator Interface"), which
// fills a packet with fuel litres, tank size, laps, lap times, position and tyre temperatures for the local player.
// The MFD changes the same six settings as GT6's RTA menu (the manual's "RA function") with the function that menu's
// buttons end up in, f_005b41c4, so the game's own limits and locks apply: a car without the part stays locked.
//
// All of it runs from two in-race widgets, RealTimeAdjustmentPseudoWidget and FuelMeterPseudoWidget, whose update is
// only reached through the vtable, so their descriptors can point here without any retranslation.
#include "core/hud.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/live_settings.h"
#include "core/memory.h"
#include "core/phone.h"
#include "core/ppu_thread.h"
#include "core/rewind.h"
#include "core/settings.h"
// The engine / fuel map (core/fuelmap.cpp, its own work): an MFD page when it is built in.
#if __has_include("core/fuelmap.h")
#include "core/fuelmap.h"
#define HUD_FUELMAP 1
#else
#define HUD_FUELMAP 0
#endif

namespace {

const u32 DESC_RTA_UPDATE = 0x015e7098, ORIG_RTA_UPDATE = 0x00091ac8;
const u32 DESC_FUEL_UPDATE = 0x015e7528, ORIG_FUEL_UPDATE = 0x000976c8;
const u32 F_CAR_OF = 0x001e04b0, F_CAR_NAME = 0x003d586c, F_DRIVER = 0x001e028c, F_TELEMETRY = 0x00204bbc, F_RTA_GET = 0x005b38ec, F_RTA_ALLOWED = 0x005b3c48, F_RTA_ADD = 0x005b41c4;

// The RTA widget's +12 is the display ring at +0xb18 of the object that runs the race display.
enum : u32 { SELF_RING = 0xb18, SELF_RACE = 2676, SELF_IFACE = 0x20b50 };
// Racer array of the race object: [[race+16]+2576]+4, one racer every 1744 bytes; vtable +20 gives the object
// whose +16 is the car the RTA functions work on.
enum : u32 { RACE_LIST = 16, LIST_RACERS = 2576, RACERS_BASE = 4, RACER_SIZE = 1744, RACER_CAR = 16 };
// Telemetry packet (the JSON format string in the game names them). P_LAPS_DONE is really the lap being driven: 0 before the start, 1 on the first lap.
const float KELVIN = 273.16f;  // what the telemetry function adds to its tyre temperatures
enum : u32 { P_FUEL = 36, P_TANK = 40, P_SPEED = 56, P_LAPS_TOTAL = 60, P_LAPS_DONE = 64, P_LAP_BEST = 68, P_LAP_LAST = 76,
             P_POS = 80, P_CARS = 84, P_GEAR = 88, P_TYRES = 92, P_SIZE = 184, P_ENGINE = 24, P_ENGINE_MAX = 28 };
std::atomic<float> g_rig_rpm{0}, g_rig_max{0};
std::atomic<int> g_rig_gear{0};
std::atomic<u64> g_rig_us{0};
// RTA items, 1-6 in the game's order.
enum { RTA_TCS = 1, RTA_DIFF, RTA_ASM, RTA_ABS, RTA_BRAKE_F, RTA_BRAKE_R, RTA_COUNT = 6 };

enum Page { PAGE_FUEL, PAGE_FUELMAP, PAGE_TCS, PAGE_ABS, PAGE_ASM, PAGE_BRAKE_F, PAGE_BRAKE_R, PAGE_DIFF, PAGE_LAPS, PAGE_TYRES, PAGE_COUNT };
struct PageInfo {
    const char* title;
    int item;
} const PAGES[PAGE_COUNT] = {{"FUEL", 0},           {"FUEL MAP", 0},           {"TCS", RTA_TCS},          {"ABS", RTA_ABS},    {"ASM", RTA_ASM},  {"BRAKE F", RTA_BRAKE_F},
                             {"BRAKE R", RTA_BRAKE_R}, {"CENTRE DIFF", RTA_DIFF}, {"LAPS", 0},         {"TYRES", 0}};

// One writer (a game thread), read by the renderer each frame: a torn number lasts one frame.
struct State {
    float fuel = -1, tank = 0, per_lap = 0, lap_best = 0, lap_last = 0;
    float speed = 0, rpm = 0, rpm_max = 0;  // m/s, and the engine's revs and its limit (the telemetry's engineRPS / maxEngineRPS, radians a second)
    int gear = 0;
    // live fuel use: litres used since the line, the lap's projected total, the rate over the last 400 m as litres a
    // lap (0: not known yet); lap_len the metres of the last full lap, lap_dist the metres driven since the line
    float lap_used = 0, lap_proj = 0, now_per_lap = 0, now_per_100km = 0, lap_len = 0, lap_dist = 0;
    float tyres[4] = {};
    int laps_total = 0, laps_done = 0, pos = 0, cars = 0;
    bool have_item[RTA_COUNT + 1] = {};
    int item[RTA_COUNT + 1] = {}, item_min[RTA_COUNT + 1] = {}, item_max[RTA_COUNT + 1] = {};
    // every racer, by slot: world position on the ground (x, z), heading, race order from 0
    struct Car {
        float x, z, yaw;
        int rank;
        char name[24];
        char country[4];  // the game's two-letter code
        char car[48];     // the car's name, as the game's standings write it (UTF-8)
        int lap = 0, best_ms = 0, last_ms = 0;  // the race status entry: lap being driven (+40), fastest (+60) and latest (+64) lap
        bool rival;  // marked in opponents.txt, or the game's star before the name
        bool local, valid;
    } car[32] = {};
    int ncars = 0;
    // the track as the player has driven it: a point every 8 m, in order, closed once the player is back at the first
    // point after a lap's worth of driving (the map's line)
    static const int PATH_POINTS = 4000;
    float path_x[PATH_POINTS], path_z[PATH_POINTS];
    int path_n = 0;
    float path_len = 0;
    bool path_closed = false;
    bool path_open = false;  // a loaded point-to-point course: its ends aren't joined
    float min_x = 1e9f, max_x = -1e9f, min_z = 1e9f, max_z = -1e9f;
    u32 race = 0;
    // when each car started each lap, by the race clock (ms; 0 not yet): gaps and intervals are measured at the line
    int lap_start[32][64] = {};
    // from the widgets' per-frame record (their context +4) and the race status (context +0)
    int total_ms = -1, lap_ms = -1, tod_sec = -1;
    float rain = -1;
    float tyre_temp[4] = {-1, -1, -1, -1}, tyre_wear[4] = {};
    float tyre_load[4] = {}, tyre_slip[4] = {};  // record +96.. and +112.. (looks like each tyre's load, and its slip)
    bool lights_known = false, lights_on = false, high_beam = false;
    u8 rec_bytes[16] = {};  // record +184.. (testing aid)
} g_state;

bool g_on;
u32 g_packet, g_out;  // guest scratch: the telemetry packet, two ints for the RTA limits
u32 g_ring;           // RTA widget +12
u32 g_display;        // RTA widget +4, what the standings widget asks for names (f_001e028c)
std::atomic<u64> g_live_us{0}, g_read_us{0};
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
std::atomic<int> g_page{PAGE_FUEL};
std::atomic<int> g_pending{0};  // RTA item * 256 + 128 + steps
std::atomic<u16> g_dpad_prev{0};
std::atomic<u32> g_joy_prev{0};

// Fuel per lap: the fuel used over completed laps, the last ones counting.
int g_last_lap = -1;
float g_lap_start_fuel;
float g_lap_used[5];
int g_lap_used_n, g_lap_used_at;

bool ok(u32 a, u32 size = 4) { return a >= 0x10000 && vm::is_committed(a, size); }
u32 rd(u32 a) { return ok(a) ? vm_r32(a) : 0; }
float rf(u32 a) {
    u32 v = vm_r32(a);
    float f;
    memcpy(&f, &v, 4);
    return f;
}

// Calls a guest virtual function: obj's vtable slot at byte offset `slot`.
u32 vcall(PPUContext& c, u8* m, u32 obj, u32 slot, u32 arg = 0) {
    u32 opd = rd(rd(obj) + slot);
    if (!ok(opd, 8)) return 0;
    c.r[3] = obj;
    c.r[4] = arg;
    c.r[2] = vm_r32(opd + 4);
    ppu_call(c, m, vm_r32(opd));
    return (u32)c.r[3];
}

// Live fuel use: distance from the game's own speed (m/s, the telemetry's carSpeed) added up between reads, kept with
// the fuel left every 20 m, so the last 400 m give a rate that answers lifting and coasting within seconds.
struct FuelMark {
    float dist, fuel;
};
FuelMark g_marks[64];
int g_marks_n;
float g_dist_total, g_lap_dist, g_lap_len;
u64 g_fuel_us;
void fuel_live(float fuel, float speed, bool new_race, bool new_lap) {
    const u64 now = host_time_us();
    const float dt = g_fuel_us && !new_race ? std::min(0.5f, (now - g_fuel_us) / 1e6f) : 0;
    g_fuel_us = now;
    if (new_race) g_dist_total = g_lap_dist = g_lap_len = 0, g_marks_n = 0;
    if (new_lap) {
        if (g_lap_dist > 300) g_lap_len = g_lap_dist;  // (the roll to the line of lap 1 is short and doesn't count)
        g_lap_dist = 0;
    }
    if (speed > 0 && speed < 150) g_dist_total += speed * dt, g_lap_dist += speed * dt;
    if (!g_marks_n || g_dist_total - g_marks[g_marks_n - 1].dist >= 20 || fuel > g_marks[g_marks_n - 1].fuel + 0.05f) {
        if (g_marks_n && fuel > g_marks[g_marks_n - 1].fuel + 0.05f) g_marks_n = 0;  // refuelled: start again
        if (g_marks_n == 64) memmove(g_marks, g_marks + 1, sizeof(FuelMark) * 63), g_marks_n--;
        g_marks[g_marks_n++] = {g_dist_total, fuel};
    }
    State& s = g_state;
    s.lap_len = g_lap_len;
    s.lap_dist = g_lap_dist;
    // the rate over the last 400 m (at least 100 m of it)
    int k = g_marks_n - 1;
    while (k > 0 && g_dist_total - g_marks[k].dist < 400) k--;
    const float d = g_dist_total - g_marks[k].dist, used = g_marks[k].fuel - fuel;
    s.now_per_100km = d >= 100 && used >= 0 ? used / d * 100000 : 0;
    s.now_per_lap = d >= 100 && used >= 0 && g_lap_len > 0 ? used / d * g_lap_len : 0;
}

void fuel_per_lap(float fuel, int lap, float speed) {
    if (lap < 0) return;
    const bool new_race = g_last_lap < 0 || lap < g_last_lap, new_lap = !new_race && lap > g_last_lap;
    fuel_live(fuel, speed, new_race, new_lap);
    if (new_race) {  // a new race
        g_last_lap = lap;
        g_lap_start_fuel = fuel;
        g_lap_used_n = g_lap_used_at = 0;
    } else if (lap > g_last_lap) {
        float used = g_lap_start_fuel - fuel;
        if (used > 0 && g_last_lap >= 1 && lap == g_last_lap + 1) {  // (not the roll to the line; a pit stop in that lap would add fuel: left out)
            g_lap_used[g_lap_used_at] = used;
            g_lap_used_at = (g_lap_used_at + 1) % 5;
            if (g_lap_used_n < 5) g_lap_used_n++;
        }
        g_last_lap = lap;
        g_lap_start_fuel = fuel;
    } else if (fuel > g_lap_start_fuel) {
        g_lap_start_fuel = fuel;  // refuelled
    }
    float sum = 0;
    for (int i = 0; i < g_lap_used_n; i++) sum += g_lap_used[i];
    State& s = g_state;
    s.per_lap = g_lap_used_n ? sum / g_lap_used_n : 0;
    // this lap: used so far, and its total at this rate once a tenth of it is driven (before: the average)
    s.lap_used = std::max(0.0f, g_lap_start_fuel - fuel);
    s.lap_proj = s.lap_len > 0 && s.lap_dist > s.lap_len * 0.1f ? s.lap_used * s.lap_len / s.lap_dist : s.per_lap;
}
// Litres a lap to plan with: the average of the last laps, else this lap's projection, else the last 400 m's rate.
float plan_per_lap(const State& s) { return s.per_lap > 0 ? s.per_lap : s.lap_proj > 0 ? s.lap_proj : s.now_per_lap; }

void probe_cars(PPUContext& c, u8* m, u32 iface, u32 list);

// The car the RTA functions work on, 0 if there is no local player.
u32 read_race(PPUContext& c, u8* m, u32 self) {
    u32 race = rd(self + SELF_RACE), iface = rd(self + SELF_IFACE);
    static bool logged;
    if (!logged) {
        logged = true;
        LOGI("hud: display %08x race %08x status %08x", self, race, iface);
    }
    if (!ok(race, 32) || !ok(iface)) return 0;
    if (!ok(g_packet, P_SIZE)) return 0;
    memset(g_mem + g_packet, 0, P_SIZE);
    c.r[3] = g_packet;
    c.r[4] = iface;
    c.r[5] = race;
    ppu_call(c, m, F_TELEMETRY);
    float fuel = rf(g_packet + P_FUEL);
    int done = (int)vm_r32(g_packet + P_LAPS_DONE);
    g_state.fuel = fuel;
    g_state.tank = rf(g_packet + P_TANK);
    g_state.laps_total = (int)vm_r32(g_packet + P_LAPS_TOTAL);
    g_state.laps_done = done;
    g_state.lap_best = rf(g_packet + P_LAP_BEST);
    g_state.lap_last = rf(g_packet + P_LAP_LAST);
    g_state.pos = (int)vm_r32(g_packet + P_POS);
    g_state.cars = (int)vm_r32(g_packet + P_CARS);
    g_state.speed = rf(g_packet + P_SPEED);
    g_state.rpm = rf(g_packet + 24) * 9.5492966f;  // (radians a second to revs a minute)
    g_state.rpm_max = rf(g_packet + 28) * 9.5492966f;
    g_state.gear = (int)vm_r32(g_packet + P_GEAR);
    for (int i = 0; i < 4; i++) g_state.tyres[i] = rf(g_packet + P_TYRES + i * 12) - KELVIN;
    fuel_per_lap(fuel, done, rf(g_packet + P_SPEED));
    // the engine, for the rig devices (core/rig.cpp): +24 and +28 are rad/s, +88 the gear
    g_rig_rpm.store(rf(g_packet + P_ENGINE) * 9.5492966f, std::memory_order_relaxed);
    g_rig_max.store(rf(g_packet + P_ENGINE_MAX) * 9.5492966f, std::memory_order_relaxed);
    g_rig_gear.store((int)vm_r32(g_packet + P_GEAR), std::memory_order_relaxed);
    g_rig_us.store(host_time_us(), std::memory_order_relaxed);
    // which racer is the local player, the way the telemetry function looks for it
    int n = (int)vcall(c, m, iface, 20), slot = -1;
    for (int i = 0; i < n && i < 64 && slot < 0; i++) {
        u32 e = vcall(c, m, iface, 40, i);
        if (e && (vcall(c, m, e, 28) & 0xff)) slot = i;
    }
    if (slot < 0) return 0;
    u32 list = rd(rd(race + RACE_LIST) + LIST_RACERS);
    u32 racers = rd(list + RACERS_BASE);
    if (!racers) return 0;
    probe_cars(c, m, iface, list);
    u32 obj = vcall(c, m, racers + slot * RACER_SIZE, 20);
    u32 car = rd(obj + RACER_CAR);
    return ok(car, 32) ? car : 0;
}

// Rivals from the AI driver roster: opponents.txt next to GT6.exe, "name, country, ..., rival".
bool is_rival(const char* upper_name) {  // (any case)
    static std::vector<std::string> rivals = [] {
        std::vector<std::string> v;
        char exe[MAX_PATH];
        DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string path(exe, n);
        path = path.substr(0, path.find_last_of("\\/") + 1) + "opponents.txt";
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return v;
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            std::string l = line;
            if (l.empty() || l[0] == '#' || l.find("rival") == std::string::npos) continue;
            std::string name = l.substr(0, l.find(','));
            for (char& ch : name) ch = ch >= 'a' && ch <= 'z' ? ch - 32 : ch;
            while (!name.empty() && name.back() == ' ') name.pop_back();
            v.push_back(name);
        }
        fclose(f);
        return v;
    }();
    std::string up = upper_name;
    for (char& ch : up) ch = ch >= 'a' && ch <= 'z' ? ch - 32 : ch;
    for (const std::string& r : rivals)
        if (r == up) return true;
    return false;
}

// Every racer's position: the racer object's vtable +184 gives its position, +188 its angles (pitch, yaw, roll;
// the car points along (-sin yaw, -cos yaw) in x, z), the status entry +32 its race order.
bool g_path_from_file, g_path_saved;  // the line came from a saved map / this race's line was saved
void use_saved_map();
void save_path_map();
void check_saved_map();
void new_race_maps();
void read_cars(PPUContext& c, u8* m, u32 self) {
    u32 race = rd(self + SELF_RACE), iface = rd(self + SELF_IFACE);
    u32 list = rd(rd(race + RACE_LIST) + LIST_RACERS), racers = rd(list + RACERS_BASE);
    if (!ok(race, 32) || !ok(iface) || !racers) return;
    int n = std::min((int)rd(rd(list + 52) + 24), 32), entries = (int)vcall(c, m, iface, 20);
    for (int i = 0; i < n; i++) {
        State::Car& k = g_state.car[i];
        u32 obj = vcall(c, m, racers + i * RACER_SIZE, 20);
        u32 p = obj ? vcall(c, m, obj, 184) : 0, o = obj ? vcall(c, m, obj, 188) : 0;
        u32 e = i < entries ? vcall(c, m, iface, 40, i) : 0;
        k.valid = ok(p, 12) && ok(o, 8);
        if (!k.valid) continue;
        k.x = rf(p);
        k.z = rf(p + 8);
        k.yaw = rf(o + 4);
        k.rank = e ? (int)vcall(c, m, e, 32) : i;
        k.local = e && (vcall(c, m, e, 28) & 0xff);
        if (e) {
            int lap = (int)vcall(c, m, e, 40);
            if (lap != k.lap && lap > 0 && lap < 64 && g_state.total_ms > 0 && !g_state.lap_start[i][lap]) g_state.lap_start[i][lap] = g_state.total_ms;
            k.lap = lap;
            k.best_ms = (int)vcall(c, m, e, 60);
            k.last_ms = (int)vcall(c, m, e, 64);
        }
        // the car's name, once a race, as the game's standings get it: f_001e04b0(display, slot), then
        // f_003d586c(that, buffer, size) writes the name
        if (!k.car[0] && ok(g_display) && ok(g_packet + 0x2000, 0x100)) {
            c.r[3] = g_display;
            c.r[4] = i;
            ppu_call(c, m, F_CAR_OF);
            u32 carobj = (u32)c.r[3];
            if (ok(carobj, 4)) {
                memset(g_mem + g_packet + 0x2000, 0, 0x100);
                c.r[3] = carobj;
                c.r[4] = g_packet + 0x2000;
                c.r[5] = 0x100;
                ppu_call(c, m, F_CAR_NAME);
                // one line: the game breaks long names with a new line and pads with spaces
                int o = 0;
                for (u32 q = 0; q < 0xFF && g_mem[g_packet + 0x2000 + q] && o < (int)sizeof(k.car) - 1; q++) {
                    char ch = (char)g_mem[g_packet + 0x2000 + q];
                    if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
                    if (ch == ' ' && (o == 0 || k.car[o - 1] == ' ')) continue;
                    k.car[o++] = ch;
                }
                while (o > 0 && k.car[o - 1] == ' ') o--;
                k.car[o] = 0;
                static int said;
                if (said++ < 16) LOGI("hud: slot %d car '%s'", i, k.car);
            }
        }
        // the driver's name, as the game's standings get it: f_001e028c(display, slot, -1), then [it]+12 (the country code is at +0x32 from there)
        k.name[0] = 0;
        if (ok(g_display)) {
            c.r[3] = g_display;
            c.r[4] = i;
            c.r[5] = (u64)-1;
            ppu_call(c, m, F_DRIVER);
            u32 d = (u32)c.r[3], str = d ? rd(d) + 12 : 0;
            k.rival = false;
            if (ok(str, 32)) {
                int j = 0;
                for (u32 o = 0; j < 23 && o < 32 && g_mem[str + o]; o++) {
                    u8 ch = g_mem[str + o];
                    if (ch == 0xE2 && g_mem[str + o + 1] == 0x98 && g_mem[str + o + 2] == 0x85) {  // the AI roster's star
                        k.rival = true;
                        o += 2;
                        if (g_mem[str + o + 1] == ' ') o++;
                        continue;
                    }
                    k.name[j++] = (char)ch;  // UTF-8, as the game has it
                }
                k.name[j] = 0;
                k.name[std::min(j, 23)] = 0;
                for (int q = 0; q < 3; q++) k.country[q] = q < 2 && g_mem[str + 0x32 + q] >= 'A' && g_mem[str + 0x32 + q] <= 'z' ? (char)(g_mem[str + 0x32 + q] & ~0x20) : 0;
                k.rival = k.rival || is_rival(k.name);
            }
        }
    }
    g_state.ncars = n;
    // a new race starts a new track
    State& s = g_state;
    if (s.race != race) {
        s.race = race;
        memset(s.lap_start, 0, sizeof(s.lap_start));
        for (auto& k : s.car) k.lap = 0, k.car[0] = 0;
        s.path_n = 0;
        s.path_len = 0;
        s.path_closed = false;
        g_path_from_file = g_path_saved = false;
        new_race_maps();
    }
    check_saved_map();
    use_saved_map();
    for (int i = 0; i < n && !s.path_closed; i++) {
        const State::Car& k = s.car[i];
        if (!k.valid || !k.local || fabsf(k.x) > 30000 || fabsf(k.z) > 30000) continue;
        float d = s.path_n ? hypotf(k.x - s.path_x[s.path_n - 1], k.z - s.path_z[s.path_n - 1]) : 1e9f;
        if (s.path_n && d > 80) s.path_n = 0, s.path_len = 0;  // a jump (restart, pit teleport): start again
        if (s.path_n && d < 8) break;
        if (s.path_n) s.path_len += d;
        if (s.path_n >= 40 && s.path_len > 400 && hypotf(k.x - s.path_x[0], k.z - s.path_z[0]) < 14) {
            s.path_closed = true;
            break;
        }
        if (s.path_n >= State::PATH_POINTS) break;
        if (s.path_n == 0) s.min_x = s.min_z = 1e9f, s.max_x = s.max_z = -1e9f;
        s.path_x[s.path_n] = k.x, s.path_z[s.path_n] = k.z, s.path_n++;
        s.min_x = std::min(s.min_x, k.x), s.max_x = std::max(s.max_x, k.x);
        s.min_z = std::min(s.min_z, k.z), s.max_z = std::max(s.max_z, k.z);
    }
    save_path_map();
}

// ---- saved track maps: a lap's line kept in hud_maps\ next to GT6.exe once it closes, and found again at the next race
// on that track by where the cars are (every car within 30 m of the line), so the map is there from the start.
std::string maps_dir() {
    char exe[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string d(exe, n);
    return d.substr(0, d.find_last_of("\\/") + 1) + "hud_maps";
}
struct SavedMap {
    std::vector<float> xz;  // x, z pairs
    bool open = false;      // a point-to-point course (its ends aren't joined)
    bool rejected = false;  // this race's cars left its line: not this track
};
int g_map_used = -1;     // the saved map in use, -1 none
int g_map_off;           // reads in a row with the player far off it
std::vector<SavedMap> g_saved;
bool g_saved_read;
float dist_to_line(const std::vector<float>& xz, float x, float z) {
    float best = 1e18f;
    const size_t n = xz.size() / 2;
    for (size_t i = 0; i < n; i++) {
        const size_t j = (i + 1) % n;
        const float ax = xz[2 * i], az = xz[2 * i + 1], bx = xz[2 * j], bz = xz[2 * j + 1];
        const float vx = bx - ax, vz = bz - az, l2 = vx * vx + vz * vz;
        float t = l2 > 0 ? ((x - ax) * vx + (z - az) * vz) / l2 : 0;
        t = std::max(0.0f, std::min(1.0f, t));
        const float dx = ax + vx * t - x, dz = az + vz * t - z;
        best = std::min(best, dx * dx + dz * dz);
    }
    return sqrtf(best);
}
void read_saved_maps() {
    g_saved_read = true;
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA((maps_dir() + "\\*.map").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        FILE* f = fopen((maps_dir() + "\\" + fd.cFileName).c_str(), "rb");
        if (!f) continue;
        u32 n = 0;
        const bool got = fread(&n, 4, 1, f) == 1;
        const bool open = (n & 0x80000000u) != 0;  // (the course maps from GT6's own files mark open courses so)
        n &= 0x7FFFFFFFu;
        if (got && n >= 20 && n <= (u32)State::PATH_POINTS) {
            SavedMap m;
            m.open = open;
            m.xz.resize(n * 2);
            if (fread(m.xz.data(), 8, n, f) == n) g_saved.push_back(std::move(m));
        }
        fclose(f);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    LOGI("hud: %d saved track maps", (int)g_saved.size());
}
// At the start of a race (no line yet): a saved map every car is near becomes the line.
void use_saved_map() {
    State& s = g_state;
    if (s.path_n || !g_settings.hud_map) return;
    if (!g_saved_read) read_saved_maps();
    int cars = 0;
    for (int i = 0; i < s.ncars; i++) cars += s.car[i].valid;
    if (cars == 0) return;
    // the map every car is near, the nearest of them if several (layouts of one circuit share roads)
    int best = -1;
    float best_d = 30;
    for (size_t k = 0; k < g_saved.size(); k++) {
        const SavedMap& m = g_saved[k];
        if (m.rejected) continue;
        float worst = 0;
        for (int i = 0; i < s.ncars && worst <= best_d; i++)
            if (s.car[i].valid) worst = std::max(worst, dist_to_line(m.xz, s.car[i].x, s.car[i].z));
        if (worst <= best_d) best = (int)k, best_d = worst;
    }
    if (best >= 0) {
        const SavedMap& m = g_saved[best];
        g_map_used = best, g_map_off = 0;
        const int n = (int)m.xz.size() / 2;
        s.min_x = s.min_z = 1e9f, s.max_x = s.max_z = -1e9f;
        for (int i = 0; i < n; i++) {
            s.path_x[i] = m.xz[2 * i], s.path_z[i] = m.xz[2 * i + 1];
            s.min_x = std::min(s.min_x, s.path_x[i]), s.max_x = std::max(s.max_x, s.path_x[i]);
            s.min_z = std::min(s.min_z, s.path_z[i]), s.max_z = std::max(s.max_z, s.path_z[i]);
        }
        s.path_n = n, s.path_closed = true, s.path_open = m.open, g_path_from_file = true;
        LOGI("hud: track map loaded (%d points, %.0f m from the cars)", n, best_d);
    }
}
void new_race_maps() {
    g_map_used = -1;
    for (SavedMap& m : g_saved) m.rejected = false;
}
// A loaded map the player drives well away from (over 60 m for about 3 s) was the wrong track: dropped, and the cars'
// own line is drawn as they drive (or another saved map found).
void check_saved_map() {
    State& s = g_state;
    if (!g_path_from_file || g_map_used < 0 || g_map_used >= (int)g_saved.size()) return;
    for (int i = 0; i < s.ncars; i++) {
        const State::Car& c = s.car[i];
        if (!c.valid || !c.local) continue;
        g_map_off = dist_to_line(g_saved[g_map_used].xz, c.x, c.z) > 60 ? g_map_off + 1 : 0;
    }
    if (g_map_off < 100) return;
    LOGI("hud: the loaded track map isn't this track: dropped");
    g_saved[g_map_used].rejected = true;
    g_map_used = -1, g_path_from_file = false;
    s.path_n = 0, s.path_len = 0, s.path_closed = false, s.path_open = false;
}
// A closed lap the cars' line came from (not a loaded one): saved for next time.
void save_path_map() {
    const State& s = g_state;
    if (g_path_from_file || g_path_saved || !s.path_closed || s.path_n < 40) return;
    g_path_saved = true;
    CreateDirectoryA(maps_dir().c_str(), nullptr);
    char name[64];
    snprintf(name, sizeof(name), "\\track_%08x.map", (unsigned)(GetTickCount() ^ (u32)(s.path_x[0] * 7 + s.path_z[0] * 13)));
    FILE* f = fopen((maps_dir() + name).c_str(), "wb");
    if (!f) return;
    const u32 n = (u32)s.path_n;
    fwrite(&n, 4, 1, f);
    SavedMap m;
    for (int i = 0; i < s.path_n; i++) fwrite(&s.path_x[i], 4, 1, f), fwrite(&s.path_z[i], 4, 1, f), m.xz.push_back(s.path_x[i]), m.xz.push_back(s.path_z[i]);
    fclose(f);
    g_saved.push_back(std::move(m));
    LOGI("hud: track map saved (%d points)", s.path_n);
}
void read_items(PPUContext& c, u8* m, u32 car) {
    for (int i = 1; i <= RTA_COUNT; i++) {
        c.r[3] = car;
        c.r[4] = i;
        ppu_call(c, m, F_RTA_ALLOWED);
        g_state.have_item[i] = (int)c.r[3] > 0;
        c.r[3] = car;
        c.r[4] = i;
        c.r[5] = g_out;
        c.r[6] = g_out + 4;
        ppu_call(c, m, F_RTA_GET);
        g_state.item[i] = (int)c.r[3];
        g_state.item_min[i] = (int)vm_r32(g_out);
        g_state.item_max[i] = (int)vm_r32(g_out + 4);
    }
}

// Probe (this copy): GT6_HUD_CARS=1 logs every racer's position and race order with the state log.
void probe_cars(PPUContext& c, u8* m, u32 iface, u32 list) {
    static const bool on = getenv("GT6_HUD_CARS") != nullptr;
    static u64 last;
    u64 now = host_time_us();
    if (!on || now - last < 2000000) return;
    last = now;
    u32 racers = rd(list + RACERS_BASE);
    int n = (int)rd(rd(list + 52) + 24), m_ = (int)vcall(c, m, iface, 20);
    LOGI("hud: %d racers, %d entries", n, m_);
    for (int i = 0; i < n && i < 32; i++) {
        u32 obj = vcall(c, m, racers + i * RACER_SIZE, 20);
        u32 p = obj ? vcall(c, m, obj, 184) : 0;
        u32 e = i < m_ ? vcall(c, m, iface, 40, i) : 0;
        int rank = e ? (int)vcall(c, m, e, 32) : -1, local = e ? (int)(vcall(c, m, e, 28) & 0xff) : -1;
        int lap = e ? (int)vcall(c, m, e, 40) : -1;
        u32 o = obj ? vcall(c, m, obj, 188) : 0;
        if (ok(p, 12) && ok(o, 16)) LOGI("hud:   %d [%s] rank %d local %d lap %d pos %.2f %.2f %.2f ori %.3f %.3f %.3f %.3f", i, g_state.car[i].name, rank, local, lap, rf(p), rf(p + 4), rf(p + 8), rf(o), rf(o + 4), rf(o + 8), rf(o + 12));
        else if (ok(p, 12)) LOGI("hud:   %d rank %d local %d lap %d pos %.2f %.2f %.2f", i, rank, local, lap, rf(p), rf(p + 4), rf(p + 8));
        else LOGI("hud:   %d obj %08x no position", i, obj);
    }
}

// Launcher options: the game's own fuel gauge and standings can be hidden. Every piece of the race HUD is a pseudo widget whose root (+20) is shown while bit 2 of root+232 is set; the instances are found by vtable.
const u32 VT_FUEL_METER = 0x01573450, VT_DRIVER_ORDER = 0x015732e8;
// each of the game's pieces that can be hidden: its class's vtable and the launcher switch
struct Hideable {
    u32 vtable;
    const bool* on;
    bool self = false;  // the widget itself carries the flag (GT6's course map parts), not a root at +20
} const HIDEABLE[] = {{VT_FUEL_METER, &g_settings.hud_hide_fuel},       {VT_DRIVER_ORDER, &g_settings.hud_hide_tower},
                      {0x015737c0 /* TotalTime */, &g_settings.hud_hide_time}, {0x01573568 /* CourseTime */, &g_settings.hud_hide_clock},
                      {0x01573540 /* CourseWater */, &g_settings.hud_hide_rain}, {0x015733b0 /* TireCondition */, &g_settings.hud_hide_tyres},
                      {0x01573838 /* Indicator */, &g_settings.hud_hide_lights},
                      // (with the dials: GT6's digital gear and speed, and the boost gauge)
                      {0x01573860 /* GearPosition */, &g_settings.hud_hide_lights}, {0x01573888 /* SpeedDigital */, &g_settings.hud_hide_lights},
                      {0x01573428 /* TurboMeter */, &g_settings.hud_hide_lights},
                      {0x01573940 /* Position */, &g_settings.hud_hide_pos}, {0x015738e0 /* Lap */, &g_settings.hud_hide_lap},
                      {0x015736f8 /* CurrentTime: the lap timer in the middle */, &g_settings.hud_hide_laptime}, {0x015736a8 /* DiffTime */, &g_settings.hud_hide_laptime},
                      {0x01573798 /* BestTime */, &g_settings.hud_hide_best}, {0x01573630 /* LastTime */, &g_settings.hud_hide_best}, {0x015735b8 /* OverallBest */, &g_settings.hud_hide_best},
                      {0x015733d8 /* GMeter */, &g_settings.hud_hide_gmeter}};
// (GT6's own course map is hidden in the renderers instead: res_passes.h hud_skip_draw)

// A widget's flag word at +236 as seen on the map's widgets (8000fc00, 8040fc00, 9040fe80): anything else at a
// vtable match is data that happens to hold the same number, and is left alone.
bool widget_flags(u32 v) { return (v & 0xF000FC00u) == 0x8000FC00u || (v & 0xF000FC00u) == 0x9000FC00u; }
bool any_hidden() {
    for (const Hideable& h : HIDEABLE)
        if (*h.on) return true;
    return false;
}
const int HIDDEN_MAX = 48;
u32 g_hidden[HIDDEN_MAX];
bool g_hidden_self[HIDDEN_MAX];
int g_hidden_n;
u64 g_hide_scan_us;
void hide_pieces() {
    if (!any_hidden()) return;
    u64 now = host_time_us();
    bool stale = g_hidden_n == 0;
    for (int i = 0; i < g_hidden_n; i++)
        if (!ok(g_hidden[i], 24) || rd(g_hidden[i]) == 0) stale = true;
    if (stale && now - g_hide_scan_us > 3000000) {
        g_hide_scan_us = now;
        g_hidden_n = 0;
        static std::vector<u8> chunk(0x10000);
        for (u32 a = 0x50000000; a < 0x70000000 && g_hidden_n < HIDDEN_MAX; a += 0x10000) {
            MEMORY_BASIC_INFORMATION mi{};
            if (!VirtualQuery(g_mem + a, &mi, sizeof(mi))) break;
            if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
            SIZE_T got = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), g_mem + a, chunk.data(), chunk.size(), &got) || got != chunk.size()) continue;
            for (u32 o = 0; o + 24 <= (u32)chunk.size() && g_hidden_n < HIDDEN_MAX; o += 4) {
                u32 v = ld32(chunk.data(), o);
                for (const Hideable& h : HIDEABLE)
                    if (v == h.vtable && *h.on && g_hidden_n < HIDDEN_MAX && (h.self ? o + 240 <= (u32)chunk.size() && widget_flags(ld32(chunk.data(), o + 236)) : ok(ld32(chunk.data(), o + 20), 240))) g_hidden_self[g_hidden_n] = h.self, g_hidden[g_hidden_n++] = a + o;
            }
        }
        LOGI("hud: %d game HUD pieces found to hide (%.0f ms)", g_hidden_n, (host_time_us() - now) / 1000.0);
        for (int i = 0, said = 0; i < g_hidden_n && said < 8; i++)
            if (g_hidden_self[i] && ok(g_hidden[i] + 232, 8)) {
                said++;
                LOGI("hud:   map part %08x vt %08x +228 %08x +232 %08x +236 %08x", g_hidden[i], rd(g_hidden[i]), rd(g_hidden[i] + 228), rd(g_hidden[i] + 232), rd(g_hidden[i] + 236));
            }
    }
    for (int i = 0; i < g_hidden_n; i++) {
        u32 root = g_hidden_self[i] ? g_hidden[i] : rd(g_hidden[i] + 20);
        if (!ok(root + 232, 8)) continue;
        u32 lo = vm_r32(root + 236);
        if (lo & 2) vm_w32(root + 236, lo & ~2u);
    }
}

// Testing aid: GT6_HUD_LOG=<seconds> logs what the overlay has that often.
void log_state(u32 car) {
    static const double every = getenv("GT6_HUD_LOG") ? atof(getenv("GT6_HUD_LOG")) : 0;
    static u64 last;
    u64 now = host_time_us();
    if (every <= 0 || now - last < (u64)(every * 1e6)) return;
    last = now;
    const State& s = g_state;
    LOGI("hud: car %08x speed %.1f fuel %.3f tank %.1f per lap %.3f laps %d/%d best %.0f last %.0f pos %d/%d tyres %.1f %.1f %.1f %.1f page %d", car, rf(g_packet + P_SPEED), s.fuel, s.tank, s.per_lap, s.laps_done, s.laps_total,
         s.lap_best, s.lap_last, s.pos, s.cars, s.tyres[0], s.tyres[1], s.tyres[2], s.tyres[3], g_page.load());
    for (int i = 1; i <= RTA_COUNT; i++) LOGI("hud:   item %d allowed %d value %d (%d-%d)", i, s.have_item[i], s.item[i], s.item_min[i], s.item_max[i]);
    LOGI("hud:   total %d lap %d tod %d rain %.3f tyres %.3f %.3f %.3f %.3f / %.3f %.3f %.3f %.3f bytes184 %02x %02x %02x %02x %02x %02x %02x %02x", s.total_ms, s.lap_ms, s.tod_sec, s.rain, s.tyre_temp[0], s.tyre_temp[1], s.tyre_temp[2], s.tyre_temp[3], s.tyre_wear[0], s.tyre_wear[1], s.tyre_wear[2], s.tyre_wear[3], s.rec_bytes[0], s.rec_bytes[1], s.rec_bytes[2], s.rec_bytes[3], s.rec_bytes[4], s.rec_bytes[5], s.rec_bytes[6], s.rec_bytes[7]);
}
u32 g_rec_dump;

// What GT6's own HUD widgets show, from the same places they read it (the widgets' context is ctx):
// - TotalTime and CurrentTime: the record at ctx+4, +144 race time and +148 lap time in ms
// - CourseTime (time of day): ctx+0 vtable +100 gives a clock; its +24 and +28 add up to ms of the day
// - CourseWater (rain): ctx+0 vtable +104 gives an object whose +8 writes the water level, 0-1, to its argument
// - TireCondition: the record's +64..+76, each tyre's temperature in C (FL FR RL RR), and +80..+92 its wear (0 new)
// - Indicator (headlights): the record's +188 (the lamp lit) and +189 (which icon: 0 the main beam, else the dipped one)
// When the race clock last moved: while it stands still (paused, the countdown, after the finish) the MFD leaves the
// D-pad to the game, so the pause menu and the result screens work.
std::atomic<u64> g_clock_moved_us{0};
bool race_running() {
    const u64 t = g_clock_moved_us.load(std::memory_order_relaxed);
    return t && host_time_us() - t < 1000000;  // (the clock is read about every 0.1 s and may repeat for a few reads)
}
void read_record(PPUContext& c, u8* m, u32 ctx) {
    State& s = g_state;
    u32 rec = rd(ctx + 4), status = rd(ctx);
    g_rec_dump = rec;
    if (ok(rec, 200)) {
        const int was_ms = s.total_ms;
        s.total_ms = (int)vm_r32(rec + 144);
        if (s.total_ms != was_ms && s.total_ms > 0) g_clock_moved_us.store(host_time_us(), std::memory_order_relaxed);
        s.lap_ms = (int)vm_r32(rec + 148);
        for (int i = 0; i < 4; i++) {
            s.tyre_temp[i] = rf(rec + 64 + i * 4);
            s.tyre_wear[i] = rf(rec + 80 + i * 4);
            s.tyre_load[i] = rf(rec + 96 + i * 4);
            s.tyre_slip[i] = rf(rec + 112 + i * 4);
        }
        memcpy(s.rec_bytes, g_mem + rec + 184, 16);
        s.lights_known = true;
        s.lights_on = g_mem[rec + 188] != 0;
        s.high_beam = g_mem[rec + 189] == 0;
    }
    if (ok(status, 8) && ok(g_out, 16)) {
        u32 clock = vcall(c, m, status, 100);
        if (clock) {
            int ms = (int)(vcall(c, m, clock, 24) + vcall(c, m, clock, 28));
            int sec = ms / 1000 % 86400;
            s.tod_sec = sec < 0 ? sec + 86400 : sec;
        }
        u32 water = vcall(c, m, status, 104);
        if (water) {
            vm_w32(g_out + 8, 0);
            vcall(c, m, water, 8, g_out + 8);
            s.rain = rf(g_out + 8);
        }
    }
}

// Each frame of a race. Only one thread at a time, and the widget's own registers come through unchanged.
void tick(PPUContext& c, u8* m) {
    u64 now = host_time_us();
    if (g_lock.test_and_set(std::memory_order_acquire)) return;
    u64 r3 = c.r[3], r4 = c.r[4], r2 = c.r[2];
    if (!g_packet) {
        g_packet = vm::alloc(vm::USER64K, 0x10000);
        g_out = g_packet + 0x1000;
    }
    hide_pieces();
    static u64 cars_us;
    if (g_ring && (g_settings.hud_radar || g_settings.hud_map || g_settings.hud_tower) && now - cars_us > 30000) {
        cars_us = now;
        read_cars(c, m, g_ring - SELF_RING);
    }
    int pending = g_pending.exchange(0);
    const u64 every = g_settings.rig ? 15000 : phone_on() || g_settings.hud_dash ? 30000 : 100000;  // (the phone dashboard: ~30 readings a second; the rig's tachometer ~60)
    if (g_ring && g_packet && (pending || now - g_read_us.load(std::memory_order_relaxed) > every)) {
        g_read_us.store(now, std::memory_order_relaxed);
        u32 car = read_race(c, m, g_ring - SELF_RING);
        read_record(c, m, (u32)r4);
        if (car) {
            if (pending) {
                c.r[3] = car;
                c.r[4] = pending >> 8;
                c.r[5] = (u64)(s64)((pending & 0xff) - 128);
                ppu_call(c, m, F_RTA_ADD);
            }
            read_items(c, m, car);
            g_live_us.store(now, std::memory_order_relaxed);
            log_state(car);
        }
        if (car && phone_on()) {
            // the telemetry packet's other fields (the game's JSON names them: engineRPS +24, maxEngineRPS +28,
            // engineOilPressure +52, carSpeed +56, gear +88, localAcceleration +168, bodyHeight +180) and the widgets'
            // record (tyre load and slip, read by read_record)
            const State& s = g_state;
            PhoneTele t;
            t.rps = rf(g_packet + 24), t.max_rps = rf(g_packet + 28), t.oil_p = rf(g_packet + 52), t.speed = rf(g_packet + P_SPEED);
            t.gear = (int)vm_r32(g_packet + P_GEAR);
            t.fuel = s.fuel, t.tank = s.tank, t.laps_total = s.laps_total, t.lap = s.laps_done;
            t.best_ms = s.lap_best, t.last_ms = s.lap_last, t.race_ms = s.total_ms, t.lap_ms = s.lap_ms, t.pos = s.pos, t.cars = s.cars;
            for (int i = 0; i < 3; i++) t.accel[i] = rf(g_packet + 168 + i * 4);
            t.ride = rf(g_packet + 180);
            const u32 rec = rd((u32)r4 + 4);
            for (int i = 0; i < 4; i++) {
                t.tyre_c[i] = s.tyre_temp[i] > -1 ? s.tyre_temp[i] : s.tyres[i];
                t.wear[i] = s.tyre_wear[i];
                if (ok(rec, 200)) t.load[i] = s.tyre_load[i], t.slip[i] = s.tyre_slip[i];
            }
            // the RTA settings as the MFD shows them (read just now, after any change), and the fuel map (0: not built in)
            for (int i = 1; i <= RTA_COUNT; i++) t.rta_have[i] = s.have_item[i], t.rta[i] = s.item[i], t.rta_min[i] = s.item_min[i], t.rta_max[i] = s.item_max[i];
#if HUD_FUELMAP
            t.fuel_map = gt6_fuelmap_get();
#else
            t.fuel_map = 0;
#endif
            t.mfd_page = g_page.load(std::memory_order_relaxed);
            phone_publish(t);
        }
    }
    c.r[2] = r2;
    c.r[3] = r3;
    c.r[4] = r4;
    g_lock.clear(std::memory_order_release);
}

void hook_rta(PPUContext& c, u8* m) {  // (widget, context)
    g_ring = vm_r32((u32)c.r[3] + 12);
    g_display = vm_r32((u32)c.r[3] + 4);
    tick(c, m);
    ppu_call(c, m, ORIG_RTA_UPDATE);
}

void hook_fuel(PPUContext& c, u8* m) {  // (widget, context)
    tick(c, m);
    ppu_call(c, m, ORIG_FUEL_UPDATE);
}

bool live() {
    u64 t = g_live_us.load(std::memory_order_relaxed);
    return t && host_time_us() - t < 500000;
}

// --- input ---

bool page_usable(int p) {
    if (p == PAGE_FUELMAP) {
#if HUD_FUELMAP
        return gt6_fuelmap_in_race();
#else
        return false;
#endif
    }
    return !PAGES[p].item || g_state.have_item[PAGES[p].item];
}

void next_page(int dir) {
    int p = g_page.load(std::memory_order_relaxed);
    for (int i = 0; i < PAGE_COUNT; i++) {
        p = (p + dir + PAGE_COUNT) % PAGE_COUNT;
        if (page_usable(p)) break;
    }
    g_page.store(p, std::memory_order_relaxed);
}

void adjust(int dir) {
#if HUD_FUELMAP
    if (g_page.load(std::memory_order_relaxed) == PAGE_FUELMAP) {  // up: a higher map, more saving
        gt6_fuelmap_step(dir);
        return;
    }
#endif
    int item = PAGES[g_page.load(std::memory_order_relaxed)].item;
    if (!item || !g_state.have_item[item]) return;
    int old = g_pending.load();
    if (old && (old >> 8) != item) return;  // another item still on its way
    int steps = old ? (old & 0xff) - 128 : 0;
    g_pending.compare_exchange_strong(old, item * 256 + 128 + steps + dir);
}

extern std::atomic<int> g_zoom_step;
enum { BTN_UP = 1, BTN_DOWN = 2, BTN_LEFT = 4, BTN_RIGHT = 8, BTN_ZOOM = 16 };

void press(u32 btn) {
    if (btn & BTN_LEFT) next_page(-1);
    if (btn & BTN_RIGHT) next_page(1);
    if (btn & BTN_UP) adjust(1);
    if (btn & BTN_DOWN) adjust(-1);
    if (btn & BTN_ZOOM) {  // the radar's next zoom step, then back to the start range
        int n = (int)g_settings.hud_radar_zoom.size(), i = g_zoom_step.load();
        if (n) g_zoom_step.store(i + 1 >= n ? -1 : i + 1);
    }
}

// Wheel and shifter buttons through winmm, which needs nothing set up: ini keys mfd_up/down/left/right are
// "vid:pid:button" (hex, hex, button number from 1).
struct JoyBind {
    int vid = 0, pid = 0, button = 0, id = -1;
} g_binds[5];

struct JOYINFOEX_ {
    DWORD dwSize, dwFlags, dwXpos, dwYpos, dwZpos, dwRpos, dwUpos, dwVpos, dwButtons, dwButtonNumber, dwPOV, dwReserved1, dwReserved2;
};
struct JOYCAPS_ {
    WORD wMid, wPid;
    WCHAR szPname[32];
    BYTE rest[512];
};
typedef UINT(WINAPI* PFN_joyGetPosEx)(UINT, JOYINFOEX_*);
typedef UINT(WINAPI* PFN_joyGetDevCapsW)(UINT_PTR, JOYCAPS_*, UINT);
PFN_joyGetPosEx g_joy_pos;
PFN_joyGetDevCapsW g_joy_caps;

void joy_open() {
    bool any = false;
    const std::string* specs[5] = {&g_settings.mfd_up, &g_settings.mfd_down, &g_settings.mfd_left, &g_settings.mfd_right, &g_settings.mfd_zoom};
    for (int i = 0; i < 5; i++) {        JoyBind& b = g_binds[i];
        if (sscanf(specs[i]->c_str(), "%x:%x:%d", &b.vid, &b.pid, &b.button) == 3 && b.button > 0 && b.button <= 32) any = true;
        else b.button = 0;
    }
    if (!any) return;
    HMODULE h = LoadLibraryW(L"winmm.dll");
    if (!h) return;
    g_joy_pos = (PFN_joyGetPosEx)(void*)GetProcAddress(h, "joyGetPosEx");
    g_joy_caps = (PFN_joyGetDevCapsW)(void*)GetProcAddress(h, "joyGetDevCapsW");
}

u32 joy_buttons() {
    if (!g_joy_pos || !g_joy_caps) return 0;
    static u64 last_find, last_read;
    static u32 last;
    u64 now = host_time_us();
    if (now - last_read < 5000) return last;  // pads are read far more often than this helps
    last_read = now;
    if (now - last_find > 5000000) {  // the devices may be switched on later
        last_find = now;
        for (JoyBind& b : g_binds) {
            b.id = -1;
            for (UINT id = 0; b.button && id < 16; id++) {
                JOYCAPS_ caps{};
                if (!g_joy_caps(id, &caps, sizeof(caps)) && caps.wMid == b.vid && caps.wPid == b.pid) {
                    JOYINFOEX_ ji{};
                    ji.dwSize = sizeof(ji);
                    ji.dwFlags = 0x80;  // JOY_RETURNBUTTONS
                    if (!g_joy_pos(id, &ji)) {
                        b.id = (int)id;
                        break;
                    }
                }
            }
        }
    }
    u32 out = 0;
    static const u32 bits[5] = {BTN_UP, BTN_DOWN, BTN_LEFT, BTN_RIGHT, BTN_ZOOM};
    for (int i = 0; i < 5; i++) {
        const JoyBind& b = g_binds[i];
        if (b.id < 0 || !b.button) continue;
        JOYINFOEX_ ji{};
        ji.dwSize = sizeof(ji);
        ji.dwFlags = 0x80;
        if (!g_joy_pos(b.id, &ji) && (ji.dwButtons >> (b.button - 1) & 1)) out |= bits[i];
    }
    last = out;
    return out;
}

// --- drawing ---
//
// The overlay is drawn with GDI+ (anti-aliased shapes and Windows fonts) into a premultiplied BGRA image the size of
// the window; the renderer blends it over the game's picture. Only the pieces' rectangles are cleared, drawn and sent
// to the GPU, so a 1440p window does not upload a whole frame.

namespace gp {
typedef int Status;
struct RectF {
    float X, Y, Width, Height;
};
struct PointF {
    float X, Y;
};
struct StartupInput {
    UINT32 version = 1;
    void* callback = nullptr;
    BOOL no_thread = FALSE, no_codecs = FALSE;
};
#define GP_FN(ret, name, args) typedef ret(WINAPI* name##_t) args; name##_t name;
GP_FN(Status, GdiplusStartup, (ULONG_PTR*, const StartupInput*, void*))
GP_FN(Status, GdipCreateBitmapFromScan0, (INT, INT, INT, INT, BYTE*, void**))
GP_FN(Status, GdipDisposeImage, (void*))
GP_FN(Status, GdipGetImageGraphicsContext, (void*, void**))
GP_FN(Status, GdipDeleteGraphics, (void*))
GP_FN(Status, GdipSetSmoothingMode, (void*, int))
GP_FN(Status, GdipSetTextRenderingHint, (void*, int))
GP_FN(Status, GdipSetPixelOffsetMode, (void*, int))
GP_FN(Status, GdipCreateSolidFill, (UINT32, void**))
GP_FN(Status, GdipSetSolidFillColor, (void*, UINT32))
GP_FN(Status, GdipDeleteBrush, (void*))
GP_FN(Status, GdipCreateLineBrush, (const void*, const void*, UINT32, UINT32, int, void**))
GP_FN(Status, GdipCreatePen1, (UINT32, float, int, void**))
GP_FN(Status, GdipSetPenColor, (void*, UINT32))
GP_FN(Status, GdipSetPenWidth, (void*, float))
GP_FN(Status, GdipDeletePen, (void*))
GP_FN(Status, GdipCreatePath, (int, void**))
GP_FN(Status, GdipResetPath, (void*))
GP_FN(Status, GdipDeletePath, (void*))
GP_FN(Status, GdipAddPathArc, (void*, float, float, float, float, float, float))
GP_FN(Status, GdipAddPathLine, (void*, float, float, float, float))
GP_FN(Status, GdipClosePathFigure, (void*))
GP_FN(Status, GdipFillPath, (void*, void*, void*))
GP_FN(Status, GdipDrawPath, (void*, void*, void*))
GP_FN(Status, GdipFillRectangle, (void*, void*, float, float, float, float))
GP_FN(Status, GdipFillEllipse, (void*, void*, float, float, float, float))
GP_FN(Status, GdipDrawEllipse, (void*, void*, float, float, float, float))
GP_FN(Status, GdipDrawLine, (void*, void*, float, float, float, float))
GP_FN(Status, GdipCreateFontFamilyFromName, (const WCHAR*, void*, void**))
GP_FN(Status, GdipCreateFont, (void*, float, int, int, void**))
GP_FN(Status, GdipDeleteFont, (void*))
GP_FN(Status, GdipCreateStringFormat, (int, LANGID, void**))
GP_FN(Status, GdipSetStringFormatAlign, (void*, int))
GP_FN(Status, GdipSetStringFormatLineAlign, (void*, int))
GP_FN(Status, GdipSetStringFormatFlags, (void*, int))
GP_FN(Status, GdipDrawString, (void*, const WCHAR*, INT, void*, const RectF*, void*, void*))
GP_FN(Status, GdipMeasureString, (void*, const WCHAR*, INT, void*, const RectF*, void*, RectF*, INT*, INT*))
GP_FN(Status, GdipTranslateWorldTransform, (void*, float, float, int))
GP_FN(Status, GdipRotateWorldTransform, (void*, float, int))
GP_FN(Status, GdipResetWorldTransform, (void*))
GP_FN(Status, GdipSetClipRectI, (void*, INT, INT, INT, INT, int))
GP_FN(Status, GdipResetClip, (void*))
GP_FN(Status, GdipAddPathString, (void*, const WCHAR*, INT, void*, INT, float, const RectF*, void*))
GP_FN(Status, GdipSetPenLineJoin, (void*, int))
GP_FN(Status, GdipSetStringFormatTrimming, (void*, int))
GP_FN(Status, GdipSetPenLineCap197819, (void*, int, int, int))
GP_FN(Status, GdipSetClipPath, (void*, void*, int))
GP_FN(Status, GdipAddPathEllipse, (void*, float, float, float, float))
#undef GP_FN

bool load() {
    static int state = 0;  // 0 not tried, 1 ready, -1 not available
    if (state) return state > 0;
    state = -1;
    HMODULE h = LoadLibraryW(L"gdiplus.dll");
    if (!h) return false;
#define GP_LOAD(name) \
    if (!(name = (name##_t)(void*)GetProcAddress(h, #name))) return false;
    GP_LOAD(GdiplusStartup) GP_LOAD(GdipCreateBitmapFromScan0) GP_LOAD(GdipDisposeImage) GP_LOAD(GdipGetImageGraphicsContext)
    GP_LOAD(GdipDeleteGraphics) GP_LOAD(GdipSetSmoothingMode) GP_LOAD(GdipSetTextRenderingHint) GP_LOAD(GdipSetPixelOffsetMode)
    GP_LOAD(GdipCreateSolidFill) GP_LOAD(GdipSetSolidFillColor) GP_LOAD(GdipDeleteBrush) GP_LOAD(GdipCreateLineBrush)
    GP_LOAD(GdipCreatePen1) GP_LOAD(GdipSetPenColor) GP_LOAD(GdipSetPenWidth) GP_LOAD(GdipDeletePen) GP_LOAD(GdipCreatePath)
    GP_LOAD(GdipResetPath) GP_LOAD(GdipDeletePath) GP_LOAD(GdipAddPathArc) GP_LOAD(GdipAddPathLine) GP_LOAD(GdipClosePathFigure)
    GP_LOAD(GdipFillPath) GP_LOAD(GdipDrawPath) GP_LOAD(GdipFillRectangle) GP_LOAD(GdipFillEllipse) GP_LOAD(GdipDrawEllipse)
    GP_LOAD(GdipDrawLine) GP_LOAD(GdipCreateFontFamilyFromName) GP_LOAD(GdipCreateFont) GP_LOAD(GdipDeleteFont)
    GP_LOAD(GdipCreateStringFormat) GP_LOAD(GdipSetStringFormatAlign) GP_LOAD(GdipSetStringFormatLineAlign)
    GP_LOAD(GdipSetStringFormatFlags) GP_LOAD(GdipDrawString) GP_LOAD(GdipMeasureString) GP_LOAD(GdipTranslateWorldTransform)
    GP_LOAD(GdipRotateWorldTransform) GP_LOAD(GdipResetWorldTransform) GP_LOAD(GdipSetClipRectI) GP_LOAD(GdipResetClip)
    GP_LOAD(GdipAddPathString) GP_LOAD(GdipSetPenLineJoin) GP_LOAD(GdipSetStringFormatTrimming) GP_LOAD(GdipSetPenLineCap197819) GP_LOAD(GdipSetClipPath) GP_LOAD(GdipAddPathEllipse)
#undef GP_LOAD
    ULONG_PTR token;
    StartupInput in;
    if (GdiplusStartup(&token, &in, nullptr) != 0) return false;
    state = 1;
    return true;
}
}  // namespace gp

// Colours as 0xAARRGGBB, in the style of the GT4 port's race HUD (Kyle's pick): near-black see-through panels with no
// edge, light text, the player in gold, other cars as numbered dots in their own colours.
const u32 C_PANEL = 0xCC07090C, C_PANEL_HI = 0xCC07090C, C_EDGE = 0x38FFFFFF, C_TEXT = 0xFFE5ECF0, C_DIM = 0x8CFFFFFF,
          C_FAINT = 0x2EFFFFFF, C_ACCENT = 0xFFF2B33D, C_WARN = 0xFFE5484D, C_RIVAL = 0xFFC6B2FF, C_TRACK = 0xFFCFD8DE,
          C_BAR_OFF = 0x1FFFFFFF, C_ME_ROW = 0x29F2B33D, C_GOOD = 0xFF3ECF8E;

// The GT4 recomp's own race HUD (gt4_hud_look.h there, itself GT3's HUD): its colours, as 0xAARRGGBB.
const u32 K_TEXT = 0xFFEBEEF4, K_MUTED = 0xFF969EAC, K_ACCENT = 0xFFFFB830, K_GREEN = 0xFF46DC6E, K_YELLOW = 0xFFFFD23C,
          K_RED = 0xFFFF463C, K_PURPLE = 0xFFBE6EFF, K_CYAN = 0xFF78DCFF, K_BLUE = 0xFF5096FF, K_BADGE = 0xFFE6E8EE,
          K_INK = 0xFF14161A, K_ME = 0xFFF2B33D, K_PANEL = 0xCC000000;
u32 with_alpha(u32 col, float a) {  // col's own alpha times a
    u32 al = (u32)((col >> 24) * std::max(0.0f, std::min(1.0f, a)) + 0.5f);
    return al << 24 | (col & 0xFFFFFF);
}
u32 white(float a) { return with_alpha(0xFFFFFFFF, a); }

// A colour for each racer slot, the same on every part of the overlay (the GT4 HUD's sixteen); the player is gold.
const u32 CAR_COLOURS[] = {0xFF4F8BD6, 0xFFD65A4F, 0xFF58C4DC, 0xFF9BD65A, 0xFFC98BD6, 0xFFE08BB0, 0xFF7FD1B9, 0xFFD6A35A,
                           0xFF8F9CF0, 0xFFC7C7C7, 0xFF5AB0D6, 0xFFD6D65A, 0xFFB07FD6, 0xFF6FD68F, 0xFFD67F5A, 0xFF9BB0C7};
u32 car_colour(int slot, bool local) { return local ? K_ME : CAR_COLOURS[slot % 16]; }

struct Rect {
    int x, y, w, h;
};

struct Painter {
    void *g = nullptr, *bmp = nullptr, *brush = nullptr, *pen = nullptr, *path = nullptr, *family = nullptr, *family_bold = nullptr, *fmt = nullptr;
    void* family_game = nullptr;  // the game style's lettering: Segoe UI bold, outlined
    bool game = false;            // look 1: drawn like GT6's own HUD
    int look = 0;                 // the piece being drawn: 0 modern, 1 game, 2 GT4
    int opacity = -1;             // its background, 0..100 (-1 the look's own)
    std::vector<u32> px;
    int w = 0, h = 0;
    float u = 1;  // one unit: a pixel of a 1280x720 picture
    float base_u = 1;  // u before a piece's own size
    struct FontEntry {
        float size;
        int face;  // 0 regular, 1 semibold (modern), 2 Segoe UI Bold (GT4)
        void* font;
    };
    std::vector<FontEntry> font_cache;

    bool resize(int nw, int nh) {
        if (nw == w && nh == h && g) return true;
        if (g) gp::GdipDeleteGraphics(g), g = nullptr;
        if (bmp) gp::GdipDisposeImage(bmp), bmp = nullptr;
        px.assign((size_t)nw * nh, 0);
        w = nw;
        h = nh;
        // PixelFormat32bppPARGB: premultiplied, as the renderers blend it
        if (gp::GdipCreateBitmapFromScan0(w, h, w * 4, 0x000E200B, (BYTE*)px.data(), &bmp) || gp::GdipGetImageGraphicsContext(bmp, &g)) return false;
        gp::GdipSetSmoothingMode(g, 4);      // anti-aliased
        gp::GdipSetPixelOffsetMode(g, 4);    // half pixel: edges land where they are asked for
        gp::GdipSetTextRenderingHint(g, 4);  // anti-aliased text (no ClearType: it is drawn over a picture)
        if (!brush) gp::GdipCreateSolidFill(0, &brush);
        if (!pen) gp::GdipCreatePen1(0, 1, 2, &pen);
        if (!path) gp::GdipCreatePath(0, &path);
        if (!fmt) {
            gp::GdipCreateStringFormat(0x00001000 /* one line */, 0, &fmt);
            gp::GdipSetStringFormatTrimming(fmt, 3);  // a name too long for its box ends in an ellipsis
        }
        if (!family) {
            // Segoe UI, as the GT4 port's HUD (Segoe UI Variable where Windows has it)
            if (gp::GdipCreateFontFamilyFromName(L"Segoe UI Variable Text Semibold", nullptr, &family_bold) &&
                gp::GdipCreateFontFamilyFromName(L"Segoe UI Semibold", nullptr, &family_bold))
                family_bold = nullptr;
            if (gp::GdipCreateFontFamilyFromName(L"Segoe UI Variable Text", nullptr, &family) &&
                gp::GdipCreateFontFamilyFromName(L"Segoe UI", nullptr, &family))
                gp::GdipCreateFontFamilyFromName(L"Arial", nullptr, &family);
            if (!family_bold) family_bold = family;
            if (gp::GdipCreateFontFamilyFromName(L"Segoe UI", nullptr, &family_game)) family_game = family;
        }
        for (FontEntry& f : font_cache)
            if (f.font) gp::GdipDeleteFont(f.font);
        font_cache.clear();  // (sizes are in pixels of this window)
        return true;
    }
    // A font of `size` units: bold is the semibold face. Made once for each size and kept.
    void* font(float size, bool bold) {
        const int face = !bold ? 0 : look == 2 ? 2 : 1;
        for (auto& f : font_cache)
            if (f.size == size * u && f.face == face && f.font) return f.font;
        FontEntry e{size * u, face, nullptr};
        // the modern look's bold is the semibold face; the GT4 look's is Segoe UI Bold, as the GT4 HUD
        if (face == 2) gp::GdipCreateFont(family_game, size * u, 1, 2, &e.font);
        else gp::GdipCreateFont(face ? family_bold : family, size * u, face && family_bold == family ? 1 : 0, 2, &e.font);
        font_cache.push_back(e);
        return e.font;
    }    void clear(const Rect& r) {
        for (int y = std::max(0, r.y); y < std::min(h, r.y + r.h); y++) {
            int x0 = std::max(0, r.x), x1 = std::min(w, r.x + r.w);
            if (x1 > x0) memset(&px[(size_t)y * w + x0], 0, (size_t)(x1 - x0) * 4);
        }
    }
    void rounded(float x, float y, float rw, float rh, float r) {
        gp::GdipResetPath(path);
        r = std::min(r, std::min(rw, rh) / 2);
        if (r <= 0.5f) {
            gp::GdipAddPathLine(path, x, y, x + rw, y);
            gp::GdipAddPathLine(path, x + rw, y, x + rw, y + rh);
            gp::GdipAddPathLine(path, x + rw, y + rh, x, y + rh);
        } else {
            gp::GdipAddPathArc(path, x, y, 2 * r, 2 * r, 180, 90);
            gp::GdipAddPathArc(path, x + rw - 2 * r, y, 2 * r, 2 * r, 270, 90);
            gp::GdipAddPathArc(path, x + rw - 2 * r, y + rh - 2 * r, 2 * r, 2 * r, 0, 90);
            gp::GdipAddPathArc(path, x, y + rh - 2 * r, 2 * r, 2 * r, 90, 90);
        }
        gp::GdipClosePathFigure(path);
    }
    void fill_round(float x, float y, float rw, float rh, float r, u32 col) {
        rounded(x, y, rw, rh, r);
        gp::GdipSetSolidFillColor(brush, col);
        gp::GdipFillPath(g, brush, path);
    }
    void stroke_round(float x, float y, float rw, float rh, float r, u32 col, float width) {
        rounded(x, y, rw, rh, r);
        gp::GdipSetPenColor(pen, col);
        gp::GdipSetPenWidth(pen, width);
        gp::GdipDrawPath(g, pen, path);
    }
    void fill(float x, float y, float rw, float rh, u32 col) {
        gp::GdipSetSolidFillColor(brush, col);
        gp::GdipFillRectangle(g, brush, x, y, rw, rh);
    }
    void circle(float cx, float cy, float r, u32 col) {
        gp::GdipSetSolidFillColor(brush, col);
        gp::GdipFillEllipse(g, brush, cx - r, cy - r, 2 * r, 2 * r);
    }
    void ring(float cx, float cy, float r, u32 col, float width) {
        gp::GdipSetPenColor(pen, col);
        gp::GdipSetPenWidth(pen, width);
        gp::GdipDrawEllipse(g, pen, cx - r, cy - r, 2 * r, 2 * r);
    }
    void line(float x0, float y0, float x1, float y1, u32 col, float width) {
        gp::GdipSetPenColor(pen, col);
        gp::GdipSetPenWidth(pen, width);
        gp::GdipDrawLine(g, pen, x0, y0, x1, y1);
    }
    // Text in the box: align 0 left, 1 centre, 2 right; vertically centred.
    void text(const char* s, float x, float y, float bw, float bh, float size, bool bold, u32 col, int align = 0) {
        wchar_t ws[96];
        int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, ws, 96);
        if (n <= 0) return;
        gp::GdipSetStringFormatAlign(fmt, align);
        gp::GdipSetStringFormatLineAlign(fmt, 1);
        gp::GdipSetSolidFillColor(brush, col);
        // the game style: light text with a dark outline, as GT6 writes its HUD (but upright)
        if (game && ((col >> 16 & 255) + (col >> 8 & 255) + (col & 255)) > 300) {
            gp::RectF r{x, y, bw, bh};
            gp::GdipResetPath(path);
            gp::GdipAddPathString(path, ws, -1, family_game, bold ? 1 : 0, size * u * 1.08f, &r, fmt);  // upright (Kyle: no italics)
            gp::GdipSetPenColor(pen, (u32)(((col >> 24) * 0xD8 / 255) << 24));
            gp::GdipSetPenWidth(pen, std::max(1.6f, size * u * (bold ? 0.17f : 0.13f)));
            gp::GdipSetPenLineJoin(pen, 2);
            gp::GdipDrawPath(g, pen, path);
            gp::GdipFillPath(g, brush, path);
            gp::GdipSetPenLineJoin(pen, 0);
            return;
        }
        // the modern look: a soft shadow under light text, as the game's HUD has
        if (look == 0 && (col >> 24) > 0xC0 && ((col >> 16 & 255) + (col >> 8 & 255) + (col & 255)) > 360) {
            gp::GdipSetSolidFillColor(brush, 0x90000000);
            gp::RectF sr{x + 0.8f * u, y + 0.9f * u, bw, bh};
            gp::GdipDrawString(g, ws, -1, font(size, bold), &sr, fmt, brush);
            gp::GdipSetSolidFillColor(brush, col);
        }
        gp::RectF r{x, y, bw, bh};
        gp::GdipDrawString(g, ws, -1, font(size, bold), &r, fmt, brush);
    }
    // The GT4 HUD's text calls (sizes in window pixels, Segoe UI Bold): s with its capitals and digits centred on height
    // cy, at x by align (0 left, 0.5 centre, 1 right). tb: cut to max_w with an ellipsis.
    float width(const std::string& s, float px) {
        wchar_t ws[96];
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, ws, 96);
        if (n <= 1 || px < 1) return 0;
        px = roundf(px * 4) / 4;
        gp::RectF lay{0, 0, 10000, px * 3}, box{};
        gp::GdipSetStringFormatAlign(fmt, 0);
        gp::GdipMeasureString(g, ws, -1, font(px / u, true), &lay, fmt, &box, nullptr, nullptr);
        return box.Width - px * 0.3f;  // (GDI+ pads the ends by about a sixth of the size each)
    }
    float fit(const std::string& s, float px, float max_w) {
        float tw = width(s, px);
        return tw > max_w && tw > 0 ? px * max_w / tw : px;
    }
    void tb(const std::string& s, float x, float cy, float max_w, float px, u32 col, float align = 0) {
        if (s.empty() || px < 1 || (col >> 24) == 0) return;
        px = roundf(px * 4) / 4;
        const float pad = px * 0.17f;  // (GDI+'s own padding, so the letters land on x)
        float bx = align <= 0 ? x - pad : align >= 1 ? x - max_w - pad : x - max_w / 2 - pad;
        text(s.c_str(), bx, cy - px + px * 0.07f, max_w + 2 * pad, 2 * px, px / u, true, col, align <= 0 ? 0 : align >= 1 ? 2 : 1);
    }
    void t(const std::string& s, float x, float cy, float px, u32 col, float align = 0.5f) { tb(s, x, cy, 4000, px, col, align); }
    // A small triangle pointing left (dir -1), right (1), up (-2) or down (2), centred on x, y.
    void arrow(float x, float y, float r, int dir, u32 col) {
        gp::GdipResetPath(path);
        if (dir == -1 || dir == 1) {
            gp::GdipAddPathLine(path, x + dir * r, y, x - dir * r * 0.6f, y - r * 0.85f);
            gp::GdipAddPathLine(path, x - dir * r * 0.6f, y - r * 0.85f, x - dir * r * 0.6f, y + r * 0.85f);
        } else {
            const float d = dir < 0 ? -1.0f : 1.0f;
            gp::GdipAddPathLine(path, x, y + d * r, x - r * 0.85f, y - d * r * 0.6f);
            gp::GdipAddPathLine(path, x - r * 0.85f, y - d * r * 0.6f, x + r * 0.85f, y - d * r * 0.6f);
        }
        gp::GdipClosePathFigure(path);
        gp::GdipSetSolidFillColor(brush, col);
        gp::GdipFillPath(g, brush, path);
    }
    // A bar with fully rounded ends (the GT4 HUD's bars).
    void bar(float x, float y, float bw, float bh, u32 col) { fill_round(x, y, bw, bh, bh / 2, col); }
    // A panel: one dark see-through rounded box (title_h: a faint line under a title).
    void panel(float x, float y, float pw, float ph, float title_h) {
        const float r = std::min(10 * u, ph * 0.2f);
        // the background's opacity: the piece's own setting, or the look's (game 35 %, GT4 80 %, modern 83 %)
        const float o = opacity >= 0 ? opacity / 100.0f : look == 1 ? 0x5A / 255.0f : look == 2 ? 0.8f : 0xD4 / 255.0f;
        if (o <= 0) return;
        if (game) {  // the game style: only a light shade
            fill_round(x, y, pw, ph, r, with_alpha(0xFF000000, o));
            return;
        }
        if (look == 2) {
            // the GT4 HUD's panel: flat black, its corners rounded as GT3's widgets (0.18 of the shorter side's half)
            fill_round(x, y, pw, ph, 0.18f * std::min(pw, ph) / 2, with_alpha(0xFF000000, o));
            return;
        }
        // the modern look: the GT4 HUD's dark see-through box with a soft shadow under it, a slight fall from a lighter
        // top to a darker bottom, and a hairline of light along the top edge
        const float k = std::min(1.0f, o / 0.83f);
        for (int i = 4; i >= 1; i--) fill_round(x - i * 0.8f * u, y - i * 0.4f * u + 1.5f * u, pw + i * 1.6f * u, ph + i * 1.6f * u, r + i * u, with_alpha(0x0D000000, k));
        rounded(x, y, pw, ph, r);
        gp::PointF a{x, y}, b{x, y + ph};
        void* grad = nullptr;
        if (!gp::GdipCreateLineBrush(&a, &b, with_alpha(0xFF161B22, o), with_alpha(0xFF06080B, o), 0, &grad)) {
            gp::GdipFillPath(g, grad, path);
            gp::GdipDeleteBrush(grad);
        }
        line(x + r, y + 0.5f, x + pw - r, y + 0.5f, with_alpha(0x22FFFFFF, k), 1);
        if (title_h > 0) line(x + 10 * u, y + title_h, x + pw - 10 * u, y + title_h, with_alpha(0x14FFFFFF, k), 1);
    }
    // A car on a map and in the tower: a dot in its colour with its position in it.
    void dot(float x, float y, float r, u32 col, int number, bool me = false) {
        if (look == 2) {  // the GT4 HUD's: on a dark edge
            circle(x, y, r + 1, 0x8C000000);
            circle(x, y, r, col);
            if (r >= 4 && number > 0) t(std::to_string(number), x, y, r * 1.4f, K_INK);
            return;
        }
        circle(x, y, r + 1.5f * u, 0xE607090C);
        if (me) ring(x, y, r + 1.6f * u, 0xCCFFFFFF, 1.2f * u);
        circle(x, y, r, col);
        char n[8];
        snprintf(n, sizeof(n), "%d", number);
        text(n, x - r * 2, y - r, r * 4, r * 2, r * 1.2f / u, true, 0xFF07090C, 1);
    }
};
Painter g_paint;
HudImage g_image;
std::vector<Rect> g_last_rects;
u64 g_drawn_us;

// A label in spaced capitals (a hair space between letters), as modern race graphics set them.
std::string spaced(const char* s) {
    std::string r;
    for (const char* q = s; *q; q++) {
        if (q != s) r += "\xE2\x80\x8A";
        r += *q;
    }
    return r;
}

std::string fmt_time(float ms) {
    if (ms <= 0 || ms > 3.6e7f) return "-:--.---";
    int t = (int)ms;
    char s[32];
    snprintf(s, sizeof(s), "%d:%02d.%03d", t / 60000, t / 1000 % 60, t % 1000);
    return s;
}

// Where a piece goes: its default top left, or the launcher's position (percent of the window for its top left),
// kept inside the window.
int g_pic_x, g_pic_y;  // where the game's picture starts in the window: the pieces are laid out in the picture
bool g_d2;             // drawing the second display's picture (hud2_* positions and sizes)
Rect g_piece_def[HUD_PIECES], g_piece_at[HUD_PIECES];  // each piece's default place and where it went, last drawn (the launcher's preview)
Rect g_piece_at2[HUD_PIECES];                           // the same on the second display
void place(int piece, int w, int h, int win_w, int win_h, int& x, int& y) {
    if (g_d2) {
        const float* pos = g_settings.hud2_pos[piece];
        if (pos[0] >= 0) x = (int)(pos[0] * win_w / 100 + 0.5f);
        if (pos[1] >= 0) y = (int)(pos[1] * win_h / 100 + 0.5f);
        x = std::max(0, std::min(x, win_w - w));
        y = std::max(0, std::min(y, win_h - h));
        g_piece_at2[piece] = {x, y, w, h};
        return;
    }
    g_piece_def[piece] = {x, y, w, h};
    const float* pos = g_settings.hud_pos[piece];
    if (pos[0] >= 0) x = (int)(pos[0] * win_w / 100 + 0.5f);
    if (pos[1] >= 0) y = (int)(pos[1] * win_h / 100 + 0.5f);
    x = std::max(0, std::min(x, win_w - w)) + g_pic_x;
    y = std::max(0, std::min(y, win_h - h)) + g_pic_y;
    g_piece_at[piece] = {x - g_pic_x, y - g_pic_y, w, h};
}

// A car seen from above: a rounded body, darker glass, its number in the middle.
void draw_car(Painter& p, float cx, float cy, float angle_deg, float len, float wid, u32 col, int number, bool me) {
    gp::GdipTranslateWorldTransform(p.g, cx, cy, 0);
    gp::GdipRotateWorldTransform(p.g, angle_deg, 0);
    p.fill_round(-wid / 2 - 1, -len / 2 - 1, wid + 2, len + 2, wid / 2.5f, 0x90000000);
    p.fill_round(-wid / 2, -len / 2, wid, len, wid / 2.8f, col);
    p.fill_round(-wid * 0.36f, -len * 0.26f, wid * 0.72f, len * 0.18f, wid * 0.15f, 0x60000000);
    gp::GdipResetWorldTransform(p.g);
    if (number > 0 && wid > 9 * p.u) {
        char n[8];
        snprintf(n, sizeof(n), "%d", number);
        p.text(n, cx - wid, cy - wid / 2, wid * 2, wid, wid * 0.62f / p.u, true, me ? 0xFF101418 : 0xFF0A0C10, 1);
    }
}

// The size unit of the GT4 HUD's boxes: its sizes are fractions of the picture's height at 100 %; here 80 % of it at the
// normal hud_scale (2), so k = 0.8 x the picture's height.
float unit_k(const Painter& p) { return p.u * 460.8f; }

// A label over a value, as the GT4 HUD's split times set them: the label in muted capitals, the value under it.
void label_value(Painter& p, float cx, float y, float h, float max_w, const std::string& label, const std::string& value, u32 col, float align = 0.5f) {
    p.tb(label, cx, y + h * 0.29f, max_w, std::min(h * 0.22f, p.fit(label, h * 0.22f, max_w)), K_MUTED, align);
    p.tb(value, cx, y + h * 0.64f, max_w, p.fit(value, h * 0.42f, max_w), col, align);
}

// Fuel: as the GT4 HUD's lap counter with its clock. FUEL and the litres left on the left with the tank's gauge under
// them, the laps the fuel lasts on the right with their unit in the accent under it.
Rect draw_fuel_gt4(Painter& p, int win_w, int win_h, int bottom) {
    const State& s = g_state;
    const float k = unit_k(p);
    int w = (int)(0.36f * k), h = (int)(0.085f * k), x = win_w - (int)(24 * p.u) - w, y = bottom - h;
    place(HUD_FUEL, w, h, win_w, win_h, x, y);
    p.clear({x - 8, y - 6, w + 16, h + 14});
    p.panel((float)x, (float)y, (float)w, (float)h, 0);
    const float pct = s.tank > 0 ? std::max(0.0f, std::min(1.0f, s.fuel / s.tank)) : 0;
    const bool low = plan_per_lap(s) > 0 && s.fuel < plan_per_lap(s) * 2;
    const float bh = (float)h, w1 = w * 0.6f, cy = y + bh * 0.44f;
    p.t("FUEL", x + w1 * 0.19f, cy, bh * 0.3f, K_MUTED);
    char a[32];
    snprintf(a, sizeof(a), "%.1f", s.fuel);
    const float num_r = x + w1 * 0.8f;
    p.t(a, num_r, cy, p.fit(a, bh * 0.6f, w1 * 0.44f), low ? K_RED : K_TEXT, 1);
    p.t("L", num_r + w1 * 0.025f, cy + bh * 0.08f, bh * 0.34f, K_MUTED, 0);
    // the gauge
    const float gx = x + w1 * 0.08f, gw = w1 * 0.86f, gh = std::max(2.0f, bh * 0.075f), gy = y + bh * 0.8f;
    p.bar(gx, gy, gw, gh, white(0.12f));
    if (pct > 0) p.bar(gx, gy, std::max(gh, gw * pct), gh, low ? K_RED : K_ACCENT);
    p.line(x + w1, y + bh * 0.22f, x + w1, y + bh * 0.78f, white(0.15f), std::max(1.0f, bh * 0.02f));
    const float cw = w - w1, cx = x + w1 + cw / 2;
    if (plan_per_lap(s) > 0) snprintf(a, sizeof(a), "%.1f", s.fuel / plan_per_lap(s));
    else snprintf(a, sizeof(a), "--");
    p.t(a, cx, y + bh * 0.42f, p.fit(a, bh * 0.56f, cw * 0.86f), low ? K_RED : K_TEXT);
    p.t("LAPS LEFT", cx, y + bh * 0.82f, p.fit("LAPS LEFT", bh * 0.2f, cw * 0.86f), K_ACCENT);
    return {x - 8, y - 6, w + 16, h + 14};
}

// The MFD: the page's name between arrows, its value large with its unit in the accent, a bar of steps for a setting,
// a dot for each page.
Rect draw_mfd_gt4(Painter& p, int win_w, int win_h, int bottom) {
    const State& s = g_state;
    const float k = unit_k(p);
    int page = g_page.load(std::memory_order_relaxed);
    if (!page_usable(page)) page = PAGE_FUEL;
    const PageInfo& info = PAGES[page];
    int w = (int)(0.36f * k), h = (int)(0.2f * k), x = win_w - (int)(24 * p.u) - w, y = bottom - h;
    place(HUD_MFD, w, h, win_w, win_h, x, y);
    p.clear({x - 8, y - 6, w + 16, h + 14});
    p.panel((float)x, (float)y, (float)w, (float)h, 0);
    const float bw = (float)w, bh = (float)h, cx = x + bw / 2;
    const float head = y + bh * 0.15f;
    p.t(info.title, cx, head, bh * 0.1f, K_TEXT);
    p.arrow(x + bw * 0.07f, head, bh * 0.035f, -1, K_MUTED);
    p.arrow(x + bw * 0.93f, head, bh * 0.035f, 1, K_MUTED);
    int usable = 0, at = 0;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (page_usable(i)) {
            if (i == page) at = usable;
            usable++;
        }
    const float dr = std::max(1.5f, bh * 0.016f), pitch = dr * 4.2f, dx = cx - (usable - 1) * pitch / 2;
    for (int i = 0; i < usable; i++) p.circle(dx + i * pitch, y + bh * 0.91f, i == at ? dr * 1.35f : dr, i == at ? K_ACCENT : white(0.25f));
    const float vy = y + bh * 0.41f, vs = bh * 0.3f, unit_y = y + bh * 0.6f, us = bh * 0.085f;
    char a[48];
    if (info.item) {
        const int cur = s.item[info.item], lo = s.item_min[info.item], hi = s.item_max[info.item];
        const char* unit = "LEVEL";
        if (info.item == RTA_ASM) snprintf(a, sizeof(a), "%s", cur ? "ON" : "OFF"), unit = "";
        else if (info.item == RTA_DIFF) snprintf(a, sizeof(a), "%d : %d", cur, 100 - cur), unit = "FRONT : REAR";
        else snprintf(a, sizeof(a), "%d", cur);
        p.t(a, cx, vy, p.fit(a, vs, bw * 0.8f), info.item == RTA_ASM && !cur ? K_MUTED : K_TEXT);
        if (info.item == RTA_ASM) {
            p.t("STABILITY", cx, unit_y, us, K_ACCENT);
        } else {
            // the steps, lit up to the value; the range's ends under them
            p.t(unit, cx, unit_y, us, K_ACCENT);
            const int steps = std::max(1, std::min(hi - lo, 20));
            const float sx = x + bw * 0.08f, sw = bw * 0.84f, gap = std::max(1.0f, bh * 0.012f), seg = (sw - gap * (steps - 1)) / steps;
            const float sy = y + bh * 0.69f, sh = std::max(3.0f, bh * 0.04f);
            for (int i = 0; i < steps; i++) {
                bool lit = hi > lo && lo + (i + 1) * (hi - lo) / steps <= cur;
                p.fill_round(sx + i * (seg + gap), sy, seg, sh, std::min(seg, sh) / 2, lit ? K_ACCENT : white(0.12f));
            }
            p.t(std::to_string(lo), sx, sy + sh + bh * 0.065f, us, K_MUTED, 0);
            p.t(std::to_string(hi), sx + sw, sy + sh + bh * 0.065f, us, K_MUTED, 1);
        }
    } else if (page == PAGE_FUEL) {
        // the rate right now (the last 400 m), green while under the average, red over it
        const bool per_lap = s.now_per_lap > 0;
        const float now = per_lap ? s.now_per_lap : s.now_per_100km, avg = plan_per_lap(s);
        if (now > 0) snprintf(a, sizeof(a), "%.2f", now);
        else snprintf(a, sizeof(a), "--");
        p.t(a, cx, vy, vs, per_lap && avg > 0 ? (now <= avg ? K_GREEN : K_RED) : K_TEXT);
        p.t(per_lap || now <= 0 ? "LITRES PER LAP NOW" : "LITRES PER 100 KM NOW", cx, unit_y, us, K_ACCENT);
        char b2[64];
        if (s.lap_proj > 0) snprintf(b2, sizeof(b2), "THIS LAP %.2f L  \xC2\xB7  PROJECTED %.2f L", s.lap_used, s.lap_proj);
        else snprintf(b2, sizeof(b2), "THIS LAP %.2f L", s.lap_used);
        p.t(b2, cx, y + bh * 0.73f, p.fit(b2, us, bw * 0.9f), K_TEXT);
        if (s.per_lap > 0) snprintf(a, sizeof(a), "AVERAGE %.2f L  \xC2\xB7  LAP %d / %d", s.per_lap, s.laps_done, s.laps_total);
        else snprintf(a, sizeof(a), "LAP %d / %d", s.laps_done, s.laps_total);
        p.t(a, cx, y + bh * 0.82f, p.fit(a, us, bw * 0.9f), K_MUTED);
    } else if (page == PAGE_FUELMAP) {
#if HUD_FUELMAP
        const int mp = gt6_fuelmap_get();
        snprintf(a, sizeof(a), "%d", mp);
        p.t(a, cx, vy, vs, K_TEXT);
        snprintf(a, sizeof(a), "POWER %d%%  \xC2\xB7  FUEL %d%%", (int)(gt6_fuelmap_power() * 100 + 0.5f), (int)(gt6_fuelmap_fuel() * 100 + 0.5f));
        p.t(a, cx, unit_y, p.fit(a, us, bw * 0.9f), K_ACCENT);
        const int steps = FUELMAP_MAX - FUELMAP_MIN + 1;
        const float sx = x + bw * 0.08f, sw = bw * 0.84f, gap = std::max(1.0f, bh * 0.012f), seg = (sw - gap * (steps - 1)) / steps;
        const float sy = y + bh * 0.69f, sh = std::max(3.0f, bh * 0.04f);
        for (int i = 0; i < steps; i++) p.fill_round(sx + i * (seg + gap), sy, seg, sh, std::min(seg, sh) / 2, FUELMAP_MIN + i <= mp ? K_ACCENT : white(0.12f));
        p.t("FULL POWER", sx, sy + sh + bh * 0.065f, us, K_MUTED, 0);
        p.t("MOST SAVING", sx + sw, sy + sh + bh * 0.065f, us, K_MUTED, 1);
#endif
    } else if (page == PAGE_LAPS) {
        const float lx = x + bw * 0.08f, rx = x + bw * 0.92f, ts = bh * 0.15f;
        p.t("LAST", lx, y + bh * 0.37f, us * 1.1f, K_MUTED, 0);
        p.t(fmt_time(s.lap_last), rx, y + bh * 0.37f, ts, K_TEXT, 1);
        p.t("BEST", lx, y + bh * 0.58f, us * 1.1f, K_MUTED, 0);
        p.t(fmt_time(s.lap_best), rx, y + bh * 0.58f, ts, s.lap_best > 0 ? K_GREEN : K_TEXT, 1);
        if (s.pos > 0) snprintf(a, sizeof(a), "P%d / %d    LAP %d", s.pos, s.cars, s.laps_done);
        else snprintf(a, sizeof(a), "LAP %d", s.laps_done);
        p.t(a, cx, y + bh * 0.77f, us, K_MUTED);
    } else if (page == PAGE_TYRES) {
        // the four tyres round the car, each in its temperature's colour (cold blue, working green, hot yellow, red)
        const float ty = y + bh * 0.52f;
        p.stroke_round(cx - bh * 0.07f, ty - bh * 0.19f, bh * 0.14f, bh * 0.38f, bh * 0.05f, white(0.15f), std::max(1.0f, bh * 0.012f));
        const float ox[4] = {-1, 1, -1, 1}, oy[4] = {-1, -1, 1, 1};
        for (int i = 0; i < 4; i++) {
            const float tc = s.tyres[i];
            const u32 col = tc < 50 ? K_CYAN : tc < 90 ? K_GREEN : tc < 110 ? K_YELLOW : K_RED;
            const float tx = cx + ox[i] * bh * 0.15f, tyy = ty + oy[i] * bh * 0.11f;
            p.bar(tx - bh * 0.03f, tyy - bh * 0.075f, bh * 0.06f, bh * 0.15f, col);
            snprintf(a, sizeof(a), "%d\xC2\xB0", (int)(tc + 0.5f));
            p.t(a, tx + ox[i] * bh * 0.07f, tyy, bh * 0.1f, K_TEXT, ox[i] < 0 ? 1 : 0);
        }
    }
    return {x - 8, y - 6, w + 16, h + 14};
}

// Proximity radar, as the GT4 HUD draws it (GT3's radar): a rounded box in the background colour with a light outline,
// rings at a third, two thirds and the edge (or squares), a cross, the metres at the rings, the cars as turned boxes,
// a bar at the box's side a car is alongside. Launcher options as on GT4's Radar page: shown always or only while a car
// is in range (fading out 2 s after the last one leaves), range and zoom steps, round or square, metres on the rings,
// car and background opacity, colours (other cars 0: each its own).
std::atomic<int> g_zoom_step{-1};  // the zoom button (R on the keyboard, or mfd_zoom) steps through hud_radar_zoom; -1 the start range
float radar_range() {
    const auto& z = g_settings.hud_radar_zoom;
    int i = g_zoom_step.load(std::memory_order_relaxed);
    static const float test = getenv("GT6_HUD_RADAR_RANGE") ? (float)atof(getenv("GT6_HUD_RADAR_RANGE")) : 0;  // (testing aid)
    if (test > 0) return test;
    return i >= 0 && i < (int)z.size() ? (float)z[i] : (float)std::max(5, g_settings.hud_radar_range);
}
Rect draw_radar_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    int me = -1;
    for (int i = 0; i < s.ncars; i++)
        if (s.car[i].valid && s.car[i].local) me = i;
    if (me < 0 || g_settings.hud_radar_show == 0) return {0, 0, 0, 0};
    const float u = p.u, k = unit_k(p);
    const State::Car& pl = s.car[me];
    const int size = (int)(0.24f * k * std::max(25, g_settings.hud_radar_size) / 100.0f);
    int x0 = win_w - (int)(24 * u) - size, y0 = win_h * 30 / 100;
    place(HUD_RADAR, size, size, win_w, win_h, x0, y0);
    p.clear({x0 - 2, y0 - 2, size + 4, size + 4});
    const float range = radar_range();
    const float fx = -sinf(pl.yaw), fz = -cosf(pl.yaw), rx = -fz, rz = fx;
    // "when cars are near": in while a car is within range, out 2 s after the last one leaves
    static u64 near_us;
    const u64 now = host_time_us();
    for (int i = 0; i < s.ncars; i++) {
        const State::Car& c = s.car[i];
        if (i == me || !c.valid) continue;
        float dx = c.x - pl.x, dz = c.z - pl.z;
        if (dx * dx + dz * dz < range * range) near_us = now;
    }
    float vis = 1;
    if (g_settings.hud_radar_show == 1) {
        float idle = (now - near_us) / 1e6f;
        vis = near_us ? std::max(0.0f, std::min(1.0f, 1 - (idle - 2) / 0.25f)) : 0;
        if (vis <= 0) return {x0 - 2, y0 - 2, size + 4, size + 4};  // (cleared, nothing drawn)
    }
    const unsigned* col = g_settings.hud_radar_colours;  // you, other, close, alongside, background
    const float car_a = g_settings.hud_radar_cars / 100.0f * vis, bg_a = (p.opacity >= 0 ? p.opacity : g_settings.hud_radar_bg) / 100.0f;
    const bool round = g_settings.hud_radar_square == 0;
    const float W = (float)size, R = W * 0.5f - W * 0.03f, ppm = R / std::max(range, 1.0f);
    const float cx = x0 + W / 2, cy = y0 + W / 2, corner = 0.12f * W / 2;
    gp::GdipSetClipRectI(p.g, x0 - 1, y0 - 1, size + 2, size + 2, 0);
    p.fill_round((float)x0, (float)y0, W, W, corner, with_alpha(0xFF000000 | col[4], bg_a * vis));
    const float line_a = std::max(bg_a, 0.45f) * vis;
    p.stroke_round(x0 + 0.5f, y0 + 0.5f, W - 1, W - 1, corner, white(0.35f * line_a), std::max(1.0f, W / 220));
    const float th = std::max(1.0f, W / 300), rings[3] = {1 / 3.0f, 2 / 3.0f, 1.0f};
    const u32 guide = white(0.18f * vis);
    if (round) {
        p.circle(cx, cy, R, white(0.03f * vis));
        for (float f : rings) p.ring(cx, cy, R * f, guide, th);
    } else {
        p.fill(cx - R, cy - R, 2 * R, 2 * R, white(0.03f * vis));
        for (float f : rings) p.stroke_round(cx - R * f, cy - R * f, 2 * R * f, 2 * R * f, 0, guide, th);
    }
    p.line(cx, cy - R, cx, cy + R, guide, th);
    p.line(cx - R, cy, cx + R, cy, guide, th);
    if (g_settings.hud_radar_labels && W >= 90) {
        const float fs = std::max(9.0f, W * 0.05f);
        for (float f : rings) p.t(std::to_string((int)(range * f + 0.5f)) + " m", cx + W * 0.02f, cy - f * R + fs * 0.62f, fs, with_alpha(K_MUTED, 0.85f * vis), 0);
    }
    // the cars: plain boxes 1.8 m by 4.2 m, turned as they point
    const float cw = std::max(3.0f, 1.8f * ppm), cl = std::max(6.0f, 4.2f * ppm);
    auto body = [&](float px, float py, float angle, u32 c) {
        gp::GdipTranslateWorldTransform(p.g, px, py, 0);
        gp::GdipRotateWorldTransform(p.g, angle, 0);
        p.fill(-cw / 2, -cl / 2, cw, cl, c);
        gp::GdipResetWorldTransform(p.g);
    };
    bool along_l = false, along_r = false;
    for (int i = 0; i < s.ncars; i++) {
        const State::Car& c = s.car[i];
        if (!c.valid || i == me) continue;
        float dx = c.x - pl.x, dz = c.z - pl.z, fwd = dx * fx + dz * fz, side = dx * rx + dz * rz, d = sqrtf(dx * dx + dz * dz);
        if (d > range * 1.1f) continue;
        bool alongside = fabsf(fwd) < 4.2f && fabsf(side) < 4.5f;
        if (alongside) (side < 0 ? along_l : along_r) = true;
        u32 cc = alongside || d < 6 ? 0xFF000000 | col[3] : d < 12 ? 0xFF000000 | col[2] : col[1] ? 0xFF000000 | col[1] : car_colour(i, false);
        body(cx + side * ppm, cy - fwd * ppm, (c.yaw - pl.yaw) * -57.29578f, with_alpha(cc, car_a));
    }
    body(cx, cy, 0, with_alpha(0xFF000000 | col[0], std::min(1.0f, car_a + 0.1f)));
    const float bw = W * 0.035f;
    if (along_l) p.bar(x0 + W * 0.012f, cy - W * 0.18f, bw, W * 0.36f, with_alpha(0xFF000000 | col[3], vis));
    if (along_r) p.bar(x0 + W - W * 0.012f - bw, cy - W * 0.18f, bw, W * 0.36f, with_alpha(0xFF000000 | col[3], vis));
    gp::GdipResetClip(p.g);
    // after a zoom: the new range for a moment, in a small pill under the centre
    static int last_step = -2;
    static u64 zoom_us;
    int step = g_zoom_step.load(std::memory_order_relaxed);
    if (step != last_step) {
        if (last_step != -2) zoom_us = now;
        last_step = step;
    }
    if (zoom_us && now - zoom_us < 1500000) {
        const std::string m = std::to_string((int)(range + 0.5f)) + " m";
        const float fs = std::max(10.0f, W * 0.08f), tw = p.width(m, fs);
        p.fill_round(cx - tw / 2 - fs * 0.6f, cy + R * 0.5f, tw + fs * 1.2f, fs * 1.6f, fs * 0.8f, 0xD9000000);
        p.t(m, cx, cy + R * 0.5f + fs * 0.8f, fs, K_TEXT);
    }
    (void)u;
    return {x0 - 2, y0 - 2, size + 4, size + 4};
}

// Track map, as the GT4 HUD draws it without the course's art (its "simple" map): the line the player has driven, light
// grey on a dark edge, in the panel; each car a dot in its colour with its place in it, the player gold and a little
// bigger, over the others. North is up. Until the player has driven a lap the line is the part driven so far.
Rect draw_map_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.path_n < 10) return {0, 0, 0, 0};
    const float k = unit_k(p);
    const int w = (int)(0.30f * k), h = (int)(0.215f * k);
    int x0 = (int)(24 * p.u), y0 = win_h - h - win_h * 12 / 100;  // above the game's tyre icons
    place(HUD_MAP, w, h, win_w, win_h, x0, y0);
    p.clear({x0 - 8, y0 - 6, w + 16, h + 14});
    p.panel((float)x0, (float)y0, (float)w, (float)h, 0);
    const float dot_r = std::max(4.0f, std::min(w, h) * 0.05f), pad = dot_r * 2.4f;
    float min_x = s.min_x, max_x = s.max_x, min_z = s.min_z, max_z = s.max_z;
    if (!s.path_closed)  // (cars off the part driven so far stay in the box)
        for (int i = 0; i < s.ncars; i++)
            if (s.car[i].valid) min_x = std::min(min_x, s.car[i].x), max_x = std::max(max_x, s.car[i].x), min_z = std::min(min_z, s.car[i].z), max_z = std::max(max_z, s.car[i].z);
    const float sx = std::max(max_x - min_x, 1.0f), sz = std::max(max_z - min_z, 1.0f);
    const float sc = std::min((w - 2 * pad) / sx, (h - 2 * pad) / sz), mx = (min_x + max_x) / 2, mz = (min_z + max_z) / 2;
    auto at = [&](float x, float z, float& px, float& py) {
        px = x0 + w / 2.0f + (x - mx) * sc;
        py = y0 + h / 2.0f + (z - mz) * sc;
    };
    gp::GdipResetPath(p.path);
    float px0, py0, px1, py1;
    at(s.path_x[0], s.path_z[0], px0, py0);
    for (int i = 1; i < s.path_n; i++) {
        at(s.path_x[i], s.path_z[i], px1, py1);
        gp::GdipAddPathLine(p.path, px0, py0, px1, py1);
        px0 = px1, py0 = py1;
    }
    if (s.path_closed && !s.path_open) gp::GdipClosePathFigure(p.path);
    const float lw = std::max(2.0f, h * 0.025f);
    gp::GdipSetPenLineJoin(p.pen, 2);
    gp::GdipSetPenLineCap197819(p.pen, 2, 2, 0);
    for (int pass = 0; pass < 2; pass++) {
        gp::GdipSetPenColor(p.pen, pass ? 0xFFC9D1DB : 0xCC000000);
        gp::GdipSetPenWidth(p.pen, pass ? lw : lw + 2);
        gp::GdipDrawPath(p.g, p.pen, p.path);
    }
    gp::GdipSetPenLineJoin(p.pen, 0);
    gp::GdipSetPenLineCap197819(p.pen, 0, 0, 0);
    // the cars, the leader last (on top), the player over all of them
    for (int pass = 0; pass < 2; pass++)
        for (int r = 31; r >= 0; r--)
            for (int i = 0; i < s.ncars; i++) {
            const State::Car& c = s.car[i];
            if (!c.valid || c.rank != r || c.local != (pass == 1)) continue;
            float px, py;
            at(c.x, c.z, px, py);
            p.dot(px, py, c.local ? dot_r * 1.2f : dot_r, car_colour(i, c.local), c.rank + 1);
        }
    return {x0 - 8, y0 - 6, w + 16, h + 14};
}

// Small flags for the tower, drawn from the two-letter codes the game gives each driver. Most flags are stripes or a
// Nordic cross; a few are drawn shape by shape. A code without a flag here gets a grey tag with the letters.
struct FlagDef {
    char code[3];
    u8 kind;  // 0 three across, 1 three down, 2 two across, 3 two down, 4 Nordic cross, 5 drawn
    u32 c[3];
};
const FlagDef FLAGS[] = {
    {"DE", 0, {0x000000, 0xDD0000, 0xFFCE00}}, {"NL", 0, {0xAE1C28, 0xFFFFFF, 0x21468B}}, {"AT", 0, {0xED2939, 0xFFFFFF, 0xED2939}},
    {"HU", 0, {0xCE2939, 0xFFFFFF, 0x477050}}, {"RU", 0, {0xFFFFFF, 0x0039A6, 0xD52B1E}}, {"BG", 0, {0xFFFFFF, 0x00966E, 0xD62612}},
    {"LU", 0, {0xED2939, 0xFFFFFF, 0x00A1DE}}, {"EE", 0, {0x0072CE, 0x000000, 0xFFFFFF}}, {"LT", 0, {0xFDB913, 0x006A44, 0xC1272D}},
    {"CO", 0, {0xFCD116, 0x003893, 0xCE1126}}, {"AR", 0, {0x74ACDF, 0xFFFFFF, 0x74ACDF}}, {"IN", 0, {0xFF9933, 0xFFFFFF, 0x138808}},
    {"ES", 0, {0xAA151B, 0xF1BF00, 0xAA151B}}, {"LV", 0, {0x9E3039, 0xFFFFFF, 0x9E3039}}, {"HR", 0, {0xFF0000, 0xFFFFFF, 0x171796}},
    {"RS", 0, {0xC6363C, 0x0C4076, 0xFFFFFF}}, {"SK", 0, {0xFFFFFF, 0x0B4EA2, 0xEE1C25}}, {"SI", 0, {0xFFFFFF, 0x005DA4, 0xED1C24}},
    {"FR", 1, {0x0055A4, 0xFFFFFF, 0xEF4135}}, {"IT", 1, {0x009246, 0xFFFFFF, 0xCE2B37}}, {"BE", 1, {0x000000, 0xFDDA24, 0xEF3340}},
    {"IE", 1, {0x169B62, 0xFFFFFF, 0xFF883E}}, {"RO", 1, {0x002B7F, 0xFCD116, 0xCE1126}}, {"MX", 1, {0x006847, 0xFFFFFF, 0xCE1126}},
    {"NG", 1, {0x008751, 0xFFFFFF, 0x008751}}, {"PE", 1, {0xD91023, 0xFFFFFF, 0xD91023}},
    {"PL", 2, {0xFFFFFF, 0xDC143C}}, {"UA", 2, {0x0057B7, 0xFFD700}}, {"ID", 2, {0xCE1126, 0xFFFFFF}}, {"MC", 2, {0xCE1126, 0xFFFFFF}},
    {"PT", 3, {0x006600, 0xFF0000}},
    {"SE", 4, {0x006AA7, 0xFECC00}}, {"FI", 4, {0xFFFFFF, 0x002F6C}}, {"DK", 4, {0xC8102E, 0xFFFFFF}}, {"NO", 4, {0xBA0C2F, 0xFFFFFF, 0x00205B}},
    {"IS", 4, {0x02529C, 0xFFFFFF, 0xDC1E35}},
    {"US", 5}, {"GB", 5}, {"UK", 5}, {"JP", 5}, {"CH", 5}, {"CA", 5}, {"AU", 5}, {"NZ", 5}, {"KR", 5}, {"CN", 5}, {"BR", 5},
    {"TR", 5}, {"CZ", 5}, {"CL", 5}, {"GR", 5}, {"ZA", 5}, {"TH", 5}, {"MY", 5},
};

// The Union Flag in the box (used on its own and in the corner of some others).
void union_flag(Painter& p, float x, float y, float w, float h) {
    gp::GdipSetClipRectI(p.g, (int)x, (int)y, (int)ceilf(w), (int)ceilf(h), 0);
    p.fill(x, y, w, h, 0xFF012169);
    p.line(x, y, x + w, y + h, 0xFFFFFFFF, h * 0.3f);
    p.line(x + w, y, x, y + h, 0xFFFFFFFF, h * 0.3f);
    p.line(x, y, x + w, y + h, 0xFFC8102E, h * 0.1f);
    p.line(x + w, y, x, y + h, 0xFFC8102E, h * 0.1f);
    p.fill(x + w / 2 - h * 0.17f, y, h * 0.34f, h, 0xFFFFFFFF);
    p.fill(x, y + h / 2 - h * 0.17f, w, h * 0.34f, 0xFFFFFFFF);
    p.fill(x + w / 2 - h * 0.1f, y, h * 0.2f, h, 0xFFC8102E);
    p.fill(x, y + h / 2 - h * 0.1f, w, h * 0.2f, 0xFFC8102E);
    gp::GdipResetClip(p.g);
}

void draw_flag(Painter& p, float x, float y, float w, float h, const char* code) {
    const FlagDef* f = nullptr;
    for (const FlagDef& d : FLAGS)
        if (code[0] == d.code[0] && code[1] == d.code[1]) f = &d;
    p.fill(x - 1, y - 1, w + 2, h + 2, 0x80000000);
    auto col = [](u32 rgb) { return 0xFF000000 | rgb; };
    if (!f) {
        p.fill(x, y, w, h, 0xFF3A4450);
        p.text(code, x - 4, y - 2, w + 8, h + 4, h * 0.62f / p.u, true, 0xFFE5ECF0, 1);
        return;
    }
    gp::GdipSetClipRectI(p.g, (int)x, (int)y, (int)ceilf(w), (int)ceilf(h), 0);
    const std::string c(code, 2);
    switch (f->kind) {
    case 0:
        for (int i = 0; i < 3; i++) p.fill(x, y + h * i / 3, w, h / 3 + 0.5f, col(f->c[i]));
        break;
    case 1:
        for (int i = 0; i < 3; i++) p.fill(x + w * i / 3, y, w / 3 + 0.5f, h, col(f->c[i]));
        break;
    case 2:
        for (int i = 0; i < 2; i++) p.fill(x, y + h * i / 2, w, h / 2 + 0.5f, col(f->c[i]));
        break;
    case 3:
        p.fill(x, y, w * 0.4f, h, col(f->c[0]));
        p.fill(x + w * 0.4f, y, w * 0.6f, h, col(f->c[1]));
        break;
    case 4: {  // the cross a little left of centre
        float cx = x + w * 0.36f, t = h * 0.28f, t2 = h * 0.12f;
        p.fill(x, y, w, h, col(f->c[0]));
        p.fill(cx - t / 2, y, t, h, col(f->c[1]));
        p.fill(x, y + h / 2 - t / 2, w, t, col(f->c[1]));
        if (f->c[2]) {
            p.fill(cx - t2 / 2, y, t2, h, col(f->c[2]));
            p.fill(x, y + h / 2 - t2 / 2, w, t2, col(f->c[2]));
        }
        break;
    }
    default:
        if (c == "US") {
            p.fill(x, y, w, h, 0xFFFFFFFF);
            for (int i = 0; i < 7; i++) p.fill(x, y + h * (2 * i) / 13, w, h / 13 + 0.3f, 0xFFB22234);
            p.fill(x, y, w * 0.4f, h * 7 / 13, 0xFF3C3B6E);
        } else if (c == "GB" || c == "UK") {
            union_flag(p, x, y, w, h);
        } else if (c == "JP") {
            p.fill(x, y, w, h, 0xFFFFFFFF);
            p.circle(x + w / 2, y + h / 2, h * 0.3f, 0xFFBC002D);
        } else if (c == "CH") {
            p.fill(x, y, w, h, 0xFFDA291C);
            p.fill(x + w / 2 - h * 0.09f, y + h * 0.2f, h * 0.18f, h * 0.6f, 0xFFFFFFFF);
            p.fill(x + w / 2 - h * 0.3f, y + h / 2 - h * 0.09f, h * 0.6f, h * 0.18f, 0xFFFFFFFF);
        } else if (c == "CA") {
            p.fill(x, y, w, h, 0xFFFFFFFF);
            p.fill(x, y, w / 4, h, 0xFFD52B1E);
            p.fill(x + w * 3 / 4, y, w / 4 + 0.5f, h, 0xFFD52B1E);
            p.fill(x + w / 2 - h * 0.16f, y + h * 0.28f, h * 0.32f, h * 0.42f, 0xFFD52B1E);
        } else if (c == "AU" || c == "NZ") {
            p.fill(x, y, w, h, c == "AU" ? 0xFF00008B : 0xFF00247D);
            union_flag(p, x, y, w / 2, h / 2);
            gp::GdipSetClipRectI(p.g, (int)x, (int)y, (int)ceilf(w), (int)ceilf(h), 0);
            u32 star = c == "AU" ? 0xFFFFFFFF : 0xFFCC142B;
            p.circle(x + w * 0.75f, y + h * 0.3f, h * 0.07f, star);
            p.circle(x + w * 0.68f, y + h * 0.62f, h * 0.07f, star);
            p.circle(x + w * 0.85f, y + h * 0.55f, h * 0.06f, star);
            p.circle(x + w * 0.76f, y + h * 0.82f, h * 0.07f, star);
            if (c == "AU") p.circle(x + w * 0.25f, y + h * 0.75f, h * 0.09f, star);
        } else if (c == "KR") {
            p.fill(x, y, w, h, 0xFFFFFFFF);
            p.circle(x + w / 2, y + h / 2, h * 0.26f, 0xFF003478);
            gp::GdipSetClipRectI(p.g, (int)x, (int)y, (int)ceilf(w), (int)(h / 2), 0);
            p.circle(x + w / 2, y + h / 2, h * 0.26f, 0xFFCD2E3A);
        } else if (c == "CN") {
            p.fill(x, y, w, h, 0xFFEE1C25);
            p.circle(x + w * 0.2f, y + h * 0.3f, h * 0.13f, 0xFFFFFF00);
        } else if (c == "BR") {
            p.fill(x, y, w, h, 0xFF009C3B);
            gp::GdipResetPath(p.path);
            gp::GdipAddPathLine(p.path, x + w * 0.1f, y + h / 2, x + w / 2, y + h * 0.12f);
            gp::GdipAddPathLine(p.path, x + w / 2, y + h * 0.12f, x + w * 0.9f, y + h / 2);
            gp::GdipAddPathLine(p.path, x + w * 0.9f, y + h / 2, x + w / 2, y + h * 0.88f);
            gp::GdipClosePathFigure(p.path);
            gp::GdipSetSolidFillColor(p.brush, 0xFFFFDF00);
            gp::GdipFillPath(p.g, p.brush, p.path);
            p.circle(x + w / 2, y + h / 2, h * 0.22f, 0xFF002776);
        } else if (c == "TR") {
            p.fill(x, y, w, h, 0xFFE30A17);
            p.circle(x + w * 0.4f, y + h / 2, h * 0.27f, 0xFFFFFFFF);
            p.circle(x + w * 0.45f, y + h / 2, h * 0.22f, 0xFFE30A17);
        } else if (c == "CZ" || c == "CL") {
            p.fill(x, y, w, h / 2, 0xFFFFFFFF);
            p.fill(x, y + h / 2, w, h / 2, c == "CZ" ? 0xFFD7141A : 0xFFD52B1E);
            if (c == "CZ") {
                gp::GdipResetPath(p.path);
                gp::GdipAddPathLine(p.path, x, y, x + w * 0.45f, y + h / 2);
                gp::GdipAddPathLine(p.path, x + w * 0.45f, y + h / 2, x, y + h);
                gp::GdipClosePathFigure(p.path);
                gp::GdipSetSolidFillColor(p.brush, 0xFF11457E);
                gp::GdipFillPath(p.g, p.brush, p.path);
            } else {
                p.fill(x, y, w / 3, h / 2, 0xFF0039A6);
                p.circle(x + w / 6, y + h / 4, h * 0.09f, 0xFFFFFFFF);
            }
        } else if (c == "GR") {
            for (int i = 0; i < 9; i++) p.fill(x, y + h * i / 9, w, h / 9 + 0.3f, i % 2 ? 0xFFFFFFFF : 0xFF0D5EAF);
            p.fill(x, y, w * 0.38f, h * 5 / 9, 0xFF0D5EAF);
            p.fill(x + w * 0.15f, y, w * 0.08f, h * 5 / 9, 0xFFFFFFFF);
            p.fill(x, y + h * 2 / 9, w * 0.38f, h / 9, 0xFFFFFFFF);
        } else if (c == "ZA") {
            p.fill(x, y, w, h / 2, 0xFFE03C31);
            p.fill(x, y + h / 2, w, h / 2, 0xFF001489);
            p.fill(x, y + h * 0.36f, w, h * 0.28f, 0xFFFFFFFF);
            p.fill(x, y + h * 0.42f, w, h * 0.16f, 0xFF007749);
            gp::GdipResetPath(p.path);
            gp::GdipAddPathLine(p.path, x, y + h * 0.15f, x + w * 0.35f, y + h / 2);
            gp::GdipAddPathLine(p.path, x + w * 0.35f, y + h / 2, x, y + h * 0.85f);
            gp::GdipClosePathFigure(p.path);
            gp::GdipSetSolidFillColor(p.brush, 0xFF000000);
            gp::GdipFillPath(p.g, p.brush, p.path);
        } else if (c == "TH") {
            const u32 s5[5] = {0xFFA51931, 0xFFF4F5F8, 0xFF2D2A4A, 0xFFF4F5F8, 0xFFA51931};
            const float hh[5] = {1, 1, 2, 1, 1};
            float yy = y;
            for (int i = 0; i < 5; i++) {
                p.fill(x, yy, w, h * hh[i] / 6 + 0.3f, s5[i]);
                yy += h * hh[i] / 6;
            }
        } else if (c == "MY") {
            for (int i = 0; i < 14; i++) p.fill(x, y + h * i / 14, w, h / 14 + 0.3f, i % 2 ? 0xFFFFFFFF : 0xFFCC0001);
            p.fill(x, y, w / 2, h * 8 / 14, 0xFF010066);
            p.circle(x + w * 0.2f, y + h * 0.29f, h * 0.16f, 0xFFFFCC00);
        }
        break;
    }
    gp::GdipResetClip(p.g);
}

// Timing tower, as the GT4 port's HUD with a more modern finish: a spaced header, each car's numbered dot in its colour,
// its flag and name, the columns chosen in the launcher, hairlines between rows, the player's row lit gold from a gold
// bar on its left. Rivals from the AI roster have a star and their name in lilac. Gaps and intervals are measured at
// the line (when each car starts a lap), so they change once a lap.
std::string fmt_gap(int ms) {
    char s[16];
    if (ms < 60000) snprintf(s, sizeof(s), "+%d.%03d", ms / 1000, ms % 1000);
    else snprintf(s, sizeof(s), "+%d:%02d.%d", ms / 60000, ms / 1000 % 60, ms % 1000 / 100);
    return s;
}
// How far car a is behind car b at the line, as text: "+1.234", "+1 LAP", or "" while there is nothing to measure.
std::string behind(const State& s, int a, int b) {
    const State::Car &ka = s.car[a], &kb = s.car[b];
    int lap = ka.lap;
    if (lap < 2 || lap >= 64) return "";
    int ta = s.lap_start[a][lap], tb = s.lap_start[b][lap];
    if (!ta || !tb) return "";
    int down = 0;  // b's later lap starts before a started this one
    for (int l = lap + 1; l < 64 && l <= kb.lap; l++)
        if (s.lap_start[b][l] && s.lap_start[b][l] <= ta) down++;
    if (down) return "+" + std::to_string(down) + (down == 1 ? " LAP" : " LAPS");
    return fmt_gap(std::max(0, ta - tb));
}
// A short name: the first three letters of the surname, in capitals.
std::string short_name(const char* name) {
    const char* q = strrchr(name, ' ');
    q = q ? q + 1 : name;
    std::string r;
    for (; *q && r.size() < 3; q++) r += *q >= 'a' && *q <= 'z' ? *q - 32 : *q;
    return r;
}
Rect draw_tower_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    int order[32], n = 0;
    for (int r = 0; r < 32; r++)
        for (int i = 0; i < s.ncars; i++)
            if (s.car[i].valid && s.car[i].rank == r) order[n++] = i;
    if (!n) return {0, 0, 0, 0};
    // which rows: all of them, or as many as hud_tower_rows with the player kept in view (the leader stays at the top)
    int rows = g_settings.hud_tower_rows > 0 ? std::min(g_settings.hud_tower_rows, n) : n, me = 0;
    for (int j = 0; j < n; j++)
        if (s.car[order[j]].local) me = j;
    int first = std::max(0, std::min(me - rows / 2, n - rows));
    int shown[32], m = 0;
    if (first > 0 && rows >= 3) {
        shown[m++] = 0;
        first = std::max(1, std::min(me - (rows - 1) / 2, n - (rows - 1)));
        for (int j = first; j < first + rows - 1; j++) shown[m++] = j;
    } else {
        for (int j = first; j < first + rows; j++) shown[m++] = j;
    }
    const char* cols = g_settings.hud_tower_cols.c_str();
    bool want[4] = {strstr(cols, "gap") != nullptr, strstr(cols, "int") != nullptr, strstr(cols, "best") != nullptr, strstr(cols, "last") != nullptr};
    static const char* const heads[4] = {"GAP", "INT", "BEST", "LAST"};
    static const float col_w[4] = {0.115f, 0.115f, 0.135f, 0.135f};
    const bool flags = g_settings.hud_tower_flags, shortn = g_settings.hud_tower_name == 1, carn = g_settings.hud_tower_name == 2;
    // the GT4 HUD's tower: its sizes, with a flag column added
    const float k = unit_k(p), rh = 0.05f * k, head = 0.03f * k, pad = 0.012f * k, D = 0.055f * k;
    const float name_w = (shortn ? 0.075f : carn ? 0.25f : 0.20f) * k, fh = rh * 0.36f, fw = fh * 1.5f, flag_w = flags ? fw + D * 0.2f : 0;
    float wf = pad * 2 + D + flag_w + name_w;
    for (int c = 0; c < 4; c++)
        if (want[c]) wf += col_w[c] * k;
    const int w = (int)wf, h = (int)(head + rh * m);
    int x0 = win_w * 2 / 100, y0 = win_h * 25 / 100;  // under the game's position and lap
    place(HUD_TOWER, w, h, win_w, win_h, x0, y0);
    p.clear({x0 - 8, y0 - 6, w + 16, h + 14});
    p.panel((float)x0, (float)y0, (float)w, (float)h, 0);
    const float fs = rh * 0.5f, hs = std::min(head * 0.66f, rh * 0.4f), xl = x0 + pad;
    const float badge_w = std::min(rh * 0.78f, D * 0.58f), badge_x = xl + D * 0.02f, name_x = xl + D * 1.12f + flag_w;
    float col_right[4] = {};
    float cx = xl + D + flag_w + name_w;
    for (int c = 0; c < 4; c++)
        if (want[c]) cx += col_w[c] * k, col_right[c] = cx - pad * 0.3f;
    const float head_y = y0 + head * 0.55f;
    p.t("POS", badge_x + badge_w / 2, head_y, p.fit("POS", hs, D * 0.9f), K_MUTED);
    for (int c = 0; c < 4; c++)
        if (want[c]) p.t(heads[c], col_right[c], head_y, hs, K_MUTED, 1);
    int fastest = -1;  // the fastest lap of anyone, shown in purple
    for (int j = 0; j < n; j++)
        if (s.car[order[j]].best_ms > 0 && s.car[order[j]].best_ms < 36000000 && (fastest < 0 || s.car[order[j]].best_ms < s.car[order[fastest]].best_ms)) fastest = j;
    for (int r = 0; r < m; r++) {
        const int j = shown[r], i = order[j];
        const State::Car& c = s.car[i];
        const float y = y0 + head + rh * r, mid = y + rh / 2;
        if (c.local) p.fill_round(x0 + pad * 0.35f, y + rh * 0.06f, w - pad * 0.7f, rh * 0.88f, 0.3f * rh * 0.88f / 2, with_alpha(K_ME, 0.22f));
        // the place on a light badge (gold for the leader), the car's colour in a dot beside it
        const float bh = rh * 0.72f;
        p.fill_round(badge_x, y + rh * 0.14f, badge_w, bh, 0.25f * std::min(badge_w, bh) / 2, j == 0 ? K_ACCENT : K_BADGE);
        const std::string place_s = std::to_string(j + 1);
        p.t(place_s, badge_x + badge_w / 2, mid, p.fit(place_s, rh * 0.56f, badge_w * 0.9f), K_INK);
        const float dr = std::min(rh * 0.16f, D * 0.14f);
        p.circle(xl + D * 0.84f, mid, dr + 1, 0x80000000);
        p.circle(xl + D * 0.84f, mid, dr, car_colour(i, c.local));
        if (flags && c.country[0]) {
            draw_flag(p, xl + D * 1.12f, mid - fh / 2, fw, fh, c.country);

        }
        std::string name = carn && c.car[0] ? std::string(c.car) : c.name[0] ? (shortn ? short_name(c.name) : std::string(c.name)) : c.local ? "You" : "";
        if (c.rival) name = "\xE2\x98\x85 " + name;
        p.tb(name, name_x, mid, name_w - D * 0.1f - pad * 0.5f, fs, c.local ? K_ME : c.rival ? C_RIVAL : K_TEXT, 0);
        for (int col = 0; col < 4; col++) {
            if (!want[col]) continue;
            std::string v;
            u32 vc = K_TEXT;
            if (col == 0) v = j == 0 ? "LEAD" : behind(s, i, order[0]), vc = j == 0 ? K_ACCENT : K_TEXT;
            else if (col == 1) v = j == 0 ? "" : behind(s, i, order[j - 1]);
            else if (col == 2) {
                v = c.best_ms > 0 && c.best_ms < 36000000 ? fmt_time((float)c.best_ms) : "";
                if (j == fastest) vc = K_PURPLE;
            } else v = c.last_ms > 0 && c.last_ms < 36000000 ? fmt_time((float)c.last_ms) : "";
            if (v.empty()) v = col >= 2 ? "-:--.---" : "--", vc = K_MUTED;
            p.t(v, col_right[col], mid, p.fit(v, fs, col_w[col] * k - pad * 0.4f), vc, 1);
        }
    }
    return {x0 - 8, y0 - 6, w + 16, h + 14};
}

// Small pieces in the same style: race time, clock, rain, tyres, headlights. Each is a label in spaced capitals over its
// value; the defaults sit near the game's own piece of the same kind, which the launcher can hide.
Rect small_panel(Painter& p, int piece, int w, int h, int x, int y, int win_w, int win_h) {
    place(piece, w, h, win_w, win_h, x, y);
    p.clear({x - 8, y - 6, w + 16, h + 14});
    p.panel((float)x, (float)y, (float)w, (float)h, 0);
    return {x, y, w, h};
}

// The in-game settings panel (core/live_settings.cpp): a list at the left of the picture, the chosen row lit, its value
// between arrows.
Rect draw_live_menu(Painter& p, const LiveMenuView& v, int pic_w, int pic_h) {
    const int n = (int)v.rows.size();
    // sizes in units, shrunk to fit the picture's height
    float k = 1.0f;
    const float need = (34 + n * 19 + 40) * p.u;
    if (need > pic_h * 0.92f) k = pic_h * 0.92f / need;
    const float u = p.u * k, row = 19 * u, title = 34 * u, foot = 40 * u;
    const float w = std::min(330 * u, pic_w - 32.0f), h = title + n * row + foot;
    const float x = g_pic_x + std::max(16.0f, 40 * u), y = g_pic_y + (pic_h - h) / 2;
    const Rect r{(int)(x - 8 * u), (int)(y - 6 * u), (int)(w + 16 * u), (int)(h + 14 * u)};  // (with the panel's shadow)
    p.clear(r);
    p.panel(x, y, w, h, title - 4 * u);
    p.text(spaced("GRAPHICS").c_str(), x + 14 * u, y + 6 * u, w * 0.5f, title - 12 * u, 9 * k, true, C_TEXT, 0);
    p.text("F1 / L3+R3 to close", x + w * 0.45f, y + 6 * u, w * 0.55f - 14 * u, title - 12 * u, 7 * k, false, C_DIM, 2);
    for (int i = 0; i < n; i++) {
        const LiveMenuRow& rw = v.rows[i];
        const float ry = y + title + i * row;
        const bool sel = i == v.selected;
        if (sel) p.fill_round(x + 6 * u, ry + 1 * u, w - 12 * u, row - 2 * u, 5 * u, 0x40F2B33D);
        p.text(rw.label.c_str(), x + 14 * u, ry, w * 0.5f, row, 8.5f * k, sel, sel ? C_TEXT : 0xD8E5ECF0, 0);
        const float vx = x + w * 0.5f, vw = w * 0.5f - 14 * u;
        if (sel) {
            p.text("\xE2\x80\xB9", vx, ry, 12 * u, row, 10 * k, true, rw.first ? C_FAINT : C_ACCENT, 0);
            p.text("\xE2\x80\xBA", vx + vw - 12 * u, ry, 12 * u, row, 10 * k, true, rw.last ? C_FAINT : C_ACCENT, 2);
        }
        p.text(rw.value.c_str(), vx + 12 * u, ry, vw - 24 * u, row, 8.5f * k, sel, sel ? C_ACCENT : C_DIM, 1);
    }
    const float fy = y + title + n * row + 4 * u;
    p.line(x + 10 * u, fy, x + w - 10 * u, fy, 0x14FFFFFF, 1);
    p.text(v.status.c_str(), x + 14 * u, fy + 2 * u, w - 28 * u, 16 * u, 7 * k, false, C_TEXT, 0);
    p.text("Resolution, anti-aliasing and screen shape need a restart.", x + 14 * u, fy + 17 * u, w - 28 * u, 16 * u, 6.5f * k, false, C_DIM, 0);
    return r;
}

// Race time: the total and the lap, each a label over its value as the GT4 HUD's split times.
Rect draw_time_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    const float k = unit_k(p);
    const int w = (int)(0.30f * k), h = (int)(0.075f * k);
    Rect r = small_panel(p, HUD_TIME, w, h, win_w - (int)(24 * p.u) - w, (int)(20 * p.u), win_w, win_h);
    const float margin = w * 0.035f, pitch = (w - margin * 2) / 2;
    label_value(p, r.x + margin + pitch * 0.5f, (float)r.y, (float)h, pitch * 0.9f, "TOTAL", s.total_ms > 0 ? fmt_time((float)s.total_ms) : "-:--.---", K_TEXT);
    p.line(r.x + w * 0.5f, r.y + h * 0.22f, r.x + w * 0.5f, r.y + h * 0.78f, white(0.15f), std::max(1.0f, h * 0.02f));
    label_value(p, r.x + margin + pitch * 1.5f, (float)r.y, (float)h, pitch * 0.9f, "LAP", s.lap_ms > 0 ? fmt_time((float)s.lap_ms) : "-:--.---", K_TEXT);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

// The default places of the clock, rain and lights: a row under the game's position and lap.
float small_w(const Painter& p, int piece) { return unit_k(p) * (piece == HUD_CLOCK ? 0.13f : piece == HUD_RAIN ? 0.1f : 0.11f); }
int small_x(const Painter& p, int piece, int win_w) {
    float x = win_w * 0.02f, gap = unit_k(p) * 0.01f;
    if (piece != HUD_CLOCK) x += small_w(p, HUD_CLOCK) + gap;
    if (piece == HUD_LIGHTS) x += small_w(p, HUD_RAIN) + gap;
    return (int)x;
}

Rect draw_clock_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    int sec = s.tod_sec;
    if (g_settings.hud_clock_pc) {  // the PC's own clock
        SYSTEMTIME st;
        GetLocalTime(&st);
        sec = st.wHour * 3600 + st.wMinute * 60 + st.wSecond;
    }
    if (sec < 0) return {0, 0, 0, 0};
    const float k = unit_k(p);
    const int w = (int)small_w(p, HUD_CLOCK), h = (int)(0.075f * k);
    Rect r = small_panel(p, HUD_CLOCK, w, h, small_x(p, HUD_CLOCK, win_w), win_h * 17 / 100, win_w, win_h);
    int hh = sec / 3600, mm = sec / 60 % 60;
    char v[16];
    if (g_settings.hud_clock_24h) snprintf(v, sizeof(v), "%02d:%02d", hh, mm);
    else snprintf(v, sizeof(v), "%d:%02d %s", hh % 12 ? hh % 12 : 12, mm, hh < 12 ? "AM" : "PM");
    label_value(p, r.x + w / 2.0f, (float)r.y, (float)h, w * 0.84f, g_settings.hud_clock_pc ? "CLOCK" : "TIME OF DAY", v, K_TEXT);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

Rect draw_rain_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.rain < 0) return {0, 0, 0, 0};
    const float k = unit_k(p);
    const int w = (int)small_w(p, HUD_RAIN), h = (int)(0.075f * k);
    Rect r = small_panel(p, HUD_RAIN, w, h, small_x(p, HUD_RAIN, win_w), win_h * 17 / 100, win_w, win_h);
    const int pct = (int)(std::max(0.0f, std::min(1.0f, s.rain)) * 100 + 0.5f);
    label_value(p, r.x + w / 2.0f, (float)r.y, (float)h, w * 0.84f, "RAIN", std::to_string(pct) + "%", pct > 0 ? K_CYAN : K_TEXT);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

// The tyres piece's contents, the same in every style (hud_tyres_show picks the lines: temp, wear, load, slip): each
// tyre a rounded bar filled to the tread left (wear) in its temperature's colour (temp: cold blue, working green, hot
// yellow, too hot red) round a faint outline of the car, and beside it the chosen numbers: the temperature, the tread
// left, the tyre's load against the four's average (a bar, 100 % even), and its slip (a bar, red past 0.1).
int tyre_bits() {
    const std::string& v = g_settings.hud_tyres_show;
    int b = 0;
    if (v.find("temp") != std::string::npos) b |= 1;
    if (v.find("wear") != std::string::npos) b |= 2;
    if (v.find("load") != std::string::npos) b |= 4;
    if (v.find("slip") != std::string::npos) b |= 8;
    return b;
}
Rect draw_tyres_any(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.tyre_temp[0] < 0) return {0, 0, 0, 0};
    const bool gt4 = p.look == 2;
    const float u = p.u, k = unit_k(p);
    const int bits = tyre_bits(), lines = (bits & 1) + (bits >> 1 & 1) + (bits >> 2 & 1) + (bits >> 3 & 1);
    // a card per tyre, front ones on top: its name, a tyre filled to the tread left in its temperature's colour, and a
    // named row for each chosen reading
    const float pad = 8 * u, gap = 6 * u, top = 18 * u, head = 13 * u, lh = 13 * u, tw = 9 * u;
    const float card_w = lines ? 96 * u : 34 * u, card_h = head + std::max(26 * u, lines * lh) + 6 * u;
    const int w = (int)(pad * 2 + card_w * 2 + gap), h = (int)(top + card_h * 2 + gap + pad);
    const int def_x = gt4 ? (int)(24 * p.base_u) + (int)(0.30f * k) + (int)(0.01f * k) : (int)(24 * p.base_u) + (int)(208 * p.base_u);  // right of the map
    Rect r = small_panel(p, HUD_TYRES, w, h, def_x, win_h - h - win_h * 12 / 100, win_w, win_h);
    const u32 text_col = gt4 ? K_TEXT : C_TEXT, dim = gt4 ? K_MUTED : C_DIM;
    const u32 c_cold = gt4 ? K_CYAN : 0xFF4F8BD6, c_ok = gt4 ? K_GREEN : C_GOOD, c_hot = gt4 ? K_YELLOW : 0xFFF7D64A, c_bad = gt4 ? K_RED : C_WARN;
    if (gt4) p.t("TYRES", r.x + w / 2.0f, r.y + top * 0.55f, 9 * u, dim);
    else p.text(spaced("TYRES").c_str(), r.x + 9 * u, r.y + 4 * u, w - 18 * u, 12 * u, 7, true, dim, 0);
    float avg_load = 0;
    for (int i = 0; i < 4; i++) avg_load += std::max(0.0f, s.tyre_load[i]) / 4;
    static const char* const names[4] = {"FL", "FR", "RL", "RR"};
    const float fs = 9 * u, ls = 7.5f * u;
    for (int i = 0; i < 4; i++) {
        const float cx0 = r.x + pad + (i % 2) * (card_w + gap), cy0 = r.y + top + (i / 2) * (card_h + gap);
        p.fill_round(cx0, cy0, card_w, card_h, 5 * u, gt4 ? white(0.06f) : 0x14FFFFFF);
        const float tc = s.tyre_temp[i], tread = 1 - std::max(0.0f, std::min(1.0f, s.tyre_wear[i]));
        const u32 heat = !(bits & 1) ? white(0.7f) : tc < 50 ? c_cold : tc < 90 ? c_ok : tc < 110 ? c_hot : c_bad;
        // the tyre, under its name
        const float tx = cx0 + 6 * u, th = card_h - head - 6 * u, ty = cy0 + head;
        p.t(names[i], tx + tw / 2, cy0 + head * 0.55f, ls, dim);
        p.fill_round(tx, ty, tw, th, tw / 2.5f, gt4 ? white(0.12f) : 0x30FFFFFF);
        const float fill = bits & 2 ? tread : 1;
        if (fill > 0.01f) p.fill_round(tx, ty + th - std::max(tw * 0.8f, th * fill), tw, std::max(tw * 0.8f, th * fill), tw / 2.5f, heat);
        // the readings: name on the left, value on the right
        const float lx = tx + tw + 6 * u, rx = cx0 + card_w - 6 * u;
        float ly = cy0 + head * 0.55f + (lines > 1 ? 0 : (card_h - head) / 2 - 2 * u);
        char n[16];
        auto row = [&](const char* label) {
            p.t(label, lx, ly, ls, dim, 0);
        };
        if (bits & 1) {
            row("TEMP");
            snprintf(n, sizeof(n), "%d\xC2\xB0" "C", (int)(tc + 0.5f));
            p.t(n, rx, ly, fs, heat, 1);
            ly += lh;
        }
        if (bits & 2) {
            row("TREAD");
            snprintf(n, sizeof(n), "%d%%", (int)(tread * 100 + 0.5f));
            p.t(n, rx, ly, fs, tread < 0.3f ? c_bad : text_col, 1);
            ly += lh;
        }
        if (bits & 4) {
            row("LOAD");
            const float rel = avg_load > 0.01f ? s.tyre_load[i] / avg_load : 0;
            snprintf(n, sizeof(n), "%d%%", (int)(rel * 100 + 0.5f));
            p.t(n, rx, ly, fs, text_col, 1);
            ly += lh;
        }
        if (bits & 8) {
            row("SLIP");
            const float sl = fabsf(s.tyre_slip[i]);
            const float bw = 26 * u, bh2 = 4 * u, bx = rx - bw;
            p.fill_round(bx, ly - bh2 / 2, bw, bh2, bh2 / 2, gt4 ? white(0.12f) : 0x26FFFFFF);
            const float f = std::max(0.0f, std::min(1.0f, sl / 0.2f)) * bw;
            if (f > 0.5f) p.fill_round(bx, ly - bh2 / 2, f, bh2, bh2 / 2, sl < 0.05f ? c_ok : sl < 0.1f ? c_hot : c_bad);
            ly += lh;
        }
    }
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}// Tyres: each tyre a rounded bar (the GT4 HUD's pedal bars) filled to the tread left, in its temperature's colour (cold
// blue, working green, hot yellow, too hot red), the temperature beside it, round a faint outline of the car.
Rect draw_tyres_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.tyre_temp[0] < 0) return {0, 0, 0, 0};
    const float k = unit_k(p);
    const int w = (int)(0.15f * k), h = (int)(0.16f * k);
    const int def_x = (int)(24 * p.u) + (int)(0.30f * k) + (int)(0.01f * k);  // right of the map
    Rect r = small_panel(p, HUD_TYRES, w, h, def_x, win_h - h - win_h * 12 / 100, win_w, win_h);
    const float bh = (float)h, cx = r.x + w / 2.0f, cy = r.y + bh * 0.58f;
    p.t("TYRES", cx, r.y + bh * 0.13f, bh * 0.1f, K_MUTED);
    p.stroke_round(cx - bh * 0.075f, cy - bh * 0.3f, bh * 0.15f, bh * 0.6f, bh * 0.06f, white(0.15f), std::max(1.0f, bh * 0.012f));
    const float ox[4] = {-1, 1, -1, 1}, oy[4] = {-1, -1, 1, 1};
    const float tw = bh * 0.07f, th = bh * 0.22f;
    for (int i = 0; i < 4; i++) {
        const float left = 1 - std::max(0.0f, std::min(1.0f, s.tyre_wear[i]));
        const float tc = s.tyre_temp[i];
        const u32 col = tc < 50 ? K_CYAN : tc < 90 ? K_GREEN : tc < 110 ? K_YELLOW : K_RED;
        const float tx = cx + ox[i] * bh * 0.14f, ty = cy + oy[i] * bh * 0.17f;
        p.bar(tx - tw / 2, ty - th / 2, tw, th, white(0.12f));
        if (left > 0.01f) p.bar(tx - tw / 2, ty + th / 2 - std::max(tw, th * left), tw, std::max(tw, th * left), col);
        char n[8];
        snprintf(n, sizeof(n), "%d\xC2\xB0", (int)(tc + 0.5f));
        p.t(n, tx + ox[i] * bh * 0.08f, ty, bh * 0.1f, K_TEXT, ox[i] < 0 ? 1 : 0);
    }
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

Rect draw_lights_gt4(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (!s.lights_known) return {0, 0, 0, 0};
    const float k = unit_k(p);
    const int w = (int)small_w(p, HUD_LIGHTS), h = (int)(0.075f * k);
    Rect r = small_panel(p, HUD_LIGHTS, w, h, small_x(p, HUD_LIGHTS, win_w), win_h * 17 / 100, win_w, win_h);
    label_value(p, r.x + w / 2.0f, (float)r.y, (float)h, w * 0.84f, "LIGHTS", !s.lights_on ? "OFF" : s.high_beam ? "HIGH" : "LOW",
                !s.lights_on ? K_MUTED : s.high_beam ? K_BLUE : K_GREEN);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

// ---- the Modern style (the overlay's look before the GT4 style)
Rect draw_fuel_modern(Painter& p, int win_w, int win_h, int bottom) {
    const State& s = g_state;
    const float u = p.u;
    int w = (int)(232 * u), h = (int)(58 * u), x = win_w - (int)(24 * u) - w, y = bottom - h;
    place(HUD_FUEL, w, h, win_w, win_h, x, y);
    p.clear({x - 8, y - 6, w + 16, h + 14});
    p.panel((float)x, (float)y, (float)w, (float)h, 0);
    float pct = s.tank > 0 ? std::max(0.0f, std::min(1.0f, s.fuel / s.tank)) : 0;
    bool low = plan_per_lap(s) > 0 && s.fuel < plan_per_lap(s) * 2;
    char a[48];
    p.text(spaced("FUEL").c_str(), x + 12 * u, y + 7 * u, 80 * u, 14 * u, 8.5f, true, C_DIM);
    snprintf(a, sizeof(a), "%.1f L", s.fuel);
    p.text(a, x + 12 * u, y + 18 * u, 120 * u, 24 * u, 20, true, low ? C_WARN : C_TEXT);
    snprintf(a, sizeof(a), "%d%%", (int)(pct * 100 + 0.5f));
    p.text(a, x + w - 92 * u, y + 7 * u, 80 * u, 14 * u, 11, true, C_DIM, 2);
    if (plan_per_lap(s) > 0) snprintf(a, sizeof(a), "%.2f L/LAP   %.1f LAPS", plan_per_lap(s), s.fuel / plan_per_lap(s));
    else snprintf(a, sizeof(a), "-- L/LAP   -- LAPS");
    p.text(a, x + w - 132 * u, y + 22 * u, 120 * u, 18 * u, 10.5f, false, C_TEXT, 2);
    // the gauge along the bottom
    float bx = x + 12 * u, bw = w - 24 * u, by = y + h - 11 * u;
    p.fill_round(bx, by, bw, 4 * u, 2 * u, C_BAR_OFF);
    if (pct > 0) p.fill_round(bx, by, std::max(4 * u, bw * pct), 4 * u, 2 * u, low ? C_WARN : C_ACCENT);
    return {x - 8, y - 6, w + 16, h + 14};
}

Rect draw_mfd_modern(Painter& p, int win_w, int win_h, int bottom) {
    const State& s = g_state;
    const float u = p.u;
    int page = g_page.load(std::memory_order_relaxed);
    if (!page_usable(page)) page = PAGE_FUEL;
    const PageInfo& info = PAGES[page];
    int w = (int)(232 * u), h = (int)(124 * u), x = win_w - (int)(24 * u) - w, y = bottom - h;
    place(HUD_MFD, w, h, win_w, win_h, x, y);
    p.clear({x - 8, y - 6, w + 16, h + 14});
    const float th = 26 * u;
    p.panel((float)x, (float)y, (float)w, (float)h, th);
    // title with the arrows, and a dot for each page that can be shown
    p.text(spaced(info.title).c_str(), (float)x, (float)y, (float)w, th, 10, true, C_TEXT, 1);
    p.text("\xE2\x97\x80", x + 8 * u, (float)y, 20 * u, th, 10, false, C_DIM, 0);
    p.text("\xE2\x96\xB6", x + w - 28 * u, (float)y, 20 * u, th, 10, false, C_DIM, 2);
    int usable = 0, at = 0;
    for (int i = 0; i < PAGE_COUNT; i++)
        if (page_usable(i)) {
            if (i == page) at = usable;
            usable++;
        }
    float dx = x + w / 2.0f - (usable - 1) * 4.5f * u;
    for (int i = 0; i < usable; i++) p.circle(dx + i * 9 * u, y + h - 8 * u, (i == at ? 2.2f : 1.6f) * u, i == at ? C_ACCENT : C_BAR_OFF);
    const float vy = y + th + 6 * u;
    char a[48], b[64];
    if (info.item) {
        int cur = s.item[info.item], lo = s.item_min[info.item], hi = s.item_max[info.item];
        if (info.item == RTA_ASM) snprintf(a, sizeof(a), "%s", cur ? "ON" : "OFF");
        else if (info.item == RTA_DIFF) snprintf(a, sizeof(a), "%d : %d", cur, 100 - cur);
        else snprintf(a, sizeof(a), "%d", cur);
        p.text(a, (float)x, vy, (float)w, 38 * u, 30, true, C_TEXT, 1);
        // a segment for each step, lit up to the value
        int steps = std::max(1, std::min(hi - lo, 20));
        float bx = x + 16 * u, bw = w - 32 * u, gap = 2 * u, sw = (bw - gap * (steps - 1)) / steps, by = vy + 44 * u;
        for (int i = 0; i < steps; i++) {
            bool lit = hi > lo && lo + (i + 1) * (hi - lo) / steps <= cur;
            p.fill_round(bx + i * (sw + gap), by, sw, 6 * u, 1.5f * u, lit ? C_ACCENT : C_BAR_OFF);
        }
        snprintf(b, sizeof(b), "%d", lo);
        p.text(b, bx, by + 8 * u, 40 * u, 14 * u, 9, false, C_DIM, 0);
        snprintf(b, sizeof(b), "%d", hi);
        p.text(b, bx + bw - 40 * u, by + 8 * u, 40 * u, 14 * u, 9, false, C_DIM, 2);
        p.text("\xE2\x96\xB2\xE2\x96\xBC ADJUST", (float)x, by + 8 * u, (float)w, 14 * u, 9, false, C_DIM, 1);
    } else if (page == PAGE_FUEL) {
        // the rate right now (the last 400 m), green while under the average, red over it
        const bool per_lap = s.now_per_lap > 0;
        const float now = per_lap ? s.now_per_lap : s.now_per_100km, avg = plan_per_lap(s);
        if (now > 0) snprintf(a, sizeof(a), "%.2f", now);
        else snprintf(a, sizeof(a), "--");
        p.text(a, (float)x, vy, (float)w, 38 * u, 30, true, per_lap && avg > 0 ? (now <= avg ? C_GOOD : C_WARN) : C_TEXT, 1);
        p.text(spaced(per_lap || now <= 0 ? "L / LAP NOW" : "L / 100 KM NOW").c_str(), (float)x, vy + 38 * u, (float)w, 14 * u, 8, true, C_DIM, 1);
        if (s.lap_proj > 0) snprintf(b, sizeof(b), "THIS LAP %.2f L   PROJECTED %.2f L", s.lap_used, s.lap_proj);
        else snprintf(b, sizeof(b), "THIS LAP %.2f L", s.lap_used);
        p.text(b, (float)x, vy + 53 * u, (float)w, 14 * u, 9, false, C_TEXT, 1);
        if (s.per_lap > 0) snprintf(b, sizeof(b), "AVERAGE %.2f L   LAP %d / %d", s.per_lap, s.laps_done, s.laps_total);
        else snprintf(b, sizeof(b), "LAP %d / %d", s.laps_done, s.laps_total);
        p.text(b, (float)x, vy + 67 * u, (float)w, 14 * u, 9, false, C_DIM, 1);
    } else if (page == PAGE_FUELMAP) {
#if HUD_FUELMAP
        const int mp = gt6_fuelmap_get();
        snprintf(a, sizeof(a), "%d", mp);
        p.text(a, (float)x, vy, (float)w, 38 * u, 30, true, C_TEXT, 1);
        snprintf(b, sizeof(b), "POWER %d%%   FUEL %d%%", (int)(gt6_fuelmap_power() * 100 + 0.5f), (int)(gt6_fuelmap_fuel() * 100 + 0.5f));
        p.text(b, (float)x, vy + 38 * u, (float)w, 14 * u, 9, true, C_DIM, 1);
        const int steps = FUELMAP_MAX - FUELMAP_MIN + 1;
        float bx = x + 16 * u, bw2 = w - 32 * u, gap = 2 * u, sw = (bw2 - gap * (steps - 1)) / steps, by = vy + 56 * u;
        for (int i = 0; i < steps; i++) p.fill_round(bx + i * (sw + gap), by, sw, 6 * u, 1.5f * u, FUELMAP_MIN + i <= mp ? C_ACCENT : C_BAR_OFF);
        p.text("FULL POWER", bx, by + 8 * u, 80 * u, 14 * u, 8, false, C_DIM, 0);
        p.text("MOST SAVING", bx + bw2 - 80 * u, by + 8 * u, 80 * u, 14 * u, 8, false, C_DIM, 2);
#endif
    } else if (page == PAGE_LAPS) {
        float lx = x + 16 * u, lw = w - 32 * u;
        p.text("LAST", lx, vy + 2 * u, lw, 18 * u, 10, true, C_DIM, 0);
        p.text(fmt_time(s.lap_last).c_str(), lx, vy + 2 * u, lw, 18 * u, 15, true, C_TEXT, 2);
        p.text("BEST", lx, vy + 24 * u, lw, 18 * u, 10, true, C_DIM, 0);
        p.text(fmt_time(s.lap_best).c_str(), lx, vy + 24 * u, lw, 18 * u, 15, true, C_ACCENT, 2);
        if (s.pos > 0) snprintf(b, sizeof(b), "P%d / %d     LAP %d", s.pos, s.cars, s.laps_done);
        else snprintf(b, sizeof(b), "LAP %d", s.laps_done);
        p.text(b, (float)x, vy + 50 * u, (float)w, 14 * u, 9.5f, false, C_DIM, 1);
    } else if (page == PAGE_TYRES) {
        // the four tyres around a car outline, each tinted from cold blue to hot red
        float cx = x + w / 2.0f, cy = vy + 30 * u;
        p.stroke_round(cx - 14 * u, cy - 26 * u, 28 * u, 52 * u, 9 * u, C_FAINT, 1.5f * u);
        const float ox[4] = {-1, 1, -1, 1}, oy[4] = {-1, -1, 1, 1};
        for (int i = 0; i < 4; i++) {
            float t = s.tyres[i], k = std::max(0.0f, std::min(1.0f, (t - 40) / 60));
            u32 r = (u32)(60 + 195 * k), gg = (u32)(150 + 40 * (1 - fabsf(k - 0.5f) * 2)), bb = (u32)(230 * (1 - k));
            u32 col = 0xFF000000 | r << 16 | gg << 8 | bb;
            float tx = cx + ox[i] * 22 * u, ty = cy + oy[i] * 16 * u;
            p.fill_round(tx - 5 * u, ty - 9 * u, 10 * u, 18 * u, 3 * u, col);
            snprintf(b, sizeof(b), "%d\xC2\xB0", (int)t);
            p.text(b, ox[i] < 0 ? tx - 60 * u : tx + 8 * u, ty - 8 * u, 50 * u, 16 * u, 11, true, C_TEXT, ox[i] < 0 ? 2 : 0);
        }
    }
    return {x - 8, y - 6, w + 16, h + 14};
}

Rect draw_radar_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    int me = -1;
    for (int i = 0; i < s.ncars; i++)
        if (s.car[i].valid && s.car[i].local) me = i;
    if (me < 0 || g_settings.hud_radar_show == 0) return {0, 0, 0, 0};
    const float u = p.u;
    const State::Car& pl = s.car[me];
    const int size = (int)(130 * u * std::max(25, g_settings.hud_radar_size) / 100.0f);
    int x0 = win_w - (int)(24 * u) - size, y0 = win_h * 30 / 100;
    place(HUD_RADAR, size, size, win_w, win_h, x0, y0);
    p.clear({x0 - 2, y0 - 2, size + 4, size + 4});
    const float range = radar_range();
    const float fx = -sinf(pl.yaw), fz = -cosf(pl.yaw), rx = -fz, rz = fx;
    // "when cars are near": in while a car is within range, out 2 s after the last one leaves
    static u64 near_us;
    const u64 now = host_time_us();
    for (int i = 0; i < s.ncars; i++) {
        const State::Car& k = s.car[i];
        if (i == me || !k.valid) continue;
        float dx = k.x - pl.x, dz = k.z - pl.z;
        if (dx * dx + dz * dz < range * range) near_us = now;
    }
    float fade = 1;
    if (g_settings.hud_radar_show == 1) {
        float idle = (now - near_us) / 1e6f;
        fade = near_us ? std::max(0.0f, std::min(1.0f, 1 - (idle - 2) / 0.4f)) : 0;
        if (fade <= 0) return {x0 - 2, y0 - 2, size + 4, size + 4};  // (cleared, nothing drawn)
    }
    const unsigned* col = g_settings.hud_radar_colours;  // you, other, close, alongside, background
    const float car_a = g_settings.hud_radar_cars / 100.0f * fade, bg_a = (p.opacity >= 0 ? p.opacity : g_settings.hud_radar_bg) / 100.0f * fade;
    const bool round = g_settings.hud_radar_square == 0;
    const float cx = x0 + size / 2.0f, cy = y0 + size / 2.0f, R = size / 2.0f, ppm = R / range;
    gp::GdipSetClipRectI(p.g, x0, y0, size, size, 0);
    if (round) {
        p.circle(cx, cy, R - 1, with_alpha(0xFF000000 | col[4], bg_a));
        for (int i = 0; i < 5; i++) p.ring(cx, cy, R - 1 - i * 1.6f * u, with_alpha(0x1A000000, fade), 1.6f * u);  // darker towards the rim
    }
    else p.fill_round(x0 + 1.0f, y0 + 1.0f, size - 2.0f, size - 2.0f, 6 * u, with_alpha(0xFF000000 | col[4], bg_a));
    for (float f : {1 / 3.0f, 2 / 3.0f}) p.ring(cx, cy, R * f, with_alpha(C_FAINT, fade), 1);
    p.line(cx, (float)y0, cx, (float)(y0 + size), with_alpha(C_FAINT, fade), 1);
    p.line((float)x0, cy, (float)(x0 + size), cy, with_alpha(C_FAINT, fade), 1);
    if (g_settings.hud_radar_labels && R >= 45 * u) {
        char m[16];
        float fs = std::max(8.0f, R / u * 0.085f);
        for (float f : {1 / 3.0f, 2 / 3.0f, 1.0f}) {
            snprintf(m, sizeof(m), "%d m", (int)(range * f + 0.5f));
            p.text(m, cx + 3 * u, f < 1 ? cy - R * f + 2 * u : cy - R + R * 0.06f, 60 * u, fs * 1.4f * u, fs, true, with_alpha(0x80FFFFFF, fade));
        }
    }
    bool along_l = false, along_r = false;
    auto body = [&](float px, float py, float angle, u32 c) {
        gp::GdipTranslateWorldTransform(p.g, px, py, 0);
        gp::GdipRotateWorldTransform(p.g, angle, 0);
        p.fill_round(-0.9f * ppm, -2.1f * ppm, 1.8f * ppm, 4.2f * ppm, std::min(2 * u, 0.9f * ppm), c);
        gp::GdipResetWorldTransform(p.g);
    };
    for (int i = 0; i < s.ncars; i++) {
        const State::Car& k = s.car[i];
        if (!k.valid || i == me) continue;
        float dx = k.x - pl.x, dz = k.z - pl.z, fwd = dx * fx + dz * fz, side = dx * rx + dz * rz, d = sqrtf(dx * dx + dz * dz);
        if (d > range * 1.1f) continue;
        bool alongside = fabsf(fwd) < 4.2f && fabsf(side) < 4.5f;
        if (alongside) (side < 0 ? along_l : along_r) = true;
        u32 c = alongside || d < 6 ? 0xFF000000 | col[3] : d < 12 ? 0xFF000000 | col[2] : col[1] ? 0xFF000000 | col[1] : car_colour(i, false);
        body(cx + side * ppm, cy - fwd * ppm, (k.yaw - pl.yaw) * -57.29578f, with_alpha(c, car_a));
    }
    p.fill_round(cx - 0.9f * ppm - 1.2f * u, cy - 2.1f * ppm - 1.2f * u, 1.8f * ppm + 2.4f * u, 4.2f * ppm + 2.4f * u, std::min(3 * u, 1.2f * ppm), with_alpha(0xB0000000, fade));
    body(cx, cy, 0, with_alpha(0xFF000000 | col[0], fade));
    // a glowing arc (or bar, when square) on the side a car is alongside
    auto side_mark = [&](bool left) {
        if (round) {
            for (int glow = 0; glow < 2; glow++) {
                gp::GdipResetPath(p.path);
                float rr2 = R - (glow ? 5.0f : 4.0f) * u;
                gp::GdipAddPathArc(p.path, cx - rr2, cy - rr2, 2 * rr2, 2 * rr2, left ? 150.0f : -30.0f, 60.0f);
                gp::GdipSetPenColor(p.pen, with_alpha(glow ? 0x55000000 | col[3] : 0xF0000000 | col[3], fade));
                gp::GdipSetPenWidth(p.pen, glow ? 9 * u : 3.5f * u);
                gp::GdipDrawPath(p.g, p.pen, p.path);
            }
        } else {
            float bw = size * 0.035f, bh = size * 0.36f;
            p.fill(left ? x0 + 2.0f : x0 + size - 2.0f - bw, cy - bh / 2, bw, bh, with_alpha(0xE6000000 | col[3], fade));
        }
    };
    if (along_l) side_mark(true);
    if (along_r) side_mark(false);
    gp::GdipResetClip(p.g);
    if (round) p.ring(cx, cy, R - 1, with_alpha(C_EDGE, fade), 1);
    else p.stroke_round(x0 + 1.0f, y0 + 1.0f, size - 2.0f, size - 2.0f, 6 * u, with_alpha(C_EDGE, fade), 1);
    // after a zoom: the new range for a moment
    static int last_step = -2;
    static u64 zoom_us;
    int step = g_zoom_step.load(std::memory_order_relaxed);
    if (step != last_step) {
        if (last_step != -2) zoom_us = now;
        last_step = step;
    }
    if (zoom_us && now - zoom_us < 1500000) {
        char m[16];
        snprintf(m, sizeof(m), "%d m", (int)(range + 0.5f));
        float fs = std::max(10.0f, R / u * 0.16f), tw = (float)strlen(m) * fs * 0.6f * u;
        p.fill_round(cx - tw / 2 - fs * 0.5f * u, cy + R * 0.52f, tw + fs * u, fs * 1.5f * u, fs * 0.4f * u, 0xD907090C);
        p.text(m, cx - R, cy + R * 0.52f, 2 * R, fs * 1.5f * u, fs, true, 0xFFFFFFFF, 1);
    }
    return {x0 - 2, y0 - 2, size + 4, size + 4};
}

// Track map, as the GT4 port's HUD draws it: a light track line with a dark edge in a dark see-through box, each car a
// numbered dot in its colour (the player gold and a little bigger). North is up. The line is the track as the cars
// have driven it so far, so it fills in during the first lap.
Rect draw_map_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.path_n < 10) return {0, 0, 0, 0};
    const float u = p.u;
    const int w = (int)(200 * u), h = (int)(143 * u);
    int x0 = (int)(24 * u), y0 = win_h - h - win_h * 12 / 100;  // above the game's tyre icons
    place(HUD_MAP, w, h, win_w, win_h, x0, y0);
    p.clear({x0 - 8, y0 - 6, w + 16, h + 14});
    p.panel((float)x0, (float)y0, (float)w, (float)h, 0);
    const float pad = h * 0.1f, sx = s.max_x - s.min_x + 12, sz = s.max_z - s.min_z + 12;
    const float sc = std::min((w - 2 * pad) / sx, (h - 2 * pad) / sz), cx = (s.min_x + s.max_x) / 2, cz = (s.min_z + s.max_z) / 2;
    auto at = [&](float x, float z, float& px, float& py) {
        px = x0 + w / 2.0f + (x - cx) * sc;
        py = y0 + h / 2.0f + (z - cz) * sc;
    };
    // the line the player has driven: a dark edge under a light core
    gp::GdipResetPath(p.path);
    float px0, py0, px1, py1;
    at(s.path_x[0], s.path_z[0], px0, py0);
    for (int i = 1; i < s.path_n; i++) {
        at(s.path_x[i], s.path_z[i], px1, py1);
        gp::GdipAddPathLine(p.path, px0, py0, px1, py1);
        px0 = px1, py0 = py1;
    }
    if (s.path_closed && !s.path_open) gp::GdipClosePathFigure(p.path);
    const float lw = std::max(2.5f * u, h * 0.03f);
    gp::GdipSetPenLineJoin(p.pen, 2);
    gp::GdipSetPenLineCap197819(p.pen, 2, 2, 0);
    for (int pass = 0; pass < 2; pass++) {
        gp::GdipSetPenColor(p.pen, pass ? C_TRACK : 0x99000000);
        gp::GdipSetPenWidth(p.pen, pass ? lw : lw * 1.8f);
        gp::GdipDrawPath(p.g, p.pen, p.path);
    }
    gp::GdipSetPenLineJoin(p.pen, 0);
    gp::GdipSetPenLineCap197819(p.pen, 0, 0, 0);
    const float r = std::max(5 * u, h * 0.05f);
    for (int pass = 0; pass < 2; pass++)
        for (int i = s.ncars - 1; i >= 0; i--) {
            const State::Car& k = s.car[i];
            if (!k.valid || k.local != (pass == 1)) continue;
            float px, py;
            at(k.x, k.z, px, py);
            p.dot(px, py, k.local ? r * 1.2f : r, car_colour(i, k.local), k.rank + 1, k.local);
        }
    return {x0 - 8, y0 - 6, w + 16, h + 14};
}

Rect draw_tower_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    int order[32], n = 0;
    for (int r = 0; r < 32; r++)
        for (int i = 0; i < s.ncars; i++)
            if (s.car[i].valid && s.car[i].rank == r) order[n++] = i;
    if (!n) return {0, 0, 0, 0};
    // which rows: all of them, or as many as hud_tower_rows with the player kept in view (the leader stays at the top)
    int rows = g_settings.hud_tower_rows > 0 ? std::min(g_settings.hud_tower_rows, n) : n, me = 0;
    for (int j = 0; j < n; j++)
        if (s.car[order[j]].local) me = j;
    int first = std::max(0, std::min(me - rows / 2, n - rows));
    int shown[32], m = 0;
    if (first > 0 && rows >= 3) {
        shown[m++] = 0;
        first = std::max(1, std::min(me - (rows - 1) / 2, n - (rows - 1)));
        for (int j = first; j < first + rows - 1; j++) shown[m++] = j;
    } else {
        for (int j = first; j < first + rows; j++) shown[m++] = j;
    }
    const char* cols = g_settings.hud_tower_cols.c_str();
    bool want[4] = {strstr(cols, "gap") != nullptr, strstr(cols, "int") != nullptr, strstr(cols, "best") != nullptr, strstr(cols, "last") != nullptr};
    static const char* const heads[4] = {"GAP", "INT", "BEST", "LAST"};
    int ncols = want[0] + want[1] + want[2] + want[3];
    const bool flags = g_settings.hud_tower_flags, shortn = g_settings.hud_tower_name == 1, carn = g_settings.hud_tower_name == 2;
    const float u = p.u, rh = 22 * u, head = 18 * u, cw = 58 * u, name_w = shortn ? 44 * u : carn ? 150 * u : 120 * u, flag_w = flags ? 22 * u : 0;
    const int w = (int)(34 * u + flag_w + name_w + ncols * cw + 10 * u), h = (int)(head + rh * m + 6 * u);
    int x0 = win_w * 2 / 100, y0 = win_h * 25 / 100;  // under the game's position and lap
    place(HUD_TOWER, w, h, win_w, win_h, x0, y0);
    p.clear({x0 - 8, y0 - 6, w + 16, h + 14});
    p.panel((float)x0, (float)y0, (float)w, (float)h, 0);
    const u32 head_col = 0x73FFFFFF;
    p.text(spaced("POS").c_str(), x0 + 6 * u, (float)y0 + 3 * u, 30 * u, head - 3 * u, 7.5f, true, head_col, 0);
    p.text(spaced(carn ? "CAR" : "DRIVER").c_str(), x0 + 34 * u + flag_w, (float)y0 + 3 * u, name_w, head - 3 * u, 7.5f, true, head_col, 0);
    float cx = x0 + 34 * u + flag_w + name_w;
    for (int k = 0; k < 4; k++)
        if (want[k]) {
            p.text(spaced(heads[k]).c_str(), cx, (float)y0 + 3 * u, cw - 4 * u, head - 3 * u, 7.5f, true, head_col, 2);
            cx += cw;
        }
    int fastest = -1;  // the fastest lap of anyone, shown in purple
    for (int j = 0; j < n; j++)
        if (s.car[order[j]].best_ms > 0 && s.car[order[j]].best_ms < 36000000 && (fastest < 0 || s.car[order[j]].best_ms < s.car[order[fastest]].best_ms)) fastest = j;
    for (int r = 0; r < m; r++) {
        int j = shown[r], i = order[j];
        const State::Car& k = s.car[i];
        float y = y0 + head + rh * r;
        if (r) p.line(x0 + 8 * u, y, x0 + w - 8 * u, y, r && shown[r] != shown[r - 1] + 1 ? 0x40FFFFFF : 0x12FFFFFF, 1);
        if (k.local) {
            gp::PointF a{(float)x0, y}, b{(float)x0 + w, y};
            void* grad = nullptr;
            if (!gp::GdipCreateLineBrush(&a, &b, 0x55F2B33D, 0x08F2B33D, 0, &grad)) {
                gp::GdipFillRectangle(p.g, grad, (float)x0, y + 1, (float)w, rh - 1);
                gp::GdipDeleteBrush(grad);
            }
            p.fill(x0 + 0.0f, y + 2 * u, 3 * u, rh - 4 * u, C_ACCENT);
        }
        p.dot(x0 + 17 * u, y + rh / 2, rh * 0.34f, car_colour(i, k.local), j + 1, k.local);
        if (flags && k.country[0]) draw_flag(p, x0 + 34 * u, y + rh / 2 - 5.5f * u, 16 * u, 11 * u, k.country);
        std::string name = carn && k.car[0] ? std::string(k.car) : k.name[0] ? (shortn ? short_name(k.name) : std::string(k.name)) : k.local ? "You" : "";
        if (k.rival) name = "\xE2\x98\x85 " + name;
        p.text(name.c_str(), x0 + 34 * u + flag_w, y, name_w, rh, 10.5f, true, k.local ? C_ACCENT : k.rival ? C_RIVAL : C_TEXT, 0);
        cx = x0 + 34 * u + flag_w + name_w;
        for (int c = 0; c < 4; c++) {
            if (!want[c]) continue;
            std::string v;
            u32 col = C_TEXT;
            if (c == 0) v = j == 0 ? "LEAD" : behind(s, i, order[0]);
            else if (c == 1) v = j == 0 ? "" : behind(s, i, order[j - 1]), col = 0x99FFFFFF;
            else if (c == 2) {
                v = k.best_ms > 0 && k.best_ms < 36000000 ? fmt_time((float)k.best_ms) : "";
                if (j == fastest) col = 0xFFB67CF0;
            } else v = k.last_ms > 0 && k.last_ms < 36000000 ? fmt_time((float)k.last_ms) : "";
            if (v.empty()) v = "--";
            p.text(v.c_str(), cx, y, cw - 4 * u, rh, 9.5f, true, v == "--" ? 0x55FFFFFF : col, 2);
            cx += cw;
        }
    }
    return {x0 - 8, y0 - 6, w + 16, h + 14};
}
Rect draw_time_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    const float u = p.u;
    const int w = (int)(150 * u), h = (int)(50 * u);
    Rect r = small_panel(p, HUD_TIME, w, h, win_w - (int)(24 * u) - w, (int)(20 * u), win_w, win_h);
    p.text(spaced("TOTAL TIME").c_str(), r.x + 10 * u, r.y + 5 * u, w - 20 * u, 12 * u, 7.5f, true, C_DIM, 0);
    p.text(s.total_ms > 0 ? fmt_time((float)s.total_ms).c_str() : "-:--.---", r.x + 10 * u, r.y + 16 * u, w - 20 * u, 20 * u, 15, true, C_TEXT, 0);
    std::string lap = std::string("LAP  ") + (s.lap_ms > 0 ? fmt_time((float)s.lap_ms) : "-:--.---");
    p.text(lap.c_str(), r.x + 10 * u, r.y + 34 * u, w - 20 * u, 13 * u, 8.5f, true, C_DIM, 2);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

Rect draw_clock_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    const float u = p.u;
    int sec = s.tod_sec;
    if (g_settings.hud_clock_pc) {  // the PC's own clock
        SYSTEMTIME st;
        GetLocalTime(&st);
        sec = st.wHour * 3600 + st.wMinute * 60 + st.wSecond;
    }
    if (sec < 0) return {0, 0, 0, 0};
    const int w = (int)(96 * u), h = (int)(42 * u);
    Rect r = small_panel(p, HUD_CLOCK, w, h, win_w * 2 / 100, win_h * 17 / 100, win_w, win_h);
    int hh = sec / 3600, mm = sec / 60 % 60;
    char v[16];
    const char* ampm = "";
    if (!g_settings.hud_clock_24h) {
        ampm = hh < 12 ? "AM" : "PM";
        hh = hh % 12 ? hh % 12 : 12;
    }
    snprintf(v, sizeof(v), g_settings.hud_clock_24h ? "%02d:%02d" : "%d:%02d", hh, mm);
    p.text(spaced(g_settings.hud_clock_pc ? "CLOCK" : "TIME OF DAY").c_str(), r.x + 9 * u, r.y + 4 * u, w - 18 * u, 12 * u, 7, true, C_DIM, 0);
    p.text(v, r.x + 9 * u, r.y + 15 * u, w - 18 * u, 22 * u, 15, true, C_TEXT, 0);
    if (*ampm) p.text(ampm, r.x + 9 * u, r.y + 17 * u, w - 18 * u, 20 * u, 8.5f, true, C_DIM, 2);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

Rect draw_rain_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.rain < 0) return {0, 0, 0, 0};
    const float u = p.u;
    const int w = (int)(84 * u), h = (int)(42 * u);
    Rect r = small_panel(p, HUD_RAIN, w, h, win_w * 2 / 100 + (int)(102 * u), win_h * 17 / 100, win_w, win_h);
    int pct = (int)(std::max(0.0f, std::min(1.0f, s.rain)) * 100 + 0.5f);
    // a drop: a circle with a point on top
    const u32 blue = pct > 0 ? 0xFF58C4DC : 0x66FFFFFF;
    float dx = r.x + 17 * u, dy = r.y + 26 * u, dr = 6 * u;
    gp::GdipResetPath(p.path);
    gp::GdipAddPathLine(p.path, dx, dy - dr * 2.1f, dx + dr * 0.86f, dy - dr * 0.5f);
    gp::GdipAddPathArc(p.path, dx - dr, dy - dr, 2 * dr, 2 * dr, -30, 240);
    gp::GdipClosePathFigure(p.path);
    gp::GdipSetSolidFillColor(p.brush, blue);
    gp::GdipFillPath(p.g, p.brush, p.path);
    p.text(spaced("RAIN").c_str(), r.x + 9 * u, r.y + 4 * u, w - 18 * u, 12 * u, 7, true, C_DIM, 0);
    char v[8];
    snprintf(v, sizeof(v), "%d%%", pct);
    p.text(v, r.x + 30 * u, r.y + 15 * u, w - 38 * u, 22 * u, 15, true, C_TEXT, 2);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

Rect draw_tyres_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.tyre_temp[0] < 0) return {0, 0, 0, 0};
    const float u = p.u;
    const int w = (int)(118 * u), h = (int)(88 * u);
    Rect r = small_panel(p, HUD_TYRES, w, h, (int)(24 * u) + (int)(208 * u), win_h - h - win_h * 12 / 100, win_w, win_h);
    p.text(spaced("TYRES").c_str(), r.x + 9 * u, r.y + 4 * u, w - 18 * u, 12 * u, 7, true, C_DIM, 0);
    float cx = r.x + w / 2.0f, cy = r.y + 50 * u;
    p.stroke_round(cx - 11 * u, cy - 24 * u, 22 * u, 48 * u, 8 * u, 0x40FFFFFF, 1.2f * u);
    const float ox[4] = {-1, 1, -1, 1}, oy[4] = {-1, -1, 1, 1};
    for (int i = 0; i < 4; i++) {
        float v = 1 - std::max(0.0f, std::min(1.0f, s.tyre_wear[i]));  // tread left
        float tc = s.tyre_temp[i];  // cold blue, working green, hot amber, too hot red
        u32 col = tc < 50 ? 0xFF4F8BD6 : tc < 90 ? C_GOOD : tc < 110 ? 0xFFF7D64A : C_WARN;
        float tx = cx + ox[i] * 17 * u, ty = cy + oy[i] * 14 * u;
        p.fill_round(tx - 4 * u, ty - 8 * u, 8 * u, 16 * u, 2.5f * u, 0x30FFFFFF);
        p.fill_round(tx - 4 * u, ty + 8 * u - 16 * u * v, 8 * u, 16 * u * v, 2.5f * u, col);
        char n[8];
        snprintf(n, sizeof(n), "%d\xC2\xB0", (int)(tc + 0.5f));
        p.text(n, ox[i] < 0 ? r.x + 2 * u : tx + 6 * u, ty - 7 * u, ox[i] < 0 ? tx - 6 * u - (r.x + 2 * u) : r.x + w - tx - 8 * u, 14 * u, 8.5f, true, C_TEXT, ox[i] < 0 ? 2 : 0);
    }
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

Rect draw_lights_modern(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (!s.lights_known) return {0, 0, 0, 0};
    const float u = p.u;
    const int w = (int)(70 * u), h = (int)(42 * u);
    Rect r = small_panel(p, HUD_LIGHTS, w, h, win_w * 2 / 100 + (int)(192 * u), win_h * 17 / 100, win_w, win_h);
    const u32 col = !s.lights_on ? 0x55FFFFFF : s.high_beam ? 0xFF4A8DF5 : C_GOOD;
    // a headlamp: a "D" with beams in front of it, level for high beam, dipped for low
    float lx = r.x + 12 * u, ly = r.y + 25 * u, lr = 7 * u;
    gp::GdipResetPath(p.path);
    gp::GdipAddPathArc(p.path, lx - lr, ly - lr, 2 * lr, 2 * lr, 90, 180);
    gp::GdipClosePathFigure(p.path);
    gp::GdipSetPenColor(p.pen, col);
    gp::GdipSetPenWidth(p.pen, 1.8f * u);
    gp::GdipDrawPath(p.g, p.pen, p.path);
    for (int i = 0; i < 3; i++) {
        float y = ly - 5 * u + i * 5 * u, drop = s.lights_on && !s.high_beam ? 3 * u : 0;
        p.line(lx + 3 * u, y, lx + 11 * u, y + drop, col, 1.8f * u);
    }
    p.text(spaced("LIGHTS").c_str(), r.x + 9 * u, r.y + 4 * u, w - 18 * u, 12 * u, 7, true, C_DIM, 0);
    p.text(!s.lights_on ? "OFF" : s.high_beam ? "HIGH" : "LOW", r.x + 28 * u, r.y + 17 * u, w - 34 * u, 18 * u, 9.5f, true, !s.lights_on ? C_DIM : C_TEXT, 2);
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}

// ---- moving the pieces in the game: F6 in the game's window starts and ends it. Drag a piece with the mouse; letting go
// saves its place (hud_<piece>_x / _y, percent of the picture) in the ini at once, as the launcher's HUD layout page does;
// a right click puts it back in its own place.
const char* const PIECE_IDS[HUD_PIECES] = {"mfd", "fuel", "radar", "map", "tower", "time", "clock", "rain", "tyres", "lights", "dash"};
const char* const PIECE_NAMES[HUD_PIECES] = {"MFD", "Fuel", "Radar", "Track map", "Timing tower", "Race time", "Clock", "Rain", "Tyres", "Headlights", "Speedo and tacho"};
std::atomic<bool> g_edit{false};
int g_drag = -1, g_hot_piece = -1;
float g_grab_x, g_grab_y;
bool g_f6_was, g_lmb_was, g_rmb_was;
Rect g_shown_at[HUD_PIECES];  // the pieces drawn last frame, in the picture

void save_place(int i) {
    char v[32];
    for (int k = 0; k < 2; k++) {
        const std::string key = std::string("hud_") + PIECE_IDS[i] + (k ? "_y" : "_x");
        const float f = g_settings.hud_pos[i][k];
        if (f < 0) snprintf(v, sizeof(v), "-1");
        else snprintf(v, sizeof(v), "%.2f", f);
        if (!live_settings_save(key.c_str(), v)) LOGW("hud: couldn't save %s", key.c_str());
    }
    LOGI("hud: %s placed at %.2f%%, %.2f%%", PIECE_NAMES[i], g_settings.hud_pos[i][0], g_settings.hud_pos[i][1]);
}

// The mouse wheel while moving: the piece under the mouse gets bigger or smaller by 5% a notch (hud_<piece>_size, the
// radar's hud_radar_size), saved at once. The window's thread adds the notches up; edit_input uses them.
std::atomic<int> g_wheel{0};
void resize_piece(int i, int notches) {
    char v[16];
    std::string key;
    int now;
    if (i == HUD_RADAR) {
        now = g_settings.hud_radar_size = std::max(25, std::min(g_settings.hud_radar_size + 5 * notches, 300));
        key = "hud_radar_size";
    } else {
        now = g_settings.hud_piece_size[i] = std::max(25, std::min(g_settings.hud_piece_size[i] + 5 * notches, 300));
        key = std::string("hud_") + PIECE_IDS[i] + "_size";
    }
    snprintf(v, sizeof(v), "%d", now);
    if (!live_settings_save(key.c_str(), v)) LOGW("hud: couldn't save %s", key.c_str());
    LOGI("hud: %s size %d%%", PIECE_NAMES[i], now);
}

void edit_input(int pic_x, int pic_y, int pic_w, int pic_h) {
    HWND wnd = FindWindowW(L"GT6Native", nullptr);
    const bool fg = wnd && GetForegroundWindow() == wnd;
    const bool f6 = fg && (GetAsyncKeyState(VK_F6) & 0x8000);
    if (f6 && !g_f6_was) {
        g_edit = !g_edit;
        g_drag = -1;
        LOGI("hud: moving the pieces %s", g_edit ? "on (F6 again to finish)" : "off");
    }
    g_f6_was = f6;
    const bool lmb = fg && (GetAsyncKeyState(VK_LBUTTON) & 0x8000), rmb = fg && (GetAsyncKeyState(VK_RBUTTON) & 0x8000);
    const int wheel = g_wheel.exchange(0);  // (taken every frame, so turns from before F6 don't count)
    if (!g_edit || !fg) {
        g_lmb_was = lmb, g_rmb_was = rmb, g_hot_piece = -1;
        if (g_drag >= 0) save_place(g_drag), g_drag = -1;
        return;
    }
    POINT pt;
    GetCursorPos(&pt);
    ScreenToClient(wnd, &pt);
    const int mx = pt.x - pic_x, my = pt.y - pic_y;
    auto hit = [&]() {
        for (int i = HUD_PIECES - 1; i >= 0; i--) {
            const Rect& r = g_shown_at[i];
            if (r.w > 0 && mx >= r.x && my >= r.y && mx < r.x + r.w && my < r.y + r.h) return i;
        }
        return -1;
    };
    g_hot_piece = g_drag >= 0 ? g_drag : hit();
    if (lmb && !g_lmb_was && g_hot_piece >= 0) {
        g_drag = g_hot_piece;
        g_grab_x = (float)(mx - g_shown_at[g_drag].x), g_grab_y = (float)(my - g_shown_at[g_drag].y);
    }
    if (lmb && g_drag >= 0) {
        const Rect& r = g_shown_at[g_drag];
        const float nx = std::max(0.0f, std::min(mx - g_grab_x, (float)(pic_w - r.w))), ny = std::max(0.0f, std::min(my - g_grab_y, (float)(pic_h - r.h)));
        g_settings.hud_pos[g_drag][0] = nx * 100.0f / pic_w;
        g_settings.hud_pos[g_drag][1] = ny * 100.0f / pic_h;
    }
    if (!lmb && g_lmb_was && g_drag >= 0) save_place(g_drag), g_drag = -1;
    if (wheel && g_hot_piece >= 0) {
        const int notches = wheel / 120 ? wheel / 120 : (wheel > 0 ? 1 : -1);  // (fine-scrolling mice send less than 120)
        resize_piece(g_hot_piece, notches);
    }
    if (rmb && !g_rmb_was && g_hot_piece >= 0) {
        g_settings.hud_pos[g_hot_piece][0] = g_settings.hud_pos[g_hot_piece][1] = -1;
        save_place(g_hot_piece);
    }
    g_lmb_was = lmb, g_rmb_was = rmb;
}

// While moving: an outline round each piece with its name, the one under the mouse lit, and a note at the top.
Rect draw_edit(Painter& p, int pic_w, int pic_h) {
    p.look = 0, p.game = false, p.opacity = -1, p.u = p.base_u;
    const float u = p.u;
    for (int i = 0; i < HUD_PIECES; i++) {
        const Rect& r = g_shown_at[i];
        if (r.w <= 0) continue;
        const bool hot = i == g_hot_piece;
        const float x = (float)(r.x + g_pic_x), y = (float)(r.y + g_pic_y);
        p.stroke_round(x - 2, y - 2, r.w + 4.0f, r.h + 4.0f, 6 * u, hot ? 0xFF34C6B4 : 0xB0FFFFFF, hot ? 2.5f * u : 1.5f * u);
        const float tw = 16 * u + strlen(PIECE_NAMES[i]) * 6.5f * u;
        p.fill_round(x - 2, std::max((float)g_pic_y, y - 18 * u), tw, 15 * u, 4 * u, hot ? 0xFF34C6B4 : 0xD0FFFFFF);
        p.text(PIECE_NAMES[i], x + 4 * u, std::max((float)g_pic_y, y - 18 * u), tw - 8 * u, 15 * u, 8.5f, true, 0xFF06221F, 0);
    }
    const float bw = 620 * u, bh = 26 * u, bx = g_pic_x + (pic_w - bw) / 2, by = g_pic_y + 12 * u;
    p.fill_round(bx, by, bw, bh, 8 * u, 0xE0101418);
    p.text("Moving the HUD: drag a piece  \xC2\xB7  wheel resizes  \xC2\xB7  right-click puts it back  \xC2\xB7  F6 to finish", bx, by, bw, bh, 9, true, 0xFFE5ECF0, 1);
    return {g_pic_x, g_pic_y, pic_w, pic_h};
}
// Our digital speedo and tacho with warning lamps (the dash piece): a bar of shift lights across the top (green, yellow,
// red, all flashing blue at the limit), the gear on the left, the speed large in the middle, the revs on the right, and
// a row of lamps under them: headlights, TCS, ABS, ASM, fuel low and the rev limiter, lit while they apply.
Rect draw_dash(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    const bool gt4 = p.look == 2;
    const float u = p.u;
    const int w = (int)(250 * u), h = (int)(78 * u);
    int x = (win_w - w) / 2, y = win_h - h - (int)(14 * u);  // bottom middle, where GT6's own dials sit
    place(HUD_DASH, w, h, win_w, win_h, x, y);
    p.clear({x - 8, y - 6, w + 16, h + 14});
    p.panel((float)x, (float)y, (float)w, (float)h, 0);
    const u32 text = gt4 ? K_TEXT : C_TEXT, dim = gt4 ? K_MUTED : C_DIM, accent = gt4 ? K_ACCENT : C_ACCENT;
    const u32 green = gt4 ? K_GREEN : C_GOOD, yellow = gt4 ? K_YELLOW : 0xFFF7D64A, red = gt4 ? K_RED : C_WARN, blue = 0xFF5096FF;
    const float lim = s.rpm_max > 1000 ? s.rpm_max : 8000, f = std::max(0.0f, std::min(1.0f, s.rpm / lim));
    const bool limiter = f >= 0.985f;
    const bool flash = (host_time_us() / 80000) & 1;
    // the shift lights: 24 segments over the top quarter of the revs, the first from 60 %
    const int segs = 24;
    const float bx = x + 10 * u, bw = w - 20 * u, gap = 1.5f * u, sw = (bw - gap * (segs - 1)) / segs, by = y + 8 * u, bh = 7 * u;
    for (int i = 0; i < segs; i++) {
        const float on = 0.6f + 0.38f * i / (segs - 1);
        const u32 c = limiter ? blue : i < segs / 2 ? green : i < segs * 5 / 6 ? yellow : red;
        const bool lit = limiter ? flash : f >= on;
        p.fill_round(bx + i * (sw + gap), by, sw, bh, std::min(sw, bh) * 0.3f, lit ? c : (gt4 ? white(0.1f) : 0x1FFFFFFF));
    }
    // the gear
    const float gy = y + 22 * u, gh = h - 22 * u - 18 * u;
    char g[8];
    if (s.gear < 0) snprintf(g, sizeof(g), "R");
    else if (s.gear == 0) snprintf(g, sizeof(g), "N");
    else snprintf(g, sizeof(g), "%d", s.gear);
    p.fill_round(x + 10 * u, gy, 40 * u, gh, 6 * u, gt4 ? white(0.07f) : 0x14FFFFFF);
    p.t(g, x + 30 * u, gy + gh / 2, gh * 0.78f, s.gear < 0 ? red : limiter && flash ? blue : accent);
    // the speed
    const float kmh = s.speed * 3.6f, shown = g_settings.hud_dash_units == 1 ? kmh / 1.609344f : kmh;
    char v[16];
    snprintf(v, sizeof(v), "%d", (int)(shown + 0.5f));
    const float sx = x + w * 0.47f;
    p.t(v, sx, gy + gh * 0.44f, gh * 0.72f, text);
    p.t(g_settings.hud_dash_units == 1 ? "MPH" : "KM/H", sx, gy + gh * 0.92f, gh * 0.2f, dim);
    // the revs
    snprintf(v, sizeof(v), "%d", (int)(s.rpm / 10 + 0.5f) * 10);
    const float rx = x + w - 12 * u;
    p.t(v, rx, gy + gh * 0.4f, gh * 0.36f, limiter ? red : text, 1);
    p.t("RPM", rx, gy + gh * 0.8f, gh * 0.2f, dim, 1);
    // the lamps
    struct Lamp {
        const char* name;
        bool lit;
        u32 col;
    } const lamps[] = {
        {"LIGHTS", s.lights_known && s.lights_on, s.high_beam ? blue : green},
        {"TCS", s.have_item[RTA_TCS] && s.item[RTA_TCS] > 0, yellow},
        {"ABS", s.have_item[RTA_ABS] && s.item[RTA_ABS] > 0, yellow},
        {"ASM", s.have_item[RTA_ASM] && s.item[RTA_ASM] > 0, green},
        {"FUEL", plan_per_lap(s) > 0 && s.fuel < plan_per_lap(s) * 2, red},
        {"LIMIT", limiter, red},
    };
    const int n = (int)(sizeof(lamps) / sizeof(lamps[0]));
    const float ly = y + h - 13 * u, lw = (w - 20 * u - (n - 1) * 4 * u) / n;
    for (int i = 0; i < n; i++) {
        const float lx = x + 10 * u + i * (lw + 4 * u);
        const bool lit = lamps[i].lit && (strcmp(lamps[i].name, "LIMIT") || flash);
        p.fill_round(lx, ly - 5 * u, lw, 10 * u, 5 * u, lit ? with_alpha(lamps[i].col, 0.9f) : (gt4 ? white(0.06f) : 0x10FFFFFF));
        p.t(lamps[i].name, lx + lw / 2, ly, 6.5f * u, lit ? 0xFF101418 : with_alpha(dim, 0.6f));
    }
    return {x - 8, y - 6, w + 16, h + 14};
}
// The rotating maps (hud_map_mode 1 and 2): a round map turned so the way the player drives is up. Mode 1 shows the
// whole track turning about its middle; mode 2 follows the player close up (hud_map_zoom metres across), the player a
// little below the middle so more of the road ahead shows, as GT6's own map does.
Rect draw_map_rot(Painter& p, int win_w, int win_h, bool zoomed) {
    const State& s = g_state;
    int me = -1;
    for (int i = 0; i < s.ncars; i++)
        if (s.car[i].valid && s.car[i].local) me = i;
    if (s.path_n < 10 || me < 0) return {0, 0, 0, 0};
    const bool gt4 = p.look == 2;
    const float u = p.u;
    const int S = (int)(150 * u);
    int x0 = (int)(24 * p.base_u), y0 = win_h - S - win_h * 12 / 100;
    place(HUD_MAP, S, S, win_w, win_h, x0, y0);
    p.clear({x0 - 8, y0 - 6, S + 16, S + 14});
    const float R = S / 2.0f, cx = x0 + R, cy = y0 + R;
    const float o = p.opacity >= 0 ? p.opacity / 100.0f : p.look == 1 ? 0.35f : 0.8f;
    if (o > 0) p.circle(cx, cy, R, with_alpha(gt4 ? 0xFF000000 : 0xFF0A0D11, o));
    const State::Car& pl = s.car[me];
    const float fx = -sinf(pl.yaw), fz = -cosf(pl.yaw), rx = -fz, rz = fx;
    float wx0, wz0, ox, oy, ppm;
    if (zoomed) {
        const float across = (float)std::max(100, g_settings.hud_map_zoom);
        wx0 = pl.x, wz0 = pl.z, ox = cx, oy = cy + R * 0.24f, ppm = 2 * R / across;
    } else {
        wx0 = (s.min_x + s.max_x) / 2, wz0 = (s.min_z + s.max_z) / 2, ox = cx, oy = cy;
        const float half = 0.5f * hypotf(s.max_x - s.min_x, s.max_z - s.min_z);
        ppm = R * 0.88f / std::max(half, 50.0f);
    }
    auto at = [&](float x, float z, float& px, float& py) {
        const float dx = x - wx0, dz = z - wz0;
        px = ox + (dx * rx + dz * rz) * ppm;
        py = oy - (dx * fx + dz * fz) * ppm;
    };
    // everything inside the disc
    void* clip = nullptr;
    gp::GdipCreatePath(0, &clip);
    gp::GdipAddPathEllipse(clip, cx - R + 1, cy - R + 1, 2 * R - 2, 2 * R - 2);
    gp::GdipSetClipPath(p.g, clip, 0);
    gp::GdipResetPath(p.path);
    float px0, py0, px1, py1;
    at(s.path_x[0], s.path_z[0], px0, py0);
    for (int i = 1; i < s.path_n; i++) {
        at(s.path_x[i], s.path_z[i], px1, py1);
        gp::GdipAddPathLine(p.path, px0, py0, px1, py1);
        px0 = px1, py0 = py1;
    }
    if (s.path_closed && !s.path_open) gp::GdipClosePathFigure(p.path);
    const float lw = zoomed ? std::max(3.0f, 4.5f * u) : std::max(2.0f, S * 0.022f);
    gp::GdipSetPenLineJoin(p.pen, 2);
    gp::GdipSetPenLineCap197819(p.pen, 2, 2, 0);
    for (int pass = 0; pass < 2; pass++) {
        gp::GdipSetPenColor(p.pen, pass ? (gt4 ? 0xFFC9D1DB : C_TRACK) : 0xCC000000);
        gp::GdipSetPenWidth(p.pen, pass ? lw : lw + 2.5f);
        gp::GdipDrawPath(p.g, p.pen, p.path);
    }
    gp::GdipSetPenLineJoin(p.pen, 0);
    gp::GdipSetPenLineCap197819(p.pen, 0, 0, 0);
    const float dot_r = std::max(4.0f, S * 0.042f);
    for (int r = 31; r >= 0; r--)
        for (int i = 0; i < s.ncars; i++) {
            const State::Car& c = s.car[i];
            if (!c.valid || c.local || c.rank != r) continue;
            float px, py;
            at(c.x, c.z, px, py);
            p.dot(px, py, dot_r, car_colour(i, false), c.rank + 1);
        }
    // the player: an arrow pointing up, the way it drives
    float px, py;
    at(pl.x, pl.z, px, py);
    const float a = dot_r * 1.6f;
    gp::GdipResetPath(p.path);
    gp::GdipAddPathLine(p.path, px, py - a, px + a * 0.62f, py + a * 0.6f);
    gp::GdipAddPathLine(p.path, px + a * 0.62f, py + a * 0.6f, px, py + a * 0.25f);
    gp::GdipAddPathLine(p.path, px, py + a * 0.25f, px - a * 0.62f, py + a * 0.6f);
    gp::GdipClosePathFigure(p.path);
    gp::GdipSetPenColor(p.pen, 0xB0000000);
    gp::GdipSetPenWidth(p.pen, 2.5f);
    gp::GdipDrawPath(p.g, p.pen, p.path);
    gp::GdipSetSolidFillColor(p.brush, gt4 ? K_ME : C_ACCENT);
    gp::GdipFillPath(p.g, p.brush, p.path);
    gp::GdipResetClip(p.g);
    gp::GdipDeletePath(clip);
    p.ring(cx, cy, R - 0.5f, gt4 ? white(0.35f) : C_EDGE, std::max(1.0f, u));
    return {x0 - 8, y0 - 6, S + 16, S + 14};
}
// Each piece in its own style (hud_<piece>_style, else hud_style) and background opacity (hud_<piece>_opacity).
int piece_look(int piece) {
    int s = g_settings.hud_piece_style[piece];
    return s >= 0 ? s : g_settings.hud_style == 1 ? 1 : g_settings.hud_style == 2 ? 2 : 0;
}
void begin_piece(Painter& p, int piece) {
    p.look = piece_look(piece);
    p.game = p.look == 1;
    p.opacity = g_settings.hud_piece_opacity[piece];
    p.u = p.base_u * (piece == HUD_RADAR ? 100 : g_settings.hud_piece_size[piece]) / 100.0f;  // (the radar has hud_radar_size)
    if (g_d2) p.u = p.u * g_settings.hud2_size[piece] / 100.0f;
}
Rect draw_fuel(Painter& p, int w, int h, int bottom) { begin_piece(p, HUD_FUEL); return p.look == 2 ? draw_fuel_gt4(p, w, h, bottom) : draw_fuel_modern(p, w, h, bottom); }
Rect draw_mfd(Painter& p, int w, int h, int bottom) { begin_piece(p, HUD_MFD); return p.look == 2 ? draw_mfd_gt4(p, w, h, bottom) : draw_mfd_modern(p, w, h, bottom); }
#define HUD_PIECE_FN(name, piece) \
    Rect draw_##name(Painter& p, int w, int h) { begin_piece(p, piece); return p.look == 2 ? draw_##name##_gt4(p, w, h) : draw_##name##_modern(p, w, h); }
HUD_PIECE_FN(radar, HUD_RADAR)
Rect draw_map(Painter& p, int w, int h) {
    begin_piece(p, HUD_MAP);
    if (g_settings.hud_map_mode == 1 || g_settings.hud_map_mode == 2) return draw_map_rot(p, w, h, g_settings.hud_map_mode == 2);
    return p.look == 2 ? draw_map_gt4(p, w, h) : draw_map_modern(p, w, h);
}
HUD_PIECE_FN(tower, HUD_TOWER)
HUD_PIECE_FN(time, HUD_TIME)
HUD_PIECE_FN(clock, HUD_CLOCK)
HUD_PIECE_FN(rain, HUD_RAIN)
// The compact tyres: four small tyres round a car outline, each filled to its tread left in its temperature's colour,
// and beside each the readings hud_tyres_show picks, one short line each (84Â°, 78%, L 112%, a slip bar).
Rect draw_tyres_compact(Painter& p, int win_w, int win_h) {
    const State& s = g_state;
    if (s.tyre_temp[0] < 0) return {0, 0, 0, 0};
    const bool gt4 = p.look == 2;
    const float u = p.u, k = unit_k(p);
    const int bits = tyre_bits(), lines = (bits & 1) + (bits >> 1 & 1) + (bits >> 2 & 1) + (bits >> 3 & 1);
    const float lh = 10 * u, tw = 7 * u, th = std::max(16 * u, lines * lh), top = 16 * u, col = lines ? 34 * u : 0;
    const int w = (int)(2 * (col + 5 * u + tw) + 26 * u + 8 * u), h = (int)(top + 2 * th + 14 * u);
    const int def_x = gt4 ? (int)(24 * p.base_u) + (int)(0.30f * k) + (int)(0.01f * k) : (int)(24 * p.base_u) + (int)(208 * p.base_u);  // right of the map
    Rect r = small_panel(p, HUD_TYRES, w, h, def_x, win_h - h - win_h * 12 / 100, win_w, win_h);
    const u32 text_col = gt4 ? K_TEXT : C_TEXT, dim = gt4 ? K_MUTED : C_DIM;
    const u32 c_cold = gt4 ? K_CYAN : 0xFF4F8BD6, c_ok = gt4 ? K_GREEN : C_GOOD, c_hot = gt4 ? K_YELLOW : 0xFFF7D64A, c_bad = gt4 ? K_RED : C_WARN;
    if (gt4) p.t("TYRES", r.x + w / 2.0f, r.y + top * 0.55f, 8 * u, dim);
    else p.text(spaced("TYRES").c_str(), r.x + 8 * u, r.y + 3 * u, w - 16 * u, 11 * u, 6.5f, true, dim, 0);
    const float cx = r.x + w / 2.0f, rows_y[2] = {r.y + top + th / 2 + 2 * u, r.y + top + th * 1.5f + 8 * u};
    p.stroke_round(cx - 8 * u, rows_y[0] - th / 2 - 1 * u, 16 * u, rows_y[1] - rows_y[0] + th + 2 * u, 6 * u, gt4 ? white(0.15f) : 0x40FFFFFF, std::max(1.0f, 1.1f * u));
    float avg_load = 0;
    for (int i = 0; i < 4; i++) avg_load += std::max(0.0f, s.tyre_load[i]) / 4;
    const float fs = 8.5f * u;
    for (int i = 0; i < 4; i++) {
        const bool left_side = i % 2 == 0;
        const float tx = cx + (left_side ? -1 : 1) * (8 * u + 3 * u + tw / 2), ty = rows_y[i / 2];
        const float tc = s.tyre_temp[i], tread = 1 - std::max(0.0f, std::min(1.0f, s.tyre_wear[i]));
        const u32 heat = tc < 50 ? c_cold : tc < 90 ? c_ok : tc < 110 ? c_hot : c_bad;
        p.fill_round(tx - tw / 2, ty - th / 2, tw, th, tw / 2.5f, gt4 ? white(0.12f) : 0x30FFFFFF);
        if (tread > 0.01f) p.fill_round(tx - tw / 2, ty + th / 2 - std::max(tw * 0.8f, th * tread), tw, std::max(tw * 0.8f, th * tread), tw / 2.5f, heat);
        const float ax = left_side ? tx - tw / 2 - 4 * u : tx + tw / 2 + 4 * u, align = left_side ? 1.0f : 0.0f;
        float ly = ty - (lines - 1) * lh / 2;
        char n[16];
        if (bits & 1) {
            snprintf(n, sizeof(n), "%d\xC2\xB0", (int)(tc + 0.5f));
            p.t(n, ax, ly, fs, text_col, align);
            ly += lh;
        }
        if (bits & 2) {
            snprintf(n, sizeof(n), "%d%%", (int)(tread * 100 + 0.5f));
            p.t(n, ax, ly, fs * 0.9f, tread < 0.3f ? c_bad : dim, align);
            ly += lh;
        }
        if (bits & 4) {
            snprintf(n, sizeof(n), "L %d%%", (int)((avg_load > 0.01f ? s.tyre_load[i] / avg_load : 0) * 100 + 0.5f));
            p.t(n, ax, ly, fs * 0.85f, dim, align);
            ly += lh;
        }
        if (bits & 8) {
            const float sl = fabsf(s.tyre_slip[i]), bw = 22 * u, bh2 = 3 * u, bx = left_side ? ax - bw : ax;
            p.fill_round(bx, ly - bh2 / 2, bw, bh2, bh2 / 2, gt4 ? white(0.12f) : 0x26FFFFFF);
            const float f = std::max(0.0f, std::min(1.0f, sl / 0.2f)) * bw;
            if (f > 0.5f) p.fill_round(left_side ? ax - f : ax, ly - bh2 / 2, f, bh2, bh2 / 2, sl < 0.05f ? c_ok : sl < 0.1f ? c_hot : c_bad);
            ly += lh;
        }
    }
    return {r.x - 8, r.y - 6, w + 16, h + 14};
}// hud_tyres_layout compact: the small tyres round a car (temperature and tread only); else the cards.
Rect draw_tyres(Painter& p, int w, int h) {
    begin_piece(p, HUD_TYRES);
    if (g_settings.hud_tyres_layout == 1) return draw_tyres_compact(p, w, h);
    return draw_tyres_any(p, w, h);
}
HUD_PIECE_FN(lights, HUD_LIGHTS)
Rect draw_dash_piece(Painter& p, int w, int h) { begin_piece(p, HUD_DASH); return draw_dash(p, w, h); }
#undef HUD_PIECE_FN

// ---- the second display ----------------------------------------------------------------------------------------------
// Chosen pieces (hud2_pieces) drawn by the same code into a picture the size of another monitor, shown in a borderless
// black window there that never takes the focus. The picture is premultiplied, so over black its colours are what is
// seen: the window only copies it with GDI (no GPU, nothing in the game's renderer). The window lives on its own thread
// with its own message loop; the renderer's thread draws and copies the changed boxes into the window's DIB section.
namespace d2 {
std::atomic<int> g_run{0};  // 0 not started, 1 starting, 2 ready, 3 no monitor or no window (the pieces stay on the main screen)
HWND g_hwnd;
int g_w, g_h;           // the window (the monitor), in its own pixels
std::mutex g_mutex;     // the DIB section's pixels
HDC g_mem;              // a memory DC with the DIB section in it (the window thread's)
u32* g_bits;            // the DIB section, top-down BGRA
Painter g_paint;
std::vector<Rect> g_last;
bool g_dirty;           // something is on the second display

struct Mon {
    RECT r;
    bool primary;
    wchar_t name[32];
};
BOOL CALLBACK enum_mon(HMONITOR m, HDC, LPRECT, LPARAM lp) {
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(m, &mi)) {
        Mon e{mi.rcMonitor, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0, {}};
        wcsncpy(e.name, mi.szDevice, 31);
        ((std::vector<Mon>*)lp)->push_back(e);
    }
    return TRUE;
}
// The monitor hud2_monitor names: \\.\DISPLAYn, its number from 1 in Windows' order, "rect:x,y,w,h" (a test window),
// or empty for the first that is not the primary.
bool pick(RECT& out) {
    const std::string& want = g_settings.hud2_monitor;
    int rx, ry, rw, rh;
    if (sscanf(want.c_str(), "rect:%d,%d,%d,%d", &rx, &ry, &rw, &rh) == 4 && rw >= 64 && rh >= 64) {
        out = {rx, ry, rx + rw, ry + rh};
        return true;
    }
    std::vector<Mon> mons;
    EnumDisplayMonitors(nullptr, nullptr, enum_mon, (LPARAM)&mons);
    for (size_t i = 0; i < mons.size(); i++)
        LOGI("hud2: monitor %d %ls %ldx%ld at %ld,%ld%s", (int)i + 1, mons[i].name, mons[i].r.right - mons[i].r.left, mons[i].r.bottom - mons[i].r.top,
             mons[i].r.left, mons[i].r.top, mons[i].primary ? " (primary)" : "");
    for (const Mon& m : mons) {
        char n[64];
        WideCharToMultiByte(CP_UTF8, 0, m.name, -1, n, sizeof(n), nullptr, nullptr);
        if (!want.empty() && _stricmp(n, want.c_str()) == 0) return out = m.r, true;
    }
    const int k = atoi(want.c_str());
    if (k >= 1 && k <= (int)mons.size()) return out = mons[k - 1].r, true;
    if (want.empty())
        for (const Mon& m : mons)
            if (!m.primary) return out = m.r, true;
    return false;
}

LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;  // a click there leaves the game in front
    case WM_NCHITTEST: return HTTRANSPARENT;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left, ps.rcPaint.bottom - ps.rcPaint.top, g_mem, ps.rcPaint.left,
                   ps.rcPaint.top, SRCCOPY);
        }
        EndPaint(h, &ps);
        return 0;
    }
    case WM_CLOSE: return 0;  // (closed with the game)
    }
    return DefWindowProcW(h, msg, wp, lp);
}

void thread_main() {
    // its own pixels on a scaled monitor (only this thread: the game's window keeps what it has)
    using SetCtx = void*(WINAPI*)(void*);
    if (auto f = (SetCtx)(void*)GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")) f((void*)-4);  // per monitor v2
    RECT r;
    if (!pick(r)) {
        LOGW("hud2: no monitor for the second display (hud2_monitor '%s'); its pieces stay on the main screen", g_settings.hud2_monitor.c_str());
        g_run = 3;
        return;
    }
    const int w = r.right - r.left, h = r.bottom - r.top;
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    g_mem = CreateCompatibleDC(nullptr);
    if (!dib || !g_mem) {
        LOGW("hud2: no picture for %dx%d", w, h);
        g_run = 3;
        return;
    }
    SelectObject(g_mem, dib);
    memset(bits, 0, (size_t)w * h * 4);
    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GT6Hud2";
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.hCursor = nullptr;
    RegisterClassW(&wc);
    // borderless, over the taskbar there, never in front of the game's keyboard: no focus, no taskbar button, no Alt-Tab
    g_hwnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST, L"GT6Hud2", L"GT6 HUD (second display)", WS_POPUP, r.left, r.top, w, h,
                             nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_hwnd) {
        LOGW("hud2: no window (error %lu)", GetLastError());
        g_run = 3;
        return;
    }
    g_bits = (u32*)bits;
    g_w = w, g_h = h;
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    LOGI("hud2: window %dx%d at %ld,%ld", w, h, r.left, r.top);
    g_run = 2;
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);
}

// The renderer's thread, once a frame the HUD is drawn: true while the second display takes its pieces.
bool active() {
    if (!g_settings.hud2 || !g_settings.hud2_pieces) return false;
#ifdef HUD2_NO_WINDOW
    return true;  // the launcher's preview of the main screen: those pieces are not on it, and there is no window
#endif
    int s = g_run.load();
    if (s == 0 && g_run.compare_exchange_strong(s, 1)) std::thread(thread_main).detach();
    return g_run.load() != 3;  // (while it starts, its pieces are drawn nowhere: a few frames at most)
}
bool here(int piece) { return active() && (g_settings.hud2_pieces >> piece & 1); }

// Copies the boxes that changed into the window's picture and has them painted.
void publish(const std::vector<Rect>& now) {
    std::vector<Rect> all = g_last;
    all.insert(all.end(), now.begin(), now.end());
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        GdiFlush();
        for (const Rect& r : all) {
            const int x0 = std::max(0, r.x), y0 = std::max(0, r.y), x1 = std::min(g_w, r.x + r.w), y1 = std::min(g_h, r.y + r.h);
            for (int y = y0; y < y1; y++) memcpy(g_bits + (size_t)y * g_w + x0, &g_paint.px[(size_t)y * g_w + x0], (size_t)(x1 - x0) * 4);
        }
    }
    for (const Rect& r : all) {
        RECT rc{r.x, r.y, r.x + r.w, r.y + r.h};
        InvalidateRect(g_hwnd, &rc, FALSE);
    }
    g_last = now;
    g_dirty = !now.empty();
}

// Draws the second display's pieces (the renderer's thread, with the main picture's drawing).
void frame(bool race) {
    if (g_run.load() != 2) return;
    Painter& p = g_paint;
    if (!p.resize(g_w, g_h)) return;
    for (const Rect& r : g_last) p.clear(r);
    std::vector<Rect> rects;
    if (race) {
        auto add = [&](Rect r) {
            if (r.w > 0) rects.push_back(r);
        };
        const int sx = g_pic_x, sy = g_pic_y;
        g_pic_x = g_pic_y = 0;
        g_d2 = true;
        p.u = g_h / 720.0f * 1.25f * (g_settings.hud2_scale > 0 ? g_settings.hud2_scale / 2.0f : 1.0f);
        p.base_u = p.u;
        auto on = [](int piece, bool enabled) { return enabled && (g_settings.hud2_pieces >> piece & 1); };
        int bottom = g_h - (int)(24 * p.u);
        if (on(HUD_FUEL, g_settings.hud_overlay) && g_state.fuel >= 0 && g_state.tank > 0) {
            Rect r = draw_fuel(p, g_w, g_h, bottom);
            add(r);
            bottom = r.y + 6 - (int)(4 * p.u);
        }
        if (on(HUD_MFD, g_settings.hud_mfd)) add(draw_mfd(p, g_w, g_h, bottom));
        if (on(HUD_RADAR, g_settings.hud_radar)) add(draw_radar(p, g_w, g_h));
        if (on(HUD_MAP, g_settings.hud_map)) add(draw_map(p, g_w, g_h));
        if (on(HUD_TOWER, g_settings.hud_tower)) add(draw_tower(p, g_w, g_h));
        if (on(HUD_TIME, g_settings.hud_time)) add(draw_time(p, g_w, g_h));
        if (on(HUD_CLOCK, g_settings.hud_clock)) add(draw_clock(p, g_w, g_h));
        if (on(HUD_RAIN, g_settings.hud_rain)) add(draw_rain(p, g_w, g_h));
        if (on(HUD_TYRES, g_settings.hud_tyres)) add(draw_tyres(p, g_w, g_h));
        if (on(HUD_LIGHTS, g_settings.hud_lights)) add(draw_lights(p, g_w, g_h));
        g_d2 = false;
        g_pic_x = sx, g_pic_y = sy;
    }
    if (!rects.empty() || g_dirty) publish(rects);
}
// Out of a race: the second display goes black.
void blank() {
    if (g_run.load() == 2 && g_dirty) {
        for (const Rect& r : g_last) g_paint.clear(r);
        publish({});
    }
}
}  // namespace d2
}  // namespace

void hud_init() {
    const bool want = g_settings.hud_overlay || g_settings.hud_mfd || g_settings.hud_radar || g_settings.hud_map || g_settings.hud_tower || g_settings.hud_time ||
                      g_settings.hud_clock || g_settings.hud_rain || g_settings.hud_tyres || g_settings.hud_lights || g_settings.hud_dash || any_hidden();
    if (!want && !phone_on() && !g_settings.rig) return;  // (the phone dashboard reads the game through the same race hooks)
    if (vm_r32(DESC_RTA_UPDATE) != ORIG_RTA_UPDATE || vm_r32(DESC_FUEL_UPDATE) != ORIG_FUEL_UPDATE) {
        LOGW("hud: no race widgets at %08x, %08x", DESC_RTA_UPDATE, DESC_FUEL_UPDATE);
        return;
    }
    vm_w32(DESC_RTA_UPDATE, vm_r32(ppu_register_host_fn(hook_rta)));
    vm_w32(DESC_FUEL_UPDATE, vm_r32(ppu_register_host_fn(hook_fuel)));
    if (!want) {
        LOGI("hud: race readings for the phone dashboard only");
        return;
    }
    joy_open();
    g_on = true;
    if (g_settings.rig) rig_start();
    LOGI("hud on: overlay %d, mfd %d", g_settings.hud_overlay, g_settings.hud_mfd);
}

void hud_wheel(int delta) { g_wheel += delta; }
bool hud_editing() { return g_edit; }

void hud_pad(u16& d1) {
    if (!g_on || !live()) return;
    u32 now = 0;
    const bool running = race_running();
    {  // (a log line when the MFD takes or gives back the D-pad)
        static int said = -1;
        if (g_settings.hud_mfd && said != (int)running) {
            said = running;
            LOGI("hud: MFD %s the D-pad", running ? "takes" : "leaves the game");
        }
    }
    if (g_settings.hud_mfd && running) {
        now = (d1 & 0x10 ? BTN_UP : 0) | (d1 & 0x40 ? BTN_DOWN : 0) | (d1 & 0x80 ? BTN_LEFT : 0) | (d1 & 0x20 ? BTN_RIGHT : 0);
        d1 &= ~0xF0;  // the game does not see the D-pad while the race runs (paused or in a menu it does)
    }
    if (GetForegroundWindow() == FindWindowW(L"GT6Native", nullptr) && (GetAsyncKeyState('R') & 0x8000)) now |= BTN_ZOOM;
    u32 was = g_dpad_prev.exchange((u16)now);
    press(now & ~was);
    u32 joy = joy_buttons(), joy_was = g_joy_prev.exchange(joy);
    if (!g_settings.hud_mfd || !running) joy &= BTN_ZOOM;
    press(joy & ~joy_was);
}

bool hud_visible() {
    char note[160];
    return (g_on && live()) || live_menu_open() || rewind_note(note, sizeof(note));  // (the rewind line shows in a pause)
}

// From the phone dashboard: the same change the MFD's up/down makes, applied by the next race frame (tick).
bool hud_rta_step(int item, int steps) {
    if (item < 1 || item > RTA_COUNT || !steps || !live()) return false;
    steps = steps < -10 ? -10 : steps > 10 ? 10 : steps;
    g_pending.store(item * 256 + 128 + steps);
    return true;
}

bool hud_engine(float& rpm, float& max_rpm, int& gear) {
    const u64 t = g_rig_us.load(std::memory_order_relaxed);
    if (!t || host_time_us() - t > 500000) return false;
    rpm = g_rig_rpm.load(std::memory_order_relaxed);
    max_rpm = g_rig_max.load(std::memory_order_relaxed);
    gear = g_rig_gear.load(std::memory_order_relaxed);
    return true;
}


const HudImage* hud_frame(int win_w, int win_h, int pic_x, int pic_y, int pic_w, int pic_h) {
    char rewind_line[160];
    const bool rewinding = rewind_note(rewind_line, sizeof(rewind_line));
    if ((!hud_visible() && !rewinding) || win_w < 64 || win_h < 64 || !gp::load()) {
        static u64 said;  // testing aid: why there is no overlay, once a second
        u64 t = host_time_us(), live_at = g_live_us.load(std::memory_order_relaxed);
        if (getenv("GT6_HUD_LOG") && live_at && t - said > 1000000) {
            said = t;
            LOGI("hud: no overlay this frame (live %lld ms ago)", (long long)((t - live_at) / 1000));
        }
        d2::blank();
        return nullptr;
    }
    Painter& p = g_paint;
    HudImage& img = g_image;
    u64 now = host_time_us();
    if (p.w == win_w && p.h == win_h && now - g_drawn_us < 33000) return &img;  // 30 redraws a second are plenty
    g_drawn_us = now;
    if (!p.resize(win_w, win_h)) return nullptr;
    p.game = g_settings.hud_style == 1;
    if (pic_w < 64 || pic_h < 64) pic_x = pic_y = 0, pic_w = win_w, pic_h = win_h;
    g_pic_x = pic_x;
    g_pic_y = pic_y;
    p.u = pic_h / 720.0f * 1.25f * (g_settings.hud_scale > 0 ? g_settings.hud_scale / 2.0f : 1.0f);  // hud_scale 2 is normal size
    p.base_u = p.u;
    edit_input(pic_x, pic_y, pic_w, pic_h);  // (F6: moving the pieces with the mouse)
    for (Rect& r : g_piece_at) r = {0, 0, 0, 0};
    // where the pieces were is cleared; each piece clears its own rectangle before drawing; both go to the GPU
    for (const Rect& r : g_last_rects) p.clear(r);
    std::vector<Rect> rects;
    auto add = [&](Rect r) {
        if (r.w > 0) rects.push_back(r);
    };
    int bottom = pic_h - (int)(24 * p.u);
    const bool race = g_on && live();  // (the settings panel can be open outside a race, where the pieces have nothing to show)
    // a piece the second display takes (hud2_pieces) is drawn there instead
    auto main_has = [](int piece, bool enabled) { return enabled && !d2::here(piece); };
    if (race && main_has(HUD_FUEL, g_settings.hud_overlay) && g_state.fuel >= 0 && g_state.tank > 0) {
        Rect r = draw_fuel(p, pic_w, pic_h, bottom);
        add(r);
        bottom = r.y + 6 - g_pic_y - (int)(4 * p.u);  // (r is in the window, with its shadow margin)
    }
    if (race) {
        if (main_has(HUD_MFD, g_settings.hud_mfd)) add(draw_mfd(p, pic_w, pic_h, bottom));
        if (main_has(HUD_RADAR, g_settings.hud_radar)) add(draw_radar(p, pic_w, pic_h));
        if (main_has(HUD_MAP, g_settings.hud_map)) add(draw_map(p, pic_w, pic_h));
        if (main_has(HUD_TOWER, g_settings.hud_tower)) add(draw_tower(p, pic_w, pic_h));
        if (main_has(HUD_TIME, g_settings.hud_time)) add(draw_time(p, pic_w, pic_h));
        if (main_has(HUD_CLOCK, g_settings.hud_clock)) add(draw_clock(p, pic_w, pic_h));
        if (main_has(HUD_RAIN, g_settings.hud_rain)) add(draw_rain(p, pic_w, pic_h));
        if (main_has(HUD_TYRES, g_settings.hud_tyres)) add(draw_tyres(p, pic_w, pic_h));
        if (main_has(HUD_LIGHTS, g_settings.hud_lights)) add(draw_lights(p, pic_w, pic_h));
        if (main_has(HUD_DASH, g_settings.hud_dash)) add(draw_dash_piece(p, pic_w, pic_h));
    }
    for (int i = 0; i < HUD_PIECES; i++) g_shown_at[i] = g_piece_at[i];
    if (race && g_edit) add(draw_edit(p, pic_w, pic_h));
    if (rewinding) {  // race rewind (core/rewind.cpp): a line at the top of the picture
        p.look = 0, p.game = false, p.opacity = -1, p.u = p.base_u;
        const float u = p.u, bw = 560 * u, bh = 30 * u, bx = pic_x + (pic_w - bw) / 2, by = pic_y + 10 * u;  // (above GT6's mirror)
        p.clear({(int)bx - 4, (int)by - 4, (int)bw + 8, (int)bh + 8});
        p.fill_round(bx, by, bw, bh, 8 * u, 0xE0101418);
        p.text(rewind_line, bx, by, bw, bh, 10, true, 0xFFE5ECF0, 1);
        add({(int)bx - 4, (int)by - 4, (int)bw + 8, (int)bh + 8});
    }
    if (d2::active()) d2::frame(race);
    static LiveMenuView menu;
    p.look = 0, p.game = false, p.opacity = -1, p.u = p.base_u;  // (the settings panel: always the modern look)
    if (live_menu_view(menu)) add(draw_live_menu(p, menu, pic_w, pic_h));  // (last: over any piece under it)
    img.px = p.px.data();
    img.w = win_w;
    img.h = win_h;
    img.n = 0;
    for (const std::vector<Rect>* list : {&g_last_rects, &rects})
        for (const Rect& r : *list) {
            int x0 = std::max(0, r.x), y0 = std::max(0, r.y), x1 = std::min(win_w, r.x + r.w), y1 = std::min(win_h, r.y + r.h);
            if (x1 > x0 && y1 > y0 && img.n < HudImage::MAX_RECTS) img.r[img.n++] = {x0, y0, x1 - x0, y1 - y0};
        }
    img.version++;
    g_last_rects = rects;
    if (live_menu_take_dump()) {  // test aid (GT6_LIVE_TEST): the overlay over a dark grey, as a 24-bit BMP
        static int n;
        char name[64];
        snprintf(name, sizeof(name), "live_panel_%d.bmp", n++);
        if (FILE* f = fopen(name, "wb")) {
            const int row = (win_w * 3 + 3) & ~3;
            const u32 size = 54 + (u32)row * win_h;
            u8 hdr[54] = {'B', 'M'};
            memcpy(hdr + 2, &size, 4);
            hdr[10] = 54, hdr[14] = 40;
            memcpy(hdr + 18, &win_w, 4);
            memcpy(hdr + 22, &win_h, 4);
            hdr[26] = 1, hdr[28] = 24;
            fwrite(hdr, 1, 54, f);
            std::vector<u8> line(row);
            for (int y = win_h - 1; y >= 0; y--) {
                for (int x = 0; x < win_w; x++) {
                    const u32 c = p.px[(size_t)y * win_w + x], a = c >> 24;
                    for (int k = 0; k < 3; k++) line[x * 3 + k] = (u8)std::min(255u, ((c >> (8 * k)) & 255) + 0x40 * (255 - a) / 255);
                }
                fwrite(line.data(), 1, row, f);
            }
            fclose(f);
            LOGI("live test: overlay written to %s", name);
        }
    }
    return &img;
}

// ---- painting off the present thread (hud_frame_async) ------------------------------------------------------------
// The paint thread runs hud_frame into its own canvas (g_paint). When a picture is finished it waits, untouched, until
// the renderer's thread has copied the changed rectangles into the picture it hands out (g_pic_out), so g_paint is never
// read and written at once. Rectangles from pictures the renderer did not show yet (overlay hidden) are kept and merged,
// so the picture it shows is always the paint thread's whole canvas.
namespace {
namespace async {
enum { IDLE, PAINTING, READY };
std::atomic<int> g_phase{IDLE};
std::mutex g_mutex;
std::condition_variable g_cv;
bool g_kick;
int g_req[6];              // win_w, win_h, pic_x, pic_y, pic_w, pic_h for the next picture
bool g_shown;              // the finished picture: hud_frame gave one (false: nothing to draw)
u64 g_kick_us;
std::vector<u32> g_px;     // the picture handed out (renderer's thread only)
HudImage g_pic_out;
HudImage::R g_pend[HudImage::MAX_RECTS];
int g_pend_n;
bool g_out_shown;
u64 g_paint_us_sum, g_paint_n, g_paint_us_max, g_said_us;  // (paint thread only: a log line every 10 s, how long painting takes)

void thread_main() {
    for (;;) {
        int q[6];
        {
            std::unique_lock<std::mutex> lk(g_mutex);
            g_cv.wait(lk, [] { return g_kick; });
            g_kick = false;
            memcpy(q, g_req, sizeof(q));
        }
        const u64 t0 = host_time_us();
        g_drawn_us = 0;  // (hud_frame's own 30-a-second limit: the kicks already keep to it)
        g_shown = hud_frame(q[0], q[1], q[2], q[3], q[4], q[5]) != nullptr;
        const u64 dt = host_time_us() - t0;
        if (g_shown) {
            g_paint_us_sum += dt, g_paint_n++;
            g_paint_us_max = std::max(g_paint_us_max, dt);
        }
        if (g_paint_n && t0 - g_said_us > 10000000) {
            g_said_us = t0;
            LOGI("hud: painting took %.2f ms on average, %.2f ms at most (%llu pictures, off the present thread)",
                 g_paint_us_sum / 1000.0 / g_paint_n, g_paint_us_max / 1000.0, (unsigned long long)g_paint_n);
            g_paint_us_sum = g_paint_n = g_paint_us_max = 0;
        }
        g_phase.store(READY, std::memory_order_release);
    }
}

void add_pending(const HudImage::R& r) {
    if (g_pend_n < HudImage::MAX_RECTS) {
        g_pend[g_pend_n++] = r;
        return;
    }
    // full: one rectangle round all of them
    int x0 = r.x, y0 = r.y, x1 = r.x + r.w, y1 = r.y + r.h;
    for (int i = 0; i < g_pend_n; i++) {
        x0 = std::min(x0, g_pend[i].x), y0 = std::min(y0, g_pend[i].y);
        x1 = std::max(x1, g_pend[i].x + g_pend[i].w), y1 = std::max(y1, g_pend[i].y + g_pend[i].h);
    }
    g_pend[0] = {x0, y0, x1 - x0, y1 - y0};
    g_pend_n = 1;
}

// A finished picture: its changed rectangles into g_px (renderer's thread, while the paint thread waits).
void take() {
    g_out_shown = g_shown;
    if (!g_shown) return;
    const HudImage& src = g_image;
    if (g_pic_out.w != src.w || g_pic_out.h != src.h || g_px.size() != (size_t)src.w * src.h) {
        g_px.assign(src.px, src.px + (size_t)src.w * src.h);  // a new size: the whole canvas
        g_pic_out.w = src.w, g_pic_out.h = src.h;
        g_pend_n = 0;
        add_pending({0, 0, src.w, src.h});
        return;
    }
    for (int i = 0; i < src.n; i++) {
        const HudImage::R& r = src.r[i];
        for (int y = 0; y < r.h; y++) memcpy(&g_px[(size_t)(r.y + y) * src.w + r.x], src.px + (size_t)(r.y + y) * src.w + r.x, (size_t)r.w * 4);
        add_pending(r);
    }
}
}  // namespace async
}  // namespace

const HudImage* hud_frame_async(int win_w, int win_h, int pic_x, int pic_y, int pic_w, int pic_h) {
    using namespace async;
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread(thread_main).detach();
        LOGI("hud: pieces are painted on their own thread");
    });
    const u64 now = host_time_us();
    if (g_phase.load(std::memory_order_acquire) == READY) {
        take();
        g_phase.store(IDLE, std::memory_order_relaxed);
    }
    if (g_phase.load(std::memory_order_relaxed) == IDLE && now - g_kick_us >= 33000) {  // 30 pictures a second, as before
        g_kick_us = now;
        g_phase.store(PAINTING, std::memory_order_relaxed);
        {
            std::lock_guard<std::mutex> lk(g_mutex);
            const int q[6] = {win_w, win_h, pic_x, pic_y, pic_w, pic_h};
            memcpy(g_req, q, sizeof(q));
            g_kick = true;
        }
        g_cv.notify_one();
    }
    if (!g_out_shown || g_px.empty() || g_pic_out.w != win_w || g_pic_out.h != win_h) return nullptr;
    g_pic_out.px = g_px.data();
    if (g_pend_n) {
        g_pic_out.n = g_pend_n;
        memcpy(g_pic_out.r, g_pend, sizeof(HudImage::R) * g_pend_n);
        g_pend_n = 0;
        g_pic_out.version++;
    }
    return &g_pic_out;
}