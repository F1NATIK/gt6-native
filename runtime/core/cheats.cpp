// Single-player cheats chosen in the launcher (off unless the ini turns them on).
//
// GT6's game logic is Adhoc script. Every script method is an mCode object: a guest array of pointers
// to instruction records, each {opcode << 24 | source line, operands...}. A jump's operand is an index
// into that array, so a cheat can append instructions to a copy of the array and send the first
// entry there, without moving anything. Only modules that stay loaded for the whole run are patched,
// so the game never frees the copies.
//
// Nothing here is online-aware because nothing can be online: runtime/hle/sys_net.cpp has no real
// sockets, every connection fails.
#include "core/cheats.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "core/common.h"
#include "core/memory.h"
#include "core/settings.h"

namespace {

const u32 MCODE_VTABLE = 0x015d9a70;
const u32 HEAP_LO = 0x50000000, HEAP_HI = 0x60000000;
enum : u32 { OP_ATTR_PUSH = 0x03, OP_JUMP = 0x0d, OP_INT = 0x0c, OP_JUMP_IF_FALSE = 0x0f, OP_ATTR_EVAL = 0x25, OP_VAR = 0x26,
             OP_BINARY = 0x05, OP_RETURN = 0x37, OP_POP = 0x39, OP_BOOL = 0x41, OP_CALL = 0x06, OP_POP_RESULT = 0x36, OP_AND_ALSO = 0x3f, OP_STRING = 0x1d };

// Fields of a script method, relative to its name pointer.
enum : u32 { M_STACK = 0xFFFFFFF0, M_FILE = 0xFFFFFFFC, M_NAME = 0, M_BEGIN = 16, M_END = 20, M_CAP = 24, M_VTABLE = 28 };

bool guest_str_is(u32 a, const char* want) {
    size_t n = strlen(want);
    return a && vm::is_committed(a, (u32)n + 1) && !memcmp(g_mem + a, want, n) && g_mem[a + n] == 0;
}

// The game can release heap pages while this runs, so the scan copies memory through a call that
// fails rather than faulting.
bool safe_read(u32 a, void* out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), g_mem + a, out, n, &got) && got == n;
}

std::string safe_str(u32 a) {
    char s[128] = {};
    if (!a || a >= 0xFFFF0000u || !safe_read(a, s, sizeof(s) - 1)) return {};
    return s;
}

u64 g_scan_chunks;  // diagnostics: 64 KB pieces of the script heap read (GT6_CHEAT_SCAN=log)

// Every loaded method of scripts/gt6, "<file>:<name>" -> the address of its name pointer.
std::map<std::string, u32> g_methods;

void scan_methods() {
    static std::vector<u8> chunk(0x10000);
    for (u32 a = HEAP_LO; a < HEAP_HI; a += 0x10000) {
        // (the runtime's own record of committed pages: VirtualQuery on the 4 GB write-watched reservation is slow, and
        // 4096 of them a pass held up the renderer's write-watch calls for milliseconds, ten times a second)
        if (!vm::is_committed(a, 0x10000)) continue;
        if (!safe_read(a, chunk.data(), chunk.size())) continue;
        g_scan_chunks++;
        for (u32 o = 0; o + 4 <= (u32)chunk.size(); o += 4) {
            if (ld32(chunk.data(), o) != MCODE_VTABLE || a + o < M_VTABLE + 4) continue;
            u32 m = a + o - M_VTABLE, f[3];
            if (!safe_read(m - 4, f, 8) || !safe_read(m + M_BEGIN, f + 2, 4) || !f[2]) continue;
            std::string file = safe_str(ld32((u8*)f, 0));
            if (file.rfind("scripts/gt6/", 0)) continue;
            g_methods[file + ":" + safe_str(ld32((u8*)f, 4))] = m;
        }
    }
}

// The script method `name` of source file `file` (as of the last scan), 0 if not loaded.
u32 find_method(const char* file, const char* name) {
    auto it = g_methods.find(std::string(file) + ":" + name);
    return it == g_methods.end() ? 0 : it->second;
}

// A record of this method with the opcode whose first operand list names `sym`: instructions are
// borrowed from the game's own code, so their internal form never has to be built here.
u32 find_instr(u32 m, u32 op, const char* sym) {
    for (u32 p = vm_r32(m + M_BEGIN), e = vm_r32(m + M_END); p < e; p += 4) {
        u32 i = vm_r32(p);
        if (vm_r32(i) >> 24 != op) continue;
        u32 begin = vm_r32(i + 8), end = vm_r32(i + 12);
        if (begin && end > begin && end - begin < 16 && guest_str_is(vm_r32(vm_r32(begin) + 4), sym)) return i;
    }
    return 0;
}

// The binary operator record of this method for `sym` (its operand is the name directly).
u32 find_binary(u32 m, const char* sym) {
    for (u32 p = vm_r32(m + M_BEGIN), e = vm_r32(m + M_END); p < e; p += 4) {
        u32 i = vm_r32(p);
        if (vm_r32(i) >> 24 == OP_BINARY && guest_str_is(vm_r32(vm_r32(i + 4) + 4), sym)) return i;
    }
    return 0;
}

u32 g_arena, g_arena_left;
u32 arena_alloc(u32 size) {
    if (size > g_arena_left) {
        g_arena = vm::alloc(vm::USER64K, 0x10000);
        g_arena_left = g_arena ? 0x10000 : 0;
        if (size > g_arena_left) return 0;
    }
    u32 r = g_arena;
    g_arena += size;
    g_arena_left -= size;
    return r;
}

u32 make2(u32 op, u32 operand) {
    u32 r = arena_alloc(8);
    if (r) {
        vm_w32(r, op << 24);
        vm_w32(r + 4, operand);
    }
    return r;
}

// Runs `extra` just before instruction `at` of the method. `extra` is built by the callback, which
// receives the index its code will start at (jumps inside it are absolute indexes).
template <class Build>
bool insert_at(u32 m, u32 at, Build build) {
    u32 begin = vm_r32(m + M_BEGIN), end = vm_r32(m + M_END);
    u32 count = (end - begin) / 4;
    std::vector<u32> extra;
    build(count, extra);
    extra.push_back(vm_r32(begin + at * 4));
    u32 back = make2(OP_JUMP, at + 1);
    u32 to = make2(OP_JUMP, count);
    extra.push_back(back);
    u32 total = count + (u32)extra.size();
    u32 code = arena_alloc(total * 4);
    if (!code || !back || !to) return false;
    for (u32 i = 0; i < count; i++) vm_w32(code + i * 4, vm_r32(begin + i * 4));
    for (u32 i = 0; i < (u32)extra.size(); i++) vm_w32(code + (count + i) * 4, extra[i]);
    vm_w32(code + at * 4, to);
    // the end first: a call running right now only ever indexes within what it already knew
    vm_w32(m + M_END, code + total * 4);
    vm_w32(m + M_CAP, code + total * 4);
    vm_w32(m + M_BEGIN, code);
    return true;
}

// Credits: if self.cash is below the chosen amount, raise it (when the save is applied, and before
// each payment, so buying never runs out). Payments check cash against the bank book ledger, so this
// writes both, as addCash does:
//   if (amount > self.cash) { self.writeBankBook(self.cash, amount - self.cash, amount); self.cash = amount; }
bool patch_credits(int amount) {
    const char* file = "scripts/gt6/global_status/UserProfile.ad";
    u32 apply = find_method(file, "apply"), pay = find_method(file, "payCash"), check = find_method(file, "checkCashOverLimit"),
        add = find_method(file, "addCash"), total = find_method(file, "addTotalPay");
    if (!apply || !pay || !check || !add || !total) return false;
    // (a variable record holds its stack slot, so "self" has to come from the method being patched)
    u32 self = find_instr(apply, OP_VAR, "self"), self2 = find_instr(pay, OP_VAR, "self"),
        read = find_instr(check, OP_ATTR_EVAL, "cash"), gt = find_binary(check, "__gt__"), sub = find_binary(total, "__sub__"),
        write = find_instr(add, OP_ATTR_PUSH, "cash"), book = find_instr(add, OP_ATTR_EVAL, "writeBankBook");
    u32 pop = 0, pop_call = 0, call3 = 0;
    for (u32 p = vm_r32(add + M_BEGIN), e = vm_r32(add + M_END); p < e; p += 4) {
        u32 i = vm_r32(p), op = vm_r32(i) >> 24;
        if (op == OP_POP && !pop) pop = i;
        if (op == OP_POP_RESULT && !pop_call) pop_call = i;
        if (op == OP_CALL && vm_r32(i + 4) == 3 && !call3) call3 = i;
    }
    u32 value = make2(OP_INT, (u32)amount);
    if (!self || !self2 || !read || !gt || !sub || !write || !book || !pop || !pop_call || !call3 || !value) {
        return false;  // still loading (or a different script: cheats_start gives up after a while)
    }
    for (u32 m : {apply, pay}) {
        u32 me = m == apply ? self : self2;
        // the deepest point below needs 5 stack entries: the method's own count is at M_STACK
        if (vm_r32(m + M_STACK) < 5) vm_w32(m + M_STACK, 5);
        bool ok = insert_at(m, 0, [&](u32 at, std::vector<u32>& x) {
            u32 skip = make2(OP_JUMP_IF_FALSE, at + 20);  // past the assignment
            x.insert(x.end(), {value, me, read, gt, skip,
                               me, book, me, read, value, me, read, sub, value, call3, pop_call,
                               value, me, write, pop});
        });
        if (!ok) LOGW("cheat credits: out of guest memory");
    }
    LOGI("cheat: credits raised to at least %d", amount);
    return true;
}

// scripts/gt6/util modules load and unload with the menus, so a record borrowed from one is copied:
// {opcode, 0, list begin, list end, list capacity} plus the one-entry list naming the attribute.
u32 copy_list_record(u32 from) {
    u32 r = from ? arena_alloc(24) : 0;
    if (!r) return 0;
    vm_w32(r, vm_r32(from));
    vm_w32(r + 4, 0);
    vm_w32(r + 8, r + 20);
    vm_w32(r + 12, r + 24);
    vm_w32(r + 16, r + 24);
    vm_w32(r + 20, vm_r32(vm_r32(from + 8)));
    return r;
}

// Race rules: LaunchRaceUtil::setup(gp, ...) ends by calling setupRaceOperator(gp, ...), which hands the
// race to the engine; `event` (gp.event) is a local variable by then. The assignments run just before:
//   event.race_parameter.<attribute> = <value>;
bool patch_race() {
    const char* file = "scripts/gt6/LaunchRaceUtil.ad";
    const char* util = "scripts/gt6/util/GameParameterUtilImpl.ad";
    u32 setup = find_method(file, "setup"), pos = find_method(file, "setup_start_position"), battle = find_method(util, "createOnlineBattle");
    if (!setup || !pos || !battle) return false;
    u32 event = find_instr(setup, OP_VAR, "event"), rp_eval = find_instr(pos, OP_ATTR_EVAL, "race_parameter"), pop = 0,
        start = vm_r32(setup + M_BEGIN), at = 0;
    for (u32 p = start, e = vm_r32(setup + M_END); p < e; p += 4) {
        u32 i = vm_r32(p);
        if (vm_r32(i) >> 24 == OP_POP && !pop) pop = i;
        if (vm_r32(i) >> 24 == OP_VAR && !at && guest_str_is(vm_r32(vm_r32(vm_r32(i + 8)) + 4), "setupRaceOperator")) at = (p - start) / 4;
    }
    if (!event || !rp_eval || !pop || !at) return false;
    std::vector<u32> code;
    auto assign = [&](const char* attr, u32 value) {
        u32 write = copy_list_record(find_instr(battle, OP_ATTR_PUSH, attr));
        if (!write || !value) {
            LOGW("cheat race rules: no %s", attr);
            return false;
        }
        code.insert(code.end(), {value, event, rp_eval, write, pop});
        return true;
    };
    if (g_settings.cheat_no_damage) {
        // BehaviorDamageType::WEAK is what undamaged events use; a stronger type shows damage even with enable_damage off
        if (assign("enable_damage", make2(OP_BOOL, 0)) && assign("behavior_damage_type", make2(OP_INT, 0))) LOGI("cheat: no damage");
    }
    if (g_settings.cheat_no_wear) {
        u32 zero = make2(OP_INT, 0);  // RaceChangeConditionType::CONDITION_NOCHANGE
        // these go together: the Driving Options menu shows `accumulation` as its Consumption setting
        if (assign("consume_tire", zero) && assign("consume_fuel", zero) && assign("accumulation", make2(OP_BOOL, 0))) LOGI("cheat: no tyre wear or fuel use");
    }
    if (g_settings.cheat_no_penalties) {
        if (assign("penalty_level", make2(OP_INT, 0xFFFFFFFFu))) LOGI("cheat: no penalties");
    }
    if (!code.empty() && !insert_at(setup, at, [&](u32, std::vector<u32>& x) { x = code; })) LOGW("cheat race rules: out of guest memory");
    return true;
}

// Career tiers and menu items are locked behind TutorialUtil::isDone(category, name) milestones.
// With every milestone reported as done they open; the save's own progress is not changed.
bool patch_unlock() {
    u32 m = find_method("scripts/gt6/TutorialUtil.ad", "isDone");
    if (!m) return false;
    u32 end = vm_r32(m + M_END), ret = vm_r32(end - 4), yes = make2(OP_BOOL, 0x01000000);
    if (vm_r32(ret) >> 24 != OP_RETURN || !yes) return false;
    if (insert_at(m, 0, [&](u32, std::vector<u32>& x) { x.insert(x.end(), {yes, ret}); })) LOGI("cheat: everything unlocked");
    return true;
}

void patch_career_sql(u32 m);

bool record_is(u32 i, u32 op) { return vm_r32(i) >> 24 == op; }

bool list_names(u32 i, const char* sym) {
    u32 begin = vm_r32(i + 8);
    return begin && guest_str_is(vm_r32(vm_r32(begin) + 4), sym);
}

bool binary_is(u32 i, const char* sym) { return record_is(i, OP_BINARY) && guest_str_is(vm_r32(vm_r32(i + 4) + 4), sym); }

// The career page (projects/gt6/gtmode/CareerModeRoot.ad) locks an event two ways, and each test is a
// statement whose false branch is the unlocked path. Its first instruction becomes a jump to that path:
//   if (current_stars < info.NeedStar) ...
//   if (info.NeedFolderID > 0 && !isFolderCleared(info.NeedFolderID)) ...
void patch_career_method(u32 m) {
    u32 begin = vm_r32(m + M_BEGIN), count = (vm_r32(m + M_END) - begin) / 4;
    auto at = [&](u32 k) { return vm_r32(begin + k * 4); };
    for (u32 k = 0; k + 4 < count; k++) {
        u32 target = 0;
        if (record_is(at(k), OP_VAR) && record_is(at(k + 1), OP_VAR) && record_is(at(k + 2), OP_ATTR_EVAL) && list_names(at(k + 2), "NeedStar") &&
            binary_is(at(k + 3), "__lt__") && record_is(at(k + 4), OP_JUMP_IF_FALSE)) {
            target = vm_r32(at(k + 4) + 4);
        } else if (record_is(at(k), OP_VAR) && record_is(at(k + 1), OP_ATTR_EVAL) && list_names(at(k + 1), "NeedFolderID") &&
                   record_is(at(k + 2), OP_INT) && binary_is(at(k + 3), "__gt__") && record_is(at(k + 4), OP_AND_ALSO)) {
            u32 test = vm_r32(at(k + 4) + 4);
            if (test < count && record_is(at(test), OP_JUMP_IF_FALSE)) target = vm_r32(at(test) + 4);
        }
        if (!target || target >= count) continue;
        u32 jump = make2(OP_JUMP, target);
        if (jump) vm_w32(begin + k * 4, jump);
    }
}

// A new save has to buy the Honda FIT first: while the tutorial step gttop/get_first_car is in progress the
// dealership (projects/gt6/gtmode/CarDealerRoot.ad) points at that one car and blocks every other brand and
// car. Buying any car finishes the step (CarDeliveryRoot checks nothing about the car), so the block changes:
// every brand opens, and a car stays blocked only above PP 430, what the first races allow.
//   onInitialize: in that step, sets only force_focus_carcode_ (not force_focus_tuner_, the focus or the menu lock)
//   generate:     if (CarDealerRoot.force_focus_tuner_ != nil) ...  jumps to its false branch, should a pass miss onInitialize
//   init:         if (CarDealerRoot.force_focus_carcode_ == self.car_code_) (blink) else (block)
//                 becomes: if (431 > it.PP) (nothing) else (block)
void patch_dealer_method(u32 m) {
    u32 begin = vm_r32(m + M_BEGIN), count = (vm_r32(m + M_END) - begin) / 4;
    auto at = [&](u32 k) { return vm_r32(begin + k * 4); };
    auto set_jump = [&](u32 k, u32 target) {
        u32 jump = target < count ? make2(OP_JUMP, target) : 0;
        if (jump) vm_w32(begin + k * 4, jump);
    };
    u32 step_end = 0;  // where the first-car branch of onInitialize ends
    for (u32 k = 0; k + 4 < count; k++) {
        if (!step_end && record_is(at(k), OP_VAR) && record_is(at(k + 2), OP_STRING) && guest_str_is(vm_r32(at(k + 2) + 4), "get_first_car") &&
            record_is(at(k + 3), OP_CALL) && record_is(at(k + 4), OP_JUMP_IF_FALSE)) {
            step_end = vm_r32(at(k + 4) + 4);
        }
        if (step_end && k < step_end && record_is(at(k + 2), OP_ATTR_PUSH)) {
            if (list_names(at(k + 2), "force_focus_tuner_") && record_is(at(k), OP_VAR)) set_jump(k, k + 4);
            if (list_names(at(k + 2), "force_focus_carcode_") && record_is(at(k + 4), OP_VAR)) set_jump(k + 4, step_end);
        }
        if (record_is(at(k), OP_VAR) && record_is(at(k + 1), OP_ATTR_EVAL) && list_names(at(k + 1), "force_focus_tuner_") && binary_is(at(k + 3), "__ne__") &&
            record_is(at(k + 4), OP_JUMP_IF_FALSE)) {
            set_jump(k, vm_r32(at(k + 4) + 4));
        }
        if (k + 11 < count && record_is(at(k), OP_VAR) && record_is(at(k + 1), OP_ATTR_EVAL) && list_names(at(k + 1), "force_focus_carcode_") &&
            record_is(at(k + 3), OP_ATTR_EVAL) && list_names(at(k + 3), "car_code_") && binary_is(at(k + 4), "__eq__") && record_is(at(k + 5), OP_JUMP_IF_FALSE)) {
            u32 limit = make2(OP_INT, 431), it = find_instr(m, OP_VAR, "it"), pp = find_instr(m, OP_ATTR_EVAL, "PP"), gt = find_binary(m, "__gt__");
            u32 next = make2(OP_JUMP, k + 5), skip = make2(OP_JUMP, k + 11);  // over the blink, to the end of its block
            if (!limit || !it || !pp || !gt || !next || !skip) continue;
            if (vm_r32(m + M_STACK) < 4) vm_w32(m + M_STACK, 4);
            vm_w32(begin + (k + 6) * 4, skip);
            vm_w32(begin + (k + 4) * 4, next);
            vm_w32(begin + (k + 3) * 4, gt);
            vm_w32(begin + (k + 2) * 4, pp);
            vm_w32(begin + (k + 1) * 4, it);
            vm_w32(begin + k * 4, limit);
            static bool logged;
            if (!logged) LOGI("cheat: the first car can be any car up to PP 430");
            logged = true;
        }
    }
}

// Those modules are reloaded whenever their page opens, so this keeps looking for them. Each file name
// is read once a pass, which keeps a pass cheap (its address can hold another file's name in the next).
void scan_career() {
    static std::vector<u8> chunk(0x10000);
    enum { OTHER, CAREER, DEALER };
    std::map<u32, int> kinds;
    for (u32 a = HEAP_LO; a < HEAP_HI; a += 0x10000) {
        // (the runtime's own record of committed pages: VirtualQuery on the 4 GB write-watched reservation is slow, and
        // 4096 of them a pass held up the renderer's write-watch calls for milliseconds, ten times a second)
        if (!vm::is_committed(a, 0x10000)) continue;
        if (!safe_read(a, chunk.data(), chunk.size())) continue;
        g_scan_chunks++;
        for (u32 o = 0; o + 4 <= (u32)chunk.size(); o += 4) {
            if (ld32(chunk.data(), o) != MCODE_VTABLE || a + o < M_VTABLE + 4) continue;
            u32 m = a + o - M_VTABLE, f[2];
            if (!safe_read(m - 4, f, 8)) continue;
            u32 file = ld32((u8*)f, 0);
            auto known = kinds.find(file);
            int kind;
            if (known != kinds.end()) kind = known->second;
            else {
                std::string name = safe_str(file);
                kind = kinds[file] = name == "projects/gt6/gtmode/CareerModeRoot.ad" ? CAREER : name == "projects/gt6/gtmode/CarDealerRoot.ad" ? DEALER : OTHER;
            }
            if (kind == OTHER) continue;
            u32 begin = 0;
            if (!safe_read(m + M_BEGIN, &begin, 4) || !begin) continue;
            if (kind == DEALER) {
                if (g_settings.cheat_any_first_car) patch_dealer_method(m);
                continue;
            }
            if (g_settings.cheat_unlock_all) patch_career_method(m);
            patch_career_sql(m);
        }
    }
}
// Guest string as the scripts hold it: {length, length, flags} before the characters.
u32 make_string(const std::string& s, u32 flags) {
    u32 r = arena_alloc(((u32)s.size() + 16) & ~3u);
    if (!r) return 0;
    vm_w32(r, (u32)s.size());
    vm_w32(r + 4, (u32)s.size());
    vm_w32(r + 8, flags);
    memcpy(g_mem + r + 12, s.c_str(), s.size() + 1);
    return r + 12;
}

// One licence test or the coffee breaks, rather than everything: the page lists folders with
// SELECT F.*, L.<language> FROM t_event_folder F, ... so the query itself reports no requirement for
// the chosen folders. Licence folders are named license_<x>; a folder's Type is category*1000 + type*100,
// and type 3 is the coffee breaks (found by trying the values).
std::string career_override_sql() {
    std::string names;
    auto add = [&](bool on, const char* name) {
        if (on) names += (names.empty() ? "'" : ",'") + std::string(name) + "'";
    };
    add(g_settings.cheat_unlock_license_b, "license_b");
    add(g_settings.cheat_unlock_license_a, "license_a");
    add(g_settings.cheat_unlock_license_ib, "license_ib");
    add(g_settings.cheat_unlock_license_ia, "license_ia");
    add(g_settings.cheat_unlock_license_s, "license_s");
    std::string cond;
    if (!names.empty()) cond = "F.Name IN (" + names + ")";
    if (g_settings.cheat_unlock_coffee) cond += (cond.empty() ? "" : " OR ") + std::string("(F.Type/100)%10=3");
    if (cond.empty()) return {};
    return "SELECT F.*, CASE WHEN " + cond + " THEN 0 ELSE F.NeedStar END AS NeedStar, CASE WHEN " + cond +
           " THEN 0 ELSE F.NeedFolderID END AS NeedFolderID, L.";
}

void patch_career_sql(u32 m) {
    static const std::string sql = career_override_sql();
    static u32 text;
    if (sql.empty()) return;
    u32 begin = vm_r32(m + M_BEGIN), end = vm_r32(m + M_END);
    for (u32 p = begin; p < end; p += 4) {
        u32 i = vm_r32(p);
        if (!record_is(i, OP_STRING) || !guest_str_is(vm_r32(i + 4), "SELECT F.*, L.")) continue;
        if (!text) text = make_string(sql, vm_r32(vm_r32(i + 4) - 4));
        if (text) vm_w32(i + 4, text);
    }
}

// A licence test sits in the tier before it, and that tier opens on a career milestone. The tier opens
// with the licence's switch: TutorialUtil::isDone reports just those milestones as done.
bool patch_tiers() {
    const char* file = "scripts/gt6/TutorialUtil.ad";
    std::vector<const char*> keys;
    bool coffee = g_settings.cheat_unlock_coffee;  // there is a coffee break in every tier, so all of them open
    if (coffee || g_settings.cheat_unlock_license_a) keys.push_back("complete_career_n");
    if (coffee || g_settings.cheat_unlock_license_ib) keys.push_back("complete_career_b");
    if (coffee || g_settings.cheat_unlock_license_ia) keys.push_back("complete_career_a");
    if (coffee || g_settings.cheat_unlock_license_s) keys.push_back("complete_career_ib");
    if (coffee) keys.push_back("complete_career_ia");
    if (keys.empty()) return true;
    u32 m = find_method(file, "isDone"), eq = 0;
    if (!m) return false;
    u32 name = find_instr(m, OP_VAR, "name"), ret = vm_r32(vm_r32(m + M_END) - 4), yes = make2(OP_BOOL, 0x01000000);
    for (auto& e : g_methods) {
        if (e.first.rfind(file, 0)) continue;
        eq = find_binary(e.second, "__eq__");
        if (eq) break;
    }
    if (!name || !eq || !yes || !record_is(ret, OP_RETURN)) return false;
    u32 eq_rec = make2(OP_BINARY, vm_r32(eq + 4));
    if (vm_r32(m + M_STACK) < 4) vm_w32(m + M_STACK, 4);
    bool ok = insert_at(m, 0, [&](u32 at, std::vector<u32>& x) {
        for (const char* k : keys) {
            u32 text = make_string(k, 1), lit = text ? make2(OP_STRING, text) : 0;
            u32 skip = make2(OP_JUMP_IF_FALSE, at + (u32)x.size() + 6);
            x.insert(x.end(), {name, lit, eq_rec, skip, yes, ret});
        }
    });
    if (ok) LOGI("cheat: %u career tiers opened for licence tests", (unsigned)keys.size());
    return true;
}
// Login bonus. Online GT6 raised prize money for each day in a row you played (Update 1.02): 110, 130, 150, 170, then
// 200% from the fifth day. The game does it all in its scripts: projects/gt6/gtmode/GTModeRoot.ad checkLoginPresent
// steps user_profile.context.exp_factor through that table once a day, and GameContext.getBonusRatio() hands it to every
// prize (career, missions, quick races), the start menu's day badge and the prize dialog. Both only run when signed in
// online, and getBonusRatio throws away anything above 2.0, so offline there is never a bonus.
//
// Here GT6.exe keeps the day count itself (login_bonus.txt beside savedata, which the launcher's Home page reads too)
// with the game's own rules, and getBonusRatio returns today's figure. Kyle's table goes on past 200% to 250%:
const float kLoginBonus[] = {1.1f, 1.3f, 1.5f, 1.7f, 2.0f, 2.25f, 2.5f};
const int kLoginBonusSteps = (int)(sizeof(kLoginBonus) / sizeof(kLoginBonus[0]));

// Days since 1 Jan 1970 of today's local date.
int local_day() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    int y = t.wYear, m = t.wMonth, d = t.wDay;
    y -= m <= 2;
    const int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// Today's step in kLoginBonus. The game's rules (checkLoginPresent): the first day ever is step 0; again on the same
// day changes nothing; the next day goes one step up; after missing 1 to 3 days it goes down one step for each day
// missed; after 4 or more days (or a clock set back) it starts again at step 0.
int login_bonus_step(const std::string& home) {
    const std::string path = home + "login_bonus.txt";
    int day = 0, step = -1;
    if (FILE* f = fopen(path.c_str(), "r")) {
        char line[64];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "day=", 4)) day = atoi(line + 4);
            if (!strncmp(line, "step=", 5)) step = atoi(line + 5);
        }
        fclose(f);
    }
    const int today = local_day(), diff = today - day;
    if (step < 0 || step >= kLoginBonusSteps || day <= 0) step = 0;
    else if (diff == 0) return step;
    else if (diff == 1) step = std::min(step + 1, kLoginBonusSteps - 1);
    else if (diff >= 2 && diff <= 4) step = std::max(step - (diff - 1), 0);
    else step = 0;
    if (FILE* f = fopen(path.c_str(), "w")) {
        fprintf(f, "# Login bonus: the day GT6 last started (days since 1970, local time) and the bonus step that day.\n"
                   "# Steps 0-6 are 110, 130, 150, 170, 200, 225, 250%% prize money.\nday=%d\nstep=%d\n", today, step);
        fclose(f);
    }
    return step;
}

// getBonusRatio() becomes `return <bonus>;`. The float constant record is borrowed from the method's own `> 2.0` test.
bool patch_login_bonus(float bonus) {
    u32 m = find_method("scripts/gt6/global_status/GameContext.ad", "getBonusRatio");
    if (!m) return false;
    u32 float_op = 0, ret = 0;
    for (u32 p = vm_r32(m + M_BEGIN), e = vm_r32(m + M_END); p < e; p += 4) {
        u32 i = vm_r32(p), op = vm_r32(i) >> 24;
        if (!float_op && op != OP_INT && vm_r32(i + 4) == 0x40000000u) float_op = op;  // 2.0f
        if (op == OP_RETURN) ret = i;
    }
    if (!float_op || !ret) {
        LOGW("login bonus: getBonusRatio isn't laid out as expected (float %x, return %x)", float_op, ret);
        return true;  // (don't keep trying)
    }
    u32 bits;
    memcpy(&bits, &bonus, 4);
    u32 value = make2(float_op, bits);
    if (!value || !insert_at(m, 0, [&](u32, std::vector<u32>& x) { x.insert(x.end(), {value, ret}); })) {
        LOGW("login bonus: out of guest memory");
        return true;
    }
    LOGI("login bonus: prize money x%.2f today", bonus);
    return true;
}

// Debug: GT6_MEMDUMP=<s>,<s>,...: guest memory below RSX local (0xC0000000) to memdump_<s>.bin at
// those seconds after start, as records of (u32 address, u32 size, bytes), to read the game's
// scripts and data from outside.
void memdump(int seconds) {
    char name[64];
    snprintf(name, sizeof(name), "memdump_%d.bin", seconds);
    FILE* f = fopen(name, "wb");
    if (!f) return;
    u64 total = 0;
    for (u64 a = 0x10000; a < 0xC0000000ull;) {
        MEMORY_BASIC_INFORMATION mi{};
        if (!VirtualQuery(g_mem + a, &mi, sizeof(mi))) break;
        u64 next = (u64)((u8*)mi.BaseAddress - g_mem) + mi.RegionSize;
        if (mi.State == MEM_COMMIT && !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            u32 head[2] = {(u32)a, (u32)(next - a)};
            fwrite(head, 4, 2, f);
            fwrite(g_mem + a, 1, next - a, f);
            total += next - a;
        }
        a = next;
    }
    fclose(f);
    LOGI("memdump: %s, %llu MB", name, (unsigned long long)(total >> 20));
}

std::wstring wide(const std::string& s) {
    std::wstring w(s.size() + 1, 0);
    w.resize(MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), (int)w.size()));
    return w;
}

// Cheats end up in the player's save, so the saves as they were go to savedata_before_cheats the first
// time any cheat is on. That copy is never written again and the game does not look there.
void backup_saves(const std::string& home) {
    std::wstring src = wide(home + "savedata\\"), dst = wide(home + "savedata_before_cheats\\");
    if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (GetFileAttributesW(src.c_str()) == INVALID_FILE_ATTRIBUTES) return;
    CreateDirectoryW(dst.c_str(), nullptr);
    WIN32_FIND_DATAW dir;
    HANDLE d = FindFirstFileW((src + L"*").c_str(), &dir);
    if (d == INVALID_HANDLE_VALUE) return;
    do {
        if (!(dir.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || dir.cFileName[0] == L'.') continue;
        std::wstring from = src + dir.cFileName + L"\\", to = dst + dir.cFileName + L"\\";
        CreateDirectoryW(to.c_str(), nullptr);
        WIN32_FIND_DATAW file;
        HANDLE h = FindFirstFileW((from + L"*").c_str(), &file);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(file.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) CopyFileW((from + file.cFileName).c_str(), (to + file.cFileName).c_str(), TRUE);
        } while (FindNextFileW(h, &file));
        FindClose(h);
    } while (FindNextFileW(d, &dir));
    FindClose(d);
    LOGI("cheats: saves copied to savedata_before_cheats");
}

}  // namespace

void cheats_start(const std::string& hdd0) {
    if (const char* spec = getenv("GT6_MEMDUMP")) {
        std::string s = spec;
        std::thread([s] {
            u64 t0 = GetTickCount64();
            for (const char* p = s.c_str(); *p;) {
                int sec = atoi(p);
                while (GetTickCount64() - t0 < (u64)sec * 1000) Sleep(100);
                memdump(sec);
                const char* c = strchr(p, ',');
                if (!c) break;
                p = c + 1;
            }
        }).detach();
    }
    bool credits = g_settings.cheat_credits > 0;
    bool race = g_settings.cheat_no_damage || g_settings.cheat_no_wear || g_settings.cheat_no_penalties;
    bool unlock = g_settings.cheat_unlock_all;
    bool some = !career_override_sql().empty();
    bool first_car = g_settings.cheat_any_first_car;
    if (unlock || some || first_car) {
        // (GT6_CHEAT_SCAN=log: a line every 5 s with what a pass costs. It is about 2 ms for the 8 MB of script heap
        // in use; with VirtualQuery in it, it was 10 to 16 ms and dropped a frame in a busy race each time.)
        std::thread([] {
            const bool log = getenv("GT6_CHEAT_SCAN") != nullptr;
            u64 passes = 0, us = 0, last_log = host_time_us();
            for (;;) {
                const u64 t0 = host_time_us();
                scan_career();
                passes++;
                us += host_time_us() - t0;
                if (log && t0 - last_log > 5000000) {
                    LOGI("cheat scan: %llu passes (%.1f ms each, %llu MB read each)", (unsigned long long)passes, us / 1000.0 / passes, (unsigned long long)((g_scan_chunks << 16 >> 20) / passes));
                    g_scan_chunks = 0;
                    passes = us = 0;
                    last_log = t0;
                }
                Sleep(100);
            }
        }).detach();
    }
    // (the login bonus counts a day whenever the game starts, like signing in did)
    float bonus = g_settings.login_bonus ? kLoginBonus[login_bonus_step(hdd0 + "\\home\\00000001\\")] : 0.0f;
    if (!credits && !race && !unlock && !some && !first_car && !bonus) return;
    if (credits || race || unlock || some || first_car) backup_saves(hdd0 + "\\home\\00000001\\");
    // The scripts load once, early in boot; this is in time for the save data being applied.
    std::thread([credits, race, unlock, some, bonus]() mutable {
        u64 t0 = GetTickCount64();
        while (credits || race || unlock || some || bonus) {
            scan_methods();
            if (bonus && patch_login_bonus(bonus)) bonus = 0;
            if (credits && patch_credits(g_settings.cheat_credits)) credits = false;
            if (race && patch_race()) race = false;
            if (unlock && patch_unlock()) unlock = false;
            if (some && patch_tiers()) some = false;
            if (GetTickCount64() - t0 > 300000) {
                LOGW("cheats: scripts never loaded (credits %d, race rules %d, unlock %d, login bonus %d)", credits, race, unlock, bonus != 0);
                return;
            }
            Sleep(GetTickCount64() - t0 < 60000 ? 50 : 500);
        }
    }).detach();
}
