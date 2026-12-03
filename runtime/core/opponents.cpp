// Opponents page: faster AI drivers in every race without catch-up ("AI skill"), and a fixed roster of named AI
// drivers with their own skills ("Driver roster", opponents.txt next to GT6.exe), with rivals.
// Built and tested in C:\GT6 RECOMP-ai (its README.md has the findings and test runs); merged 2026-11-08.
//
// A race entry's driver parameters are copied into its entry slot by f_001db4e8 (tools/patch_ai_opponents.py calls
// opponents_entry_slot after it). Each copy is a DriverParameter whose data block has the AI's skills:
// cornering +81, accelerating +82, braking +84, starting +86 (bytes) and the AI level at +88 (level + 1, 0 = the
// skills are used as they are). The type is the top 4 bits of +8: 1 for an AI driver, 0 for a human. The name is
// 32 bytes at +12 and the country 4 bytes at +62 (display_name and region in the Adhoc class).
// Tested on Sunday Cup: Race 1: braking and cornering 10 make the AI far slower, 200 gave the quickest laps, and
// values past the game's own 200 limit gained nothing more.
//
// Rivals (a 7th column in opponents.txt): one is on every grid, all of them in a championship (more than one race in
// the series) or an endurance race (a time limit, or 20 laps or more). They grow (opponents_rivals.txt), sit in the
// AI seat whose car PP is nearest yours, and a head-to-head record is kept when you finish.
//
// Link-time wraps (tools/gen_ninja.py): f_0015619c, f_004637a8, f_00464ff8, f_00155e34, f_004637b4, f_00464fec
// (race length), f_003d4234 (AI cars), f_0034a454 and f_0034215c (the event: championship).
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "core/common.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"

extern thread_local u32 g_opponents_set;  // set by the f_001d8904 wrapper (tools/patch_ai_opponents.py)

namespace {
enum : u32 { SLOT_DRIVERS = 0x68, SLOT_DRIVER_OK = 0x45, SLOT_ACTIVE = 0x98, SLOT_ACTIVE_OK = 0x44 };
enum : u32 { P_TYPE = 8, P_NAME = 12, NAME_LEN = 32, P_COUNTRY = 62, P_CORNERING = 81, P_ACCEL = 82, P_BRAKING = 84, P_STARTING = 86, P_LEVEL = 88 };

struct Driver {
    std::string name, country;
    int braking = 100, cornering = 100, accel = 100, starting = 100;
    bool rival = false;  // one rival is on the grid of every race; the name shows with a star in front
};

bool ok(u32 a, u32 n = 4) { return a >= 0x10000 && vm::is_committed(a, n); }

std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
    return s.substr(i);
}

std::string exe_dir() {
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string path = exe;
    return path.substr(0, path.find_last_of("\\/") + 1);
}

// opponents.txt: one driver a line, "name, country, braking, cornering, accelerating, starting, rival"; # starts a
// comment. Any word in the rival column makes that driver a rival.
// Skills are 10-200 for braking and cornering, 10-100 for the others; left out, they stay as the event set them.
const std::vector<Driver>& roster() {
    static std::vector<Driver> list;
    static bool loaded;
    if (loaded) return list;
    loaded = true;
    const std::string path = exe_dir() + "opponents.txt";
    FILE* f = fopen(path.c_str(), "r");
    if (!f) {
        LOGW("opponents: no driver roster at %s", path.c_str());
        return list;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        if (size_t h = s.find('#'); h != std::string::npos) s = s.substr(0, h);
        std::vector<std::string> part;
        size_t a = 0;
        for (size_t b; (b = s.find(',', a)) != std::string::npos; a = b + 1) part.push_back(trim(s.substr(a, b - a)));
        part.push_back(trim(s.substr(a)));
        if (part[0].empty()) continue;
        Driver d;
        d.name = part[0].substr(0, NAME_LEN - 1);
        if (part.size() > 1) d.country = part[1].substr(0, 3);
        int* v[] = {&d.braking, &d.cornering, &d.accel, &d.starting};
        const int top[] = {200, 200, 100, 100};
        for (int i = 0; i < 4; i++)
            if (part.size() > 2 + (size_t)i && !part[2 + i].empty()) *v[i] = std::clamp(atoi(part[2 + i].c_str()), 10, top[i]);
            else *v[i] = 0;
        d.rival = part.size() > 6 && !part[6].empty();
        list.push_back(d);
    }
    fclose(f);
    LOGI("opponents: driver roster of %zu from %s", list.size(), path.c_str());
    return list;
}

// Rivals grow: each race a rival is on your grid adds RIVAL_STEP to their braking and cornering, up to RIVAL_MAX more
// (and never past 200). opponents_rivals.txt next to GT6.exe ("name, races, ahead, behind"), never in the save.
const int RIVAL_STEP = 2, RIVAL_MAX = 40;
std::map<std::string, int> g_rival_races;
struct Record { int ahead = 0, behind = 0; };  // finishes against you: rival ahead, rival behind
std::map<std::string, Record> g_rival_record;

void load_rivals() {
    static bool loaded;
    if (loaded) return;
    loaded = true;
    FILE* f = fopen((exe_dir() + "opponents_rivals.txt").c_str(), "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        if (s.empty() || s[0] == '#') continue;
        std::vector<std::string> part;
        size_t a = 0;
        for (size_t b; (b = s.find(',', a)) != std::string::npos; a = b + 1) part.push_back(trim(s.substr(a, b - a)));
        part.push_back(trim(s.substr(a)));
        if (part.size() < 2 || part[0].empty()) continue;
        g_rival_races[part[0]] = atoi(part[1].c_str());
        if (part.size() >= 4) g_rival_record[part[0]] = {atoi(part[2].c_str()), atoi(part[3].c_str())};
    }
    fclose(f);
}

void save_rivals() {
    FILE* f = fopen((exe_dir() + "opponents_rivals.txt").c_str(), "w");
    if (!f) return;
    fprintf(f, "# Written by GT6.exe: name, races on your grid (each adds %d to braking and cornering, up to %d),\n# finished ahead of you, finished behind you. Delete the file to start over.\n", RIVAL_STEP, RIVAL_MAX);
    for (const auto& kv : g_rival_races) {
        const Record r = g_rival_record[kv.first];
        fprintf(f, "%s, %d, %d, %d\n", kv.first.c_str(), kv.second, r.ahead, r.behind);
    }
    fclose(f);
}

int rival_bonus(const Driver& d) {
    if (!d.rival) return 0;
    load_rivals();
    auto it = g_rival_races.find(d.name);
    return it == g_rival_races.end() ? 0 : std::min(RIVAL_MAX, it->second * RIVAL_STEP);
}

}  // namespace
extern u32 g_game_param;
extern u64 g_game_param_ms;
namespace {
// Races in the championship this race belongs to, 0 if it isn't one. From the event's GameParameter (the race scripts
// call removeEntriesByEntryGenerate and reduceMemoryForRace on it around the grid setup): its "championship" attribute
// is the byte at +4216 (accessor f_00124280), event_index is +24 (f_00124c00), and its events vector (+12 begin,
// +16 end, 0x1318 bytes each) holds the races. Tested 2026-11-09 on Novice Championship (3 races) and Sunday Cup.
// (The entry set's [[set]+48], what getMaxSeriesRace reads, stayed 0 in the Novice Championship.)
int series_races() {
    const u32 gp = g_game_param;
    if (!ok(gp + 4216, 4) || GetTickCount64() - g_game_param_ms > 10000) return 0;
    const u32 b = vm_r32(gp + 12), e = vm_r32(gp + 16);
    const int events = ok(b) && e >= b && (e - b) % 0x1318 == 0 ? (int)((e - b) / 0x1318) : 0;
    const bool champ = vm_r8(gp + 4216) != 0;
    LOGI("opponents: event: championship %d, %d race(s), this is race %d", champ, events, (int)vm_r32(gp + 24) + 1);
    return champ ? events : 0;
}

// The race's length, read when its grid is set up. GT6's endurance events are time-limited, so a race with a time
// limit (or a long one) counts as endurance.
struct Grid {
    u32 rp = 0;
    int laps = 0, minutes = 0;
} g_grid;
const int ENDURANCE_LAPS = 20;
const float OUTCLASSED_PP = 60;  // see match_rivals_to_pp
// Caps for every AI driver this file touches (2026-11-10): cornering above the game's 100 makes the AI carry too much
// speed into corners and go off, and braking above ~150 makes them brake too late. Suzuka, mean AI lap / laps well off
// pace: 100/100 121.2 s / 0, 150/100 120.9 s / 0, 100/150 136.0 s, 200/100 129.5 s / 17, the old roster 134.4 s / 15.
const int MAX_BRAKING = 150, MAX_CORNERING = 100;
}  // namespace
void opponents_read_race_length();
void opponents_take_grid_cars();
namespace {

bool endurance() { return g_grid.minutes > 0 || g_grid.laps >= ENDURANCE_LAPS; }

// Roster drivers for the race being set up: shuffled once per race, one per entry slot, none twice.
struct Race {
    u64 last_ms = 0;
    std::vector<int> order;
    size_t next = 0;
    std::vector<u32> slots;               // AI slots in the order they were set up
    std::map<int, std::string> rival_at;  // entry index -> rival name
    int player = -1;                      // entry index of your car
    u32 player_slot = 0;
    u32 slot_base = 0;                    // entry 0's slot
    std::map<u32, float> pp;              // slot -> PP of its car
    bool recorded = false;
    u64 start_us = 0;                     // when your lap counter first reached 1 (the start)
    int last_lap = 0;                     // your lap counter at the previous tick
} g_race;

// Entry index of a slot in the entry set being filled (216 bytes each, from [[set]]).
int entry_index(u32 slot) {
    const u32 set = g_opponents_set, impl = ok(set) ? vm_r32(set) : 0, base = ok(impl) ? vm_r32(impl) : 0;
    return base && slot >= base && (slot - base) % 216 == 0 ? (int)((slot - base) / 216) : -1;
}

// Called for every entry slot (yours too): entries of one race are set up together, a long gap is the next race.
void race_check() {
    const auto& list = roster();
    if (list.empty()) return;
    const u64 now = GetTickCount64();
    if (now - g_race.last_ms > 20000) {
        g_grid = {};
        opponents_read_race_length();
        opponents_take_grid_cars();
        g_race.order.resize(list.size());
        for (size_t i = 0; i < list.size(); i++) g_race.order[i] = (int)i;
        std::mt19937 rng((u32)now);
        std::shuffle(g_race.order.begin(), g_race.order.end(), rng);
        // one rival (picked at random) takes the first AI seat; in a championship (a series of more than one race)
        // or an endurance race all of them do. match_rivals_to_pp later moves them to the seats nearest your PP.
        std::vector<int> rivals, rest;
        for (int i : g_race.order) (list[i].rival ? rivals : rest).push_back(i);
        g_race.order.clear();
        const int series = series_races();
        const bool endur = endurance();
        const size_t take = series > 1 || endur ? rivals.size() : std::min<size_t>(1, rivals.size());
        g_race.order.insert(g_race.order.end(), rivals.begin(), rivals.begin() + take);
        load_rivals();
        for (size_t k = 0; k < take; k++) g_rival_races[list[rivals[k]].name]++;
        if (take) save_rivals();
        LOGI("opponents: new race, series of %d, %d laps, %d minutes, endurance %d, %zu rival(s) on the grid", series, g_grid.laps,
             g_grid.minutes, endur, take);
        g_race.order.insert(g_race.order.end(), rest.begin(), rest.end());
        g_race.next = 0;
        g_race.slots.clear();
        g_race.rival_at.clear();
        g_race.player = -1;
        g_race.player_slot = 0;
        g_race.slot_base = 0;
        g_race.pp.clear();
        g_race.recorded = false;
        g_race.start_us = 0;
        g_race.last_lap = 0;
    }
    g_race.last_ms = now;
}

const Driver* driver_for(u32 slot) {
    const auto& list = roster();
    if (list.empty() || g_race.order.empty()) return nullptr;
    for (size_t i = 0; i < g_race.slots.size(); i++)  // the same slot again (the game sets a race up twice)
        if (g_race.slots[i] == slot) return &list[g_race.order[i % g_race.order.size()]];
    g_race.slots.push_back(slot);
    return &list[g_race.order[g_race.next++ % g_race.order.size()]];
}

void apply(u32 holder, const Driver* d) {
    const u32 p = ok(holder) ? vm_r32(holder) : 0;
    if (!ok(p, P_LEVEL + 1)) return;
    if ((vm_r32(p + P_TYPE) >> 28) != 1) return;  // only AI drivers
    if (d) {
        static const std::string tag = "\xE2\x98\x85 ";  // a star: the game's font has it
        const std::string name = (d->rival ? tag + d->name : d->name).substr(0, NAME_LEN - 1);
        for (u32 i = 0; i < NAME_LEN; i++) vm_w8(p + P_NAME + i, i < name.size() ? (u8)name[i] : 0);
        if (!d->country.empty())
            for (u32 i = 0; i < 4; i++) vm_w8(p + P_COUNTRY + i, i < d->country.size() ? (u8)d->country[i] : 0);
        const int bonus = rival_bonus(*d);
        if (d->braking) vm_w8(p + P_BRAKING, (u8)std::min(200, d->braking + bonus));
        if (d->cornering) vm_w8(p + P_CORNERING, (u8)std::min(200, d->cornering));  // rival growth adds to braking only
        if (d->accel) vm_w8(p + P_ACCEL, (u8)d->accel);
        if (d->starting) vm_w8(p + P_STARTING, (u8)d->starting);
        vm_w8(p + P_LEVEL, 0);
    }
    const int skill = g_settings.ai_skill;
    if (skill > 0) {
        if (vm_r8(p + P_BRAKING) < skill) vm_w8(p + P_BRAKING, (u8)skill);
        if (vm_r8(p + P_CORNERING) < skill) vm_w8(p + P_CORNERING, (u8)skill);
        vm_w8(p + P_ACCEL, 100);
        vm_w8(p + P_STARTING, 100);
        vm_w8(p + P_LEVEL, 0);
    }
    if (vm_r8(p + P_BRAKING) > MAX_BRAKING) vm_w8(p + P_BRAKING, (u8)MAX_BRAKING);
    if (vm_r8(p + P_CORNERING) > MAX_CORNERING) vm_w8(p + P_CORNERING, (u8)MAX_CORNERING);
}

bool slot_has_ai(u32 slot) {
    for (u32 k = 0; k < 4; k++) {
        if (!vm_r8(slot + SLOT_DRIVER_OK + k)) continue;
        const u32 p = vm_r32(slot + SLOT_DRIVERS + k * 8);
        if (ok(p, P_TYPE + 4) && (vm_r32(p + P_TYPE) >> 28) == 1) return true;
    }
    return false;
}

// The roster driver d on every AI driver copy of a slot (the first driver holder and the active one).
void apply_slot(u32 slot, const Driver* d) {
    for (u32 k = 0; k < 4; k++)
        if (vm_r8(slot + SLOT_DRIVER_OK + k)) apply(slot + SLOT_DRIVERS + k * 8, k == 0 ? d : nullptr);
    if (vm_r8(slot + SLOT_ACTIVE_OK)) apply(slot + SLOT_ACTIVE, d);
}

int slot_index(u32 slot) {
    const int i = entry_index(slot);
    if (i >= 0) return i;
    return g_race.slot_base && slot >= g_race.slot_base && (slot - g_race.slot_base) % 216 == 0 ? (int)((slot - g_race.slot_base) / 216) : -1;
}

// PP-matched seats: once every AI slot of the grid has its car, the rivals move to the AI seats whose car PP is
// nearest yours (a rival swaps names and skills with the roster driver in that seat).
void match_rivals_to_pp() {
    const auto& list = roster();
    if (list.empty() || g_race.order.empty() || !g_race.player_slot) return;
    const float mine = g_race.pp.count(g_race.player_slot) ? g_race.pp[g_race.player_slot] : 0;
    if (mine <= 0) {
        LOGW("opponents: your car's PP isn't known at grid setup, rivals keep their seats");
        return;
    }
    const size_t n = g_race.slots.size();
    auto drv = [&](size_t i) -> const Driver& { return list[g_race.order[i % g_race.order.size()]]; };
    std::vector<std::pair<float, size_t>> seats;  // (PP gap, seat)
    std::vector<size_t> rivals;
    for (size_t i = 0; i < n && i < g_race.order.size(); i++) {
        const float pp = g_race.pp.count(g_race.slots[i]) ? g_race.pp[g_race.slots[i]] : 0;
        if (pp > 0) seats.push_back({std::fabs(pp - mine), i});
        if (drv(i).rival) rivals.push_back(i);
    }
    // Outclassed: when even the slowest AI car is more than OUTCLASSED_PP above yours, "nearest your PP" would mean the
    // slowest cars of the field, so the rivals take the fastest cars instead (Kyle's choice, 2026-11-09).
    float slowest = 1e9f;
    for (const auto& s : seats) slowest = std::min(slowest, g_race.pp[g_race.slots[s.second]]);
    const bool outclassed = !seats.empty() && slowest - mine > OUTCLASSED_PP;
    if (outclassed)
        for (auto& s : seats) s.first = -g_race.pp[g_race.slots[s.second]];  // fastest first
    std::stable_sort(seats.begin(), seats.end());
    if (seats.size() > rivals.size()) seats.resize(rivals.size());
    if (outclassed) LOGI("opponents: your car (PP %.0f) is outclassed (slowest AI car PP %.0f): rivals take the fastest cars", mine, slowest);
    std::vector<size_t> spare;  // rivals not in a target seat
    for (size_t r : rivals)
        if (std::none_of(seats.begin(), seats.end(), [&](const auto& s) { return s.second == r; })) spare.push_back(r);
    for (const auto& s : seats) {
        if (drv(s.second).rival || spare.empty()) continue;
        const size_t from = spare.back();
        spare.pop_back();
        std::swap(g_race.order[s.second], g_race.order[from]);
        apply_slot(g_race.slots[s.second], &drv(s.second));
        apply_slot(g_race.slots[from], &drv(from));
    }
    g_race.rival_at.clear();
    for (size_t i = 0; i < n && i < g_race.order.size(); i++) {
        const int idx = slot_index(g_race.slots[i]);
        const float pp = g_race.pp.count(g_race.slots[i]) ? g_race.pp[g_race.slots[i]] : 0;
        LOGI("opponents: seat %d PP %.1f %s%s", idx, pp, drv(i).name.c_str(), drv(i).rival ? " (rival)" : "");
        if (drv(i).rival && idx >= 0) g_race.rival_at[idx] = drv(i).name;
    }
    LOGI("opponents: your seat %d PP %.1f", g_race.player, mine);
}

// The race's event turned out to be a championship only after its grid was set up (on the Novice Championship the
// event calls come ~0.1 s after the entries): every rival not on the grid yet takes an AI seat now, still during the
// race's loading, and the rivals move to the seats nearest your PP again.
void upgrade_to_all_rivals() {
    const auto& list = roster();
    if (list.empty() || g_race.order.empty() || g_race.slots.empty()) return;
    std::vector<int> rivals;
    for (size_t i = 0; i < list.size(); i++)
        if (list[i].rival) rivals.push_back((int)i);
    size_t on_grid = 0;
    for (size_t i = 0; i < g_race.slots.size() && i < g_race.order.size(); i++) on_grid += list[g_race.order[i]].rival;
    if (on_grid >= rivals.size() || on_grid >= g_race.slots.size()) return;
    // keep the drivers already seated, but the first seats that hold a non-rival take the missing rivals
    std::vector<int> order(g_race.order.begin(), g_race.order.begin() + std::min(g_race.slots.size(), g_race.order.size()));
    load_rivals();
    for (int r : rivals) {
        if (std::find(order.begin(), order.end(), r) != order.end()) continue;
        for (size_t s = 0; s < order.size(); s++)
            if (!list[order[s]].rival) {
                order[s] = r;
                g_rival_races[list[r].name]++;
                break;
            }
    }
    save_rivals();
    for (int i : g_race.order)  // the rest of the shuffle after the seated drivers, none twice
        if (std::find(order.begin(), order.end(), i) == order.end()) order.push_back(i);
    g_race.order = order;
    for (size_t s = 0; s < g_race.slots.size(); s++) apply_slot(g_race.slots[s], &list[g_race.order[s]]);
    g_race.rival_at.clear();
    for (size_t s = 0; s < g_race.slots.size(); s++)
        if (list[g_race.order[s]].rival) {
            const int idx = slot_index(g_race.slots[s]);
            if (idx >= 0) g_race.rival_at[idx] = list[g_race.order[s]].name;
        }
    LOGI("opponents: championship found after the grid was set up: %zu rival(s) now on the grid", g_race.rival_at.size());
    if (g_race.player_slot) match_rivals_to_pp();  // (it leaves seats alone when their cars' PP isn't known)
}
}  // namespace

// From the event calls: a championship whose grid was set up within the last few seconds gets all rivals.
void opponents_event_known() {
    if (!g_settings.ai_roster || GetTickCount64() - g_race.last_ms > 5000) return;
    if (series_races() > 1) upgrade_to_all_rivals();
}

// The event's GameParameter data: removeEntriesByEntryGenerate (f_0034a454) and reduceMemoryForRace (f_0034215c)
// get it as r3 just before or just after the grid is set up. Link-time wraps (tools/gen_ninja.py).
u32 g_game_param;
u64 g_game_param_ms;
extern "C" void __real__Z10f_0034a454R10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_0034a454R10PPUContextPh(PPUContext& c, u8* m) {
    g_game_param = (u32)c.r[3];
    g_game_param_ms = GetTickCount64();
    opponents_event_known();
    __real__Z10f_0034a454R10PPUContextPh(c, m);
}
extern "C" void __real__Z10f_0034215cR10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_0034215cR10PPUContextPh(PPUContext& c, u8* m) {
    g_game_param = (u32)c.r[3];
    g_game_param_ms = GetTickCount64();
    opponents_event_known();
    __real__Z10f_0034215cR10PPUContextPh(c, m);
}

// The race's RaceParameter: the race scripts read its race_limit_laps (Adhoc native f_0015619c, which calls the getter
// f_004637a8 or the setter f_00464ff8 with the RaceParameter handle) shortly before the entries are set up. The data
// block of the last one read is kept; laps u16 +8 and minutes u16 +10 are read when the grid is set up. Read only:
// the block is the script's copy, so writing it doesn't change the race.
namespace {
thread_local bool g_in_laps_native;
u32 g_script_rp;
void note_rp(u32 handle) {
    const u32 impl = ok(handle) ? vm_r32(handle) : 0;
    if (ok(impl, 12)) g_script_rp = impl;
}
}  // namespace
extern "C" void __real__Z10f_0015619cR10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_0015619cR10PPUContextPh(PPUContext& c, u8* m) {
    g_in_laps_native = true;
    __real__Z10f_0015619cR10PPUContextPh(c, m);
    g_in_laps_native = false;
}
extern "C" void __real__Z10f_004637a8R10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_004637a8R10PPUContextPh(PPUContext& c, u8* m) {
    if (g_in_laps_native) note_rp((u32)c.r[3]);
    __real__Z10f_004637a8R10PPUContextPh(c, m);
}
// The same for race_limit_minute (native f_00155e34: getter f_004637b4, setter f_00464fec): a timed race's script
// reads the minutes, not the laps (Apricot Hill 20-Minute Challenge, tested 2026-11-09).
extern "C" void __real__Z10f_00155e34R10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_00155e34R10PPUContextPh(PPUContext& c, u8* m) {
    g_in_laps_native = true;
    __real__Z10f_00155e34R10PPUContextPh(c, m);
    g_in_laps_native = false;
}
extern "C" void __real__Z10f_004637b4R10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_004637b4R10PPUContextPh(PPUContext& c, u8* m) {
    if (g_in_laps_native) note_rp((u32)c.r[3]);
    __real__Z10f_004637b4R10PPUContextPh(c, m);
}
extern "C" void __real__Z10f_00464fecR10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_00464fecR10PPUContextPh(PPUContext& c, u8* m) {
    if (g_in_laps_native) note_rp((u32)c.r[3]);
    __real__Z10f_00464fecR10PPUContextPh(c, m);
}
extern "C" void __real__Z10f_00464ff8R10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_00464ff8R10PPUContextPh(PPUContext& c, u8* m) {
    if (g_in_laps_native) note_rp((u32)c.r[3]);
    __real__Z10f_00464ff8R10PPUContextPh(c, m);
}

void opponents_read_race_length() {
    const u32 rp = g_script_rp;
    if (!ok(rp, 12)) return;
    const int laps = vm_r16(rp + 8), minutes = vm_r16(rp + 10);
    if (laps > 999 || minutes > 1440) {
        LOGW("opponents: race length unreadable (rp %08x: %d laps, %d minutes)", rp, laps, minutes);
        return;
    }
    g_grid.rp = rp;
    g_grid.laps = laps;
    g_grid.minutes = minutes;
}

// ---- The game's own SQLite (statically linked) and its spec database ----
// Mapped from the game's lookup helper f_0059f808: prepare_v2 f_00c063d4 (db, sql, -1, &stmt, 0; the game keeps a cache,
// so the same SQL gives the same statement back), reset f_00bf1798 (stmt), bind_text f_00bf151c (stmt, 1, text, -1, 0),
// step f_00c065f4 (stmt) -> 100 for a row, column_type f_00bf158c (stmt, col: 1 int, 2 float, 3 text, 5 null),
// column_double f_00bf16b4 (result in f1). The spec database handle is [0x016e48a8].
namespace {
const u32 F_SQL_PREPARE = 0x00c063d4, F_SQL_RESET = 0x00bf1798, F_SQL_BIND_TEXT = 0x00bf151c, F_SQL_STEP = 0x00c065f4,
          F_SQL_COLTYPE = 0x00bf158c, F_SQL_COLDOUBLE = 0x00bf16b4, SPEC_DB = 0x016e48a8;
u32 g_sql_buf;
struct RegSave {
    u64 r[32], lr, ctr;
    fpr f[32];
    u8 cr[32], so, ov, ca;
    u32 fpscr;
    explicit RegSave(const PPUContext& c) : lr(c.lr), ctr(c.ctr), so(c.so), ov(c.ov), ca(c.ca), fpscr(c.fpscr) {
        memcpy(r, c.r, sizeof(r)); memcpy(f, c.f, sizeof(f)); memcpy(cr, c.cr, sizeof(cr));
    }
    void restore(PPUContext& c) const {
        memcpy(c.r, r, sizeof(r)); memcpy(c.f, f, sizeof(f)); memcpy(c.cr, cr, sizeof(cr));
        c.lr = lr; c.ctr = ctr; c.so = so; c.ov = ov; c.ca = ca; c.fpscr = fpscr;
    }
};

// Stock PP of a car from GENERIC_CAR (ID = the car code), -1 if not found. Runs on the calling game thread.
float db_pp(PPUContext& c, u8* m, u32 id) {
    const u32 db = vm_r32(SPEC_DB);
    if (!ok(db)) return -1;
    if (!g_sql_buf) g_sql_buf = vm::alloc(vm::USER64K, 0x10000);
    if (!g_sql_buf) return -1;
    const RegSave keep(c);
    const char sql[] = "SELECT PP FROM GENERIC_CAR WHERE ID=?";
    memcpy(g_mem + g_sql_buf, sql, sizeof(sql));
    const u32 text = g_sql_buf + 0x100, out = g_sql_buf + 0x200;
    snprintf((char*)g_mem + text, 32, "%u", id);
    vm_w32(out, 0);
    float pp = -1;
    c.r[3] = db; c.r[4] = g_sql_buf; c.r[5] = (u64)-1; c.r[6] = out; c.r[7] = 0;
    ppu_call(c, m, F_SQL_PREPARE);
    const u32 stmt = vm_r32(out);
    if ((s32)c.r[3] == 0 && ok(stmt)) {
        c.r[3] = stmt; ppu_call(c, m, F_SQL_RESET);
        c.r[3] = stmt; c.r[4] = 1; c.r[5] = text; c.r[6] = (u64)-1; c.r[7] = 0; ppu_call(c, m, F_SQL_BIND_TEXT);
        c.r[3] = stmt; ppu_call(c, m, F_SQL_STEP);
        if ((s32)c.r[3] == 100) {
            c.r[3] = stmt; c.r[4] = 0; ppu_call(c, m, F_SQL_COLTYPE);
            const int type = (int)(s32)c.r[3];
            c.r[3] = stmt; c.r[4] = 0; ppu_call(c, m, F_SQL_COLDOUBLE);
            pp = type == 1 || type == 2 ? (float)c.f[1].d : -1;
        }
        c.r[3] = stmt; ppu_call(c, m, F_SQL_RESET);
    }
    keep.restore(c);
    return pp;
}

// AI cars: the race scripts pick them before the grid's drivers are set up. Each car is loaded through the
// CarParameter step f_003d4234 (handle, car code = GENERIC_CAR ID), called by the CarParameter native f_0019ccb8.
// Seen on Sunday Cup: Race 1: first a pool of candidates is loaded (each code once), then the chosen cars again, in
// grid order (entry 0, 1, ...), matching the starting grid screen. So the cars of the grid are the loads from the
// first repeated code on. Your own car's code is +0x7c of your slot's CarParameter (slot+0x60), as getCarCode reads.
struct CarLoad { u64 ms; u32 id; float pp; };
std::vector<CarLoad> g_loads;
std::vector<CarLoad> g_grid_cars;  // the race's AI cars in entry order, from the loads
}  // namespace
extern "C" void __real__Z10f_003d4234R10PPUContextPh(PPUContext& c, u8* m);
extern "C" void __wrap__Z10f_003d4234R10PPUContextPh(PPUContext& c, u8* m) {
    if (g_settings.ai_roster) {
        const u32 id = (u32)c.r[4];
        const u64 now = GetTickCount64();
        if (!g_loads.empty() && now - g_loads.back().ms > 15000) g_loads.clear();  // an older batch
        if (id && id < 100000 && g_loads.size() < 200) g_loads.push_back({now, id, db_pp(c, m, id)});
    }
    __real__Z10f_003d4234R10PPUContextPh(c, m);
}

// At a new race: the loads from the first repeated car code on are the grid's AI cars.
void opponents_take_grid_cars() {
    g_grid_cars.clear();
    if (g_loads.empty() || GetTickCount64() - g_loads.back().ms > 30000) return;
    size_t from = g_loads.size();
    for (size_t i = 1; i < g_loads.size() && from == g_loads.size(); i++)
        for (size_t k = 0; k < i; k++)
            if (g_loads[k].id == g_loads[i].id) { from = i; break; }
    if (from == g_loads.size()) {
        LOGI("opponents: %zu car loads with no repeat; seats' cars not known, rivals keep their seats", g_loads.size());
        g_loads.clear();
        return;
    }
    g_grid_cars.assign(g_loads.begin() + from, g_loads.end());
    g_loads.clear();
    std::string s;
    for (const auto& l : g_grid_cars) { char b[32]; snprintf(b, sizeof(b), " %u (PP %.0f)", l.id, l.pp); s += b; }
    LOGI("opponents: AI cars in entry order:%s", s.c_str());
}

thread_local u32 g_opponents_car;  // the car argument of f_001d8904 (kept by the wrapper; not used)
thread_local u32 g_opponents_set;  // the entry set it is added to: [[set]+48] = races in the series

void opponents_entry_slot(PPUContext& c, u8* m, u32 slot, u32 car, u32 drivers) {
    (void)car; (void)drivers;
    if ((g_settings.ai_skill <= 0 && !g_settings.ai_roster) || !ok(slot, SLOT_ACTIVE + 4)) return;
    if (g_settings.ai_roster) race_check();
    // Yours is the slot whose active driver (slot+0x98) is not an AI driver (your slot also holds an AI-type driver
    // copy, so "has an AI driver" alone isn't enough).
    const u32 active = vm_r8(slot + SLOT_ACTIVE_OK) && ok(slot + SLOT_ACTIVE) ? vm_r32(slot + SLOT_ACTIVE) : 0;
    const bool human = slot == g_race.player_slot || (ok(active + P_TYPE) && (vm_r32(active + P_TYPE) >> 28) != 1);
    const bool ai = slot_has_ai(slot) && !human;
    const Driver* d = g_settings.ai_roster && ai ? driver_for(slot) : nullptr;
    if (g_settings.ai_roster) {
        // Entries of a race sit 216 bytes apart from entry 0 (from the entry set when it's known, else the lowest slot
        // seen).
        if (g_race.slot_base == 0 || slot < g_race.slot_base) g_race.slot_base = slot;
        const int idx = slot_index(slot);
        if (d && d->rival && idx >= 0) g_race.rival_at[idx] = d->name;
        if (human && idx >= 0) { g_race.player = idx; g_race.player_slot = slot; }
        // PP of this seat's car: AI seats take the race's AI cars in the order their slots are set up; yours comes
        // from your car's code. Stock PP from GENERIC_CAR (tuning isn't counted).
        float pp = 0;
        if (human) {
            const u32 impl = ok(slot + 0x60) ? vm_r32(slot + 0x60) : 0, code = ok(impl + 0x7c) ? vm_r32(impl + 0x7c) : 0;
            if (code && code < 100000) pp = g_race.pp[slot] > 0 ? g_race.pp[slot] : db_pp(c, m, code);
            if (g_race.pp[slot] <= 0) LOGI("opponents: your car %u, PP %.1f", code, pp);
        } else if (ai) {
            for (size_t i = 0; i < g_race.slots.size(); i++)
                if (g_race.slots[i] == slot && i < g_grid_cars.size()) pp = g_grid_cars[i].pp;
        }
        g_race.pp[slot] = pp;
    }
    apply_slot(slot, d);
    // Once your seat and every AI seat's car are known, the rivals move to the seats nearest your PP. This is still
    // during the grid setup, so the skills they take with them are the ones the race uses.
    if (g_settings.ai_roster && g_race.player_slot && !g_grid_cars.empty() && g_race.slots.size() == g_grid_cars.size())
        match_rivals_to_pp();
}

// Head-to-head: from the in-race RTA widget's update (its descriptor is chained, so the HUD's own hook still runs), the
// moment you cross the line on your last lap every rival on the grid is counted as ahead of or behind you.
// Racer status = iface vtbl+40(entry index); its vtbl+40 = lap being driven (1 on lap one), +32 = position (0 first).
// Total laps come from the telemetry function f_00204bbc (packet +60), as hud.cpp reads them.
// Known gap: in about 3 of 12 test runs the game never called the RTA widget update, so nothing was recorded.
namespace {
const u32 DESC_RTA = 0x015e7098, F_TELEMETRY = 0x00204bbc;
u32 g_rta_next, g_packet;
u64 g_tick_us;
std::atomic_flag g_tick_lock = ATOMIC_FLAG_INIT;

u32 vcall(PPUContext& c, u8* m, u32 obj, u32 slot, u32 arg = 0) {
    const u32 vt = ok(obj) ? vm_r32(obj) : 0, opd = ok(vt + slot) ? vm_r32(vt + slot) : 0;
    if (!ok(opd, 8)) return 0;
    c.r[3] = obj; c.r[4] = arg; c.r[2] = vm_r32(opd + 4);
    ppu_call(c, m, vm_r32(opd));
    return (u32)c.r[3];
}

void record_tick(PPUContext& c, u8* m) {
    if (g_race.recorded || g_race.player < 0 || g_race.rival_at.empty()) return;
    const u64 now = host_time_us();
    if (now - g_tick_us < 250000 || g_tick_lock.test_and_set()) return;
    g_tick_us = now;
    const u64 r2 = c.r[2], r3 = c.r[3], r4 = c.r[4], r5 = c.r[5];
    const u32 self = (ok((u32)r3 + 12) ? vm_r32((u32)r3 + 12) : 0) - 0xb18;
    const u32 iface = ok(self + 0x20b50) ? vm_r32(self + 0x20b50) : 0, race = ok(self + 2676) ? vm_r32(self + 2676) : 0;
    if (!g_packet) g_packet = vm::alloc(vm::USER64K, 0x10000);
    if (iface && race && g_packet) {
        memset(g_mem + g_packet, 0, 184);
        c.r[3] = g_packet; c.r[4] = iface; c.r[5] = race;
        ppu_call(c, m, F_TELEMETRY);
        const int total = (int)vm_r32(g_packet + 60);
        const u32 me = vcall(c, m, iface, 40, (u32)g_race.player);
        const int lap = me ? (int)vcall(c, m, me, 40) : 0;
        // You have finished: in a lap race when your lap counter passes the total. A timed race reports 0 total laps,
        // so there it is your first line crossing once the time limit has passed since the start (the race's rule:
        // after the time runs out, each car finishes at its next crossing). Host time stands in for the race clock (the
        // telemetry packet has none); tested on Apricot Hill 20-Minute Challenge, where it matched the results screen.
        if (lap >= 1 && !g_race.start_us) g_race.start_us = now;
        const bool timed = total == 0 && g_grid.minutes > 0;
        const bool time_up = timed && g_race.start_us && now - g_race.start_us >= (u64)g_grid.minutes * 60000000ull;
        const bool crossed = lap > g_race.last_lap && g_race.last_lap >= 1;
        const bool went_back = lap < g_race.last_lap;  // a replay or a restart: stop listening for this race
        g_race.last_lap = lap;
        if (went_back) {
            LOGI("opponents: lap counter went back, no record for this race");
            g_race.recorded = true;
        } else if ((total > 0 && lap > total) || (time_up && crossed)) {  // you have just finished
            const int my_pos = (int)vcall(c, m, me, 32);
            load_rivals();
            for (const auto& kv : g_race.rival_at) {
                const u32 rs = vcall(c, m, iface, 40, (u32)kv.first);
                if (!rs) continue;
                const int pos = (int)vcall(c, m, rs, 32);
                Record& r = g_rival_record[kv.second];
                (pos < my_pos ? r.ahead : r.behind)++;
                LOGI("opponents: rival %s finished %s you (%d vs %d)", kv.second.c_str(), pos < my_pos ? "ahead of" : "behind", pos + 1, my_pos + 1);
            }
            save_rivals();
            g_race.recorded = true;
        }
    }
    c.r[2] = r2; c.r[3] = r3; c.r[4] = r4; c.r[5] = r5;
    g_tick_lock.clear();
}

void hook_rta(PPUContext& c, u8* m) {
    record_tick(c, m);
    ppu_call(c, m, g_rta_next);
}
}  // namespace

void opponents_init() {
    if (!g_settings.ai_roster || g_rta_next) return;
    g_rta_next = vm_r32(DESC_RTA);  // the game's widget update, or the HUD's hook in front of it
    vm_w32(DESC_RTA, vm_r32(ppu_register_host_fn(hook_rta)));
    LOGI("opponents: head-to-head record on");
}
