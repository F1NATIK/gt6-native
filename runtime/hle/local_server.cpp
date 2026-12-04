// The local_server setting: GT6 talks to GT6LocalServer on this PC, for the Track Path Editor. This file is
// the PSN side of it: the player counts as signed in, under the online id from the settings, with a ticket
// in the format of a real one (unsigned; GT6LocalServer only reads the id from it). Sockets are in
// sys_net.cpp, the network state in cellFs.cpp. With the setting off every function here behaves as an
// unimplemented import, which is what they all were before: a return value of 0 and nothing written.
#include <windows.h>

#include <mutex>

#include "core/hle.h"
#include "core/memory.h"
#include "core/settings.h"

void sysutil_post_call(u32 opd, std::initializer_list<u64> args);  // cellSysutil.cpp

namespace {

const u32 SERVER_FORMAT = 0x0163ef98;  // the online server's URL format string in EMAIN 1.22
const char SERVER_FORMAT_TEXT[] = "https://gt6.ps3.online.sce%c.gran-turismo.com";
const s32 NP_STATUS_OFFLINE = -1, NP_STATUS_ONLINE = 3, NP_EVENT_GOT_TICKET = 255;
const u32 NP_ERROR_INVALID_ARGUMENT = 0x8002AA03;

std::mutex g_mtx;
bool g_patched;
u32 g_cb, g_cb_arg;
std::vector<u8> g_ticket;
std::string g_service_id;

void put_be(std::vector<u8>& v, u64 x, int bytes) {
    for (int i = bytes - 1; i >= 0; i--) v.push_back((u8)(x >> (i * 8)));
}
// A ticket item: {u16 type, u16 length, value}. Types: 0 none, 1 u32, 2 u64, 4 text, 7 time, 8 binary.
void item(std::vector<u8>& v, u16 type, const void* data, u16 len) {
    put_be(v, type, 2);
    put_be(v, len, 2);
    const u8* p = (const u8*)data;
    v.insert(v.end(), p, p + len);
}
void item_num(std::vector<u8>& v, u16 type, u64 x) {
    u8 b[8];
    const int n = type == 1 ? 4 : 8;
    for (int i = 0; i < n; i++) b[i] = (u8)(x >> ((n - 1 - i) * 8));
    item(v, type, b, (u16)n);
}
u64 unix_ms() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10000 - 11644473600000ull;
}
const std::string& online_id() { return g_settings.online_id; }
u64 account_id() {  // the same number on every run, from the id
    u64 h = 0xcbf29ce484222325ull;
    for (char ch : online_id()) h = (h ^ (u8)ch) * 0x100000001b3ull;
    return h;
}

// Ticket 2.1: {u32 version, u32 size}, a body section (0x3000) and a footer section (0x3002).
void make_ticket(const std::string& service_id) {
    std::vector<u8> b;
    const u64 now = unix_ms();
    char serial[0x14] = {}, online[0x20] = {}, region[4] = {'g', 'b', 0, 0}, domain[4] = {'u', 'n', 0, 0}, service[0x18] = {};
    snprintf(serial, sizeof(serial), "%016llx", (unsigned long long)now);
    strncpy(online, online_id().c_str(), sizeof(online) - 1);
    strncpy(service, service_id.c_str(), sizeof(service) - 1);
    item(b, 8, serial, sizeof(serial));  // serial
    item_num(b, 1, 0x100);               // issuer
    item_num(b, 7, now);                 // issued
    item_num(b, 7, now + 3600000);       // expires
    item_num(b, 2, account_id());        // account
    item(b, 4, online, sizeof(online));  // online id: GT6LocalServer reads this, the sixth item
    item(b, 8, region, sizeof(region));
    item(b, 4, domain, sizeof(domain));
    item(b, 8, service, sizeof(service));
    item_num(b, 1, 0);  // status
    item(b, 0, nullptr, 0);
    item(b, 0, nullptr, 0);
    std::vector<u8> f;
    char sigtype[4] = {'n', 'o', 'n', 'e'}, sig[0x38] = {};
    item(f, 8, sigtype, sizeof(sigtype));
    item(f, 8, sig, sizeof(sig));
    std::vector<u8> t;
    put_be(t, 0x21010000, 4);
    put_be(t, 4 + b.size() + 4 + f.size(), 4);
    put_be(t, 0x3000, 2);
    put_be(t, b.size(), 2);
    t.insert(t.end(), b.begin(), b.end());
    put_be(t, 0x3002, 2);
    put_be(t, f.size(), 2);
    t.insert(t.end(), f.begin(), f.end());
    g_ticket = std::move(t);
    g_service_id = service_id;
}

void write_online_id(u32 p) {  // SceNpOnlineId {char data[16], char term, char dummy[3]}
    memset(vm_ptr(p), 0, 20);
    memcpy(vm_ptr(p), online_id().data(), std::min<size_t>(online_id().size(), 16));
}

// The /ap requests (login, courses) are built on Grim2's base URL, which nothing sets when the online
// servers aren't there: only the /init one is filled, from SERVER_FORMAT. The login asks for the ticket just
// before it needs the base, so copy it here, with the game's own setter f_0087e468(grim2, const string*).
// Grim2 config (EMAIN 1.22): the object at 016ed078, +48 its settings, there +0x38 init URL, +0x54 base URL.
void set_grim_base_url(PPUContext& c) {
    static bool done;
    const u32 GRIM2 = 0x016ed078, SET_BASE_URL = 0x0087e468, TOC = 0x01644f38;
    if (done || !g_patched || !vm_r8(GRIM2 + 56)) return;
    done = true;
    const u32 config = vm_r32(GRIM2 + 48);
    static u32 opd = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    vm_w32(opd, SET_BASE_URL);
    vm_w32(opd + 4, TOC);
    u64 keep[3] = {c.r[3], c.r[4], c.r[5]};
    ppu_call_opd(c, opd, {GRIM2, config + 0x38});
    c.r[3] = keep[0], c.r[4] = keep[1], c.r[5] = keep[2];
    LOGI("local server: Grim2 base URL set");
}

}  // namespace

// ---- cellRtc: server replies carry dates, and login fails if they can't be read ------------------
// Ticks: microseconds since 0001-01-01. CellRtcDateTime: u16 year, month, day, hour, minute, second, u32 microsecond.
namespace {

s64 days_from_civil(s64 y, int m, int d) {  // days since 0001-01-01
    y -= m <= 2;
    const s64 era = (y >= 0 ? y : y - 399) / 400;
    const s64 yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 306;
}
void civil_from_days(s64 z, int* y, int* m, int* d) {
    z += 306;
    const s64 era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    const s64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const s64 mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}
u64 tick_of(int y, int mo, int d, int h, int mi, int s, int us) {
    return ((u64)days_from_civil(y, mo, d) * 86400 + h * 3600 + mi * 60 + s) * 1000000ull + us;
}
u64 tick_now() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10 + 50491123200000000ull;
}

// "2026-11-04T09:08:00.123+11:00" (or Z, or no zone: UTC). True if it was one.
bool parse_rfc3339(const std::string& t, u64* out) {
    int y, mo, d, h, mi, s, n = 0;
    if (sscanf(t.c_str(), "%d-%d-%d%*1[Tt ]%d:%d:%d%n", &y, &mo, &d, &h, &mi, &s, &n) != 6 || !n) return false;
    size_t p = n;
    int us = 0, scale = 100000;
    if (p < t.size() && t[p] == '.')
        for (p++; p < t.size() && isdigit((u8)t[p]); p++, scale /= 10) us += (t[p] - '0') * scale;
    s64 offset = 0;
    if (p < t.size() && (t[p] == '+' || t[p] == '-')) {
        int oh = 0, om = 0;
        sscanf(t.c_str() + p + 1, "%d:%d", &oh, &om);
        offset = (s64)(oh * 3600 + om * 60) * 1000000 * (t[p] == '-' ? -1 : 1);
    }
    *out = tick_of(y, mo, d, h, mi, s, us) - offset;
    return true;
}
// "Mon, 02 Nov 2026 12:00:00 GMT", as in HTTP headers, or RFC 3339
bool parse_datetime(const std::string& t, u64* out) {
    static const char* const months = "JanFebMarAprMayJunJulAugSepOctNovDec";
    char mon[4] = {};
    int y, d, h, mi, s;
    size_t comma = t.find(',');
    const char* p = t.c_str() + (comma == std::string::npos ? 0 : comma + 1);
    if (sscanf(p, "%d %3s %d %d:%d:%d", &d, mon, &y, &h, &mi, &s) == 6) {
        const char* m = strstr(months, mon);
        if (!m) return false;
        *out = tick_of(y, (int)(m - months) / 3 + 1, d, h, mi, s, 0);
        return true;
    }
    return parse_rfc3339(t, out);
}
const u32 RTC_ERROR_BAD_PARSE = 0x80010611;

}  // namespace

HLE(cellRtc, cellRtcGetCurrentTick) {
    if (!g_settings.local_server) RET(0);
    vm_w64(ARG32(0), tick_now());
    RET(0);
}
HLE(cellRtc, cellRtcGetTick) {  // (const CellRtcDateTime*, CellRtcTick*)
    if (!g_settings.local_server) RET(0);
    const u32 t = ARG32(0);
    vm_w64(ARG32(1), tick_of(vm_r16(t), vm_r16(t + 2), vm_r16(t + 4), vm_r16(t + 6), vm_r16(t + 8), vm_r16(t + 10), (int)vm_r32(t + 12)));
    RET(0);
}
HLE(cellRtc, cellRtcSetTick) {  // (CellRtcDateTime*, const CellRtcTick*)
    if (!g_settings.local_server) RET(0);
    const u32 t = ARG32(0);
    const u64 tick = vm_r64(ARG32(1)), secs = tick / 1000000;
    int y, mo, d;
    civil_from_days((s64)(secs / 86400), &y, &mo, &d);
    vm_w16(t, (u16)y);
    vm_w16(t + 2, (u16)mo);
    vm_w16(t + 4, (u16)d);
    vm_w16(t + 6, (u16)(secs % 86400 / 3600));
    vm_w16(t + 8, (u16)(secs % 3600 / 60));
    vm_w16(t + 10, (u16)(secs % 60));
    vm_w32(t + 12, (u32)(tick % 1000000));
    RET(0);
}
HLE(cellRtc, cellRtcTickAddTicks) {  // (CellRtcTick* out, const CellRtcTick* in, s64 add)
    if (!g_settings.local_server) RET(0);
    vm_w64(ARG32(0), vm_r64(ARG32(1)) + c.r[5]);
    RET(0);
}
HLE(cellRtc, cellRtcTickAddSeconds) {
    if (!g_settings.local_server) RET(0);
    vm_w64(ARG32(0), vm_r64(ARG32(1)) + (u64)((s64)c.r[5] * 1000000));
    RET(0);
}
HLE(cellRtc, cellRtcTickAddMinutes) {
    if (!g_settings.local_server) RET(0);
    vm_w64(ARG32(0), vm_r64(ARG32(1)) + (u64)((s64)c.r[5] * 60000000));
    RET(0);
}
HLE(cellRtc, cellRtcIsLeapYear) {
    if (!g_settings.local_server) RET(0);
    const s32 y = (s32)ARG32(0);
    RET((y % 4 == 0 && y % 100 != 0) || y % 400 == 0 ? 1 : 0);
}
HLE(cellRtc, cellRtcConvertUtcToLocalTime) {  // (const CellRtcTick* utc, CellRtcTick* local)
    if (!g_settings.local_server) RET(0);
    TIME_ZONE_INFORMATION tz;
    const DWORD which = GetTimeZoneInformation(&tz);
    const s64 bias = tz.Bias + (which == TIME_ZONE_ID_DAYLIGHT ? tz.DaylightBias : which == TIME_ZONE_ID_STANDARD ? tz.StandardBias : 0);
    vm_w64(ARG32(1), vm_r64(ARG32(0)) - (u64)(bias * 60000000));
    RET(0);
}
HLE(cellRtc, cellRtcParseDateTime) {  // (CellRtcTick*, const char*)
    if (!g_settings.local_server) RET(0);
    u64 tick;
    if (!parse_datetime(vm_str(ARG32(1), 64), &tick)) RET(RTC_ERROR_BAD_PARSE);
    vm_w64(ARG32(0), tick);
    RET(0);
}
HLE(cellRtc, cellRtcParseRfc3339) {
    if (!g_settings.local_server) RET(0);
    u64 tick;
    if (!parse_rfc3339(vm_str(ARG32(1), 64), &tick)) RET(RTC_ERROR_BAD_PARSE);
    vm_w64(ARG32(0), tick);
    RET(0);
}

// Called once at start, after the game is loaded.
void local_server_start() {
    if (!g_settings.local_server) return;
    if (vm_str(SERVER_FORMAT, sizeof(SERVER_FORMAT_TEXT)) != SERVER_FORMAT_TEXT) {
        LOGW("local server: the server address is not where EMAIN 1.22 keeps it, nothing patched");
        return;
    }
    char url[sizeof(SERVER_FORMAT_TEXT)];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d", g_settings.server_port);
    memset(vm_ptr(SERVER_FORMAT), 0, sizeof(url));
    vm_wstr(SERVER_FORMAT, url, sizeof(url));
    g_patched = true;
    LOGI("local server: on, %s, online id %s", url, online_id().c_str());
}

HLE(sceNp, sceNpManagerGetStatus) {
    if (ARG32(0)) vm_w32(ARG32(0), (u32)(g_settings.local_server ? NP_STATUS_ONLINE : NP_STATUS_OFFLINE));
    RET(0);
}
HLE(sceNp, sceNpManagerRegisterCallback) {
    if (g_settings.local_server) {
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            g_cb = ARG32(0);
            g_cb_arg = ARG32(1);
        }
        sysutil_post_call(ARG32(0), {(u64)(s64)NP_STATUS_ONLINE, 0, ARG32(1)});  // (event, result, arg)
    }
    RET(0);
}
HLE(sceNp, sceNpManagerUnregisterCallback) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_cb = 0;
    RET(0);
}

// SceNpId {SceNpOnlineId, u8 opt[8], u8 reserved[8]}
HLE(sceNp, sceNpManagerGetNpId) {
    if (!g_settings.local_server) RET(0);
    memset(vm_ptr(ARG32(0)), 0, 36);
    write_online_id(ARG32(0));
    RET(0);
}
HLE(sceNp, sceNpManagerGetOnlineId) {
    if (!g_settings.local_server) RET(0);
    write_online_id(ARG32(0));
    RET(0);
}
HLE(sceNp, sceNpManagerGetOnlineName) {  // SceNpOnlineName {char data[48], char term, char padding[3]}
    if (!g_settings.local_server) RET(0);
    memset(vm_ptr(ARG32(0)), 0, 52);
    memcpy(vm_ptr(ARG32(0)), online_id().data(), std::min<size_t>(online_id().size(), 48));
    RET(0);
}
HLE(sceNp, sceNpManagerGetAvatarUrl) {
    if (!g_settings.local_server) RET(0);
    memset(vm_ptr(ARG32(0)), 0, 128);
    RET(0);
}
HLE(sceNp, sceNpManagerGetMyLanguages) {  // {s32 language1, language2, language3, u8 padding[4]}
    if (!g_settings.local_server) RET(0);
    vm_w32(ARG32(0), 1);  // English
    vm_w32(ARG32(0) + 4, (u32)-1);
    vm_w32(ARG32(0) + 8, (u32)-1);
    RET(0);
}
HLE(sceNp, sceNpManagerGetAccountRegion) {  // (SceNpCountryCode* {char data[2], term, padding}, s32* language)
    if (!g_settings.local_server) RET(0);
    if (ARG32(0)) vm_wstr(ARG32(0), "gb", 4);
    if (ARG32(1)) vm_w32(ARG32(1), 1);
    RET(0);
}
HLE(sceNp, sceNpManagerGetAccountAge) {
    if (!g_settings.local_server) RET(0);
    if (ARG32(0)) vm_w32(ARG32(0), 30);
    RET(0);
}
HLE(sceNp, sceNpManagerGetContentRatingFlag) {  // (s32* restricted, s32* age)
    if (!g_settings.local_server) RET(0);
    if (ARG32(0)) vm_w32(ARG32(0), 0);
    if (ARG32(1)) vm_w32(ARG32(1), 30);
    RET(0);
}
HLE(sceNp, sceNpManagerGetChatRestrictionFlag) {
    if (!g_settings.local_server) RET(0);
    if (ARG32(0)) vm_w32(ARG32(0), 0);
    RET(0);
}
HLE(sceNp, sceNpManagerGetNetworkTime) {  // CellRtcTick: microseconds since year 1
    if (!g_settings.local_server) RET(0);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    vm_w64(ARG32(0), ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10 + 50491123200000000ull);
    RET(0);
}

// (const SceNpId*, const SceNpTicketVersion*, const char* service id, cookie, cookie size, entitlement id, consumed)
HLE(sceNp, sceNpManagerRequestTicket2) {
    if (!g_settings.local_server) RET(0);
    std::lock_guard<std::mutex> lk(g_mtx);
    make_ticket(ARG32(2) ? vm_str(ARG32(2), 0x18) : std::string());
    LOGI("local server: ticket requested for service '%s', %zu bytes", g_service_id.c_str(), g_ticket.size());
    if (g_cb) sysutil_post_call(g_cb, {(u64)(s64)NP_EVENT_GOT_TICKET, (u64)g_ticket.size(), g_cb_arg});
    RET(0);
}
HLE(sceNp, sceNpManagerGetTicket) {  // (void* buffer, u32* size): no buffer asks for the size
    if (!g_settings.local_server) RET(0);
    set_grim_base_url(c);
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!ARG32(1)) RET(NP_ERROR_INVALID_ARGUMENT);
    if (ARG32(0)) {
        if (vm_r32(ARG32(1)) < g_ticket.size()) RET(NP_ERROR_INVALID_ARGUMENT);
        memcpy(vm_ptr(ARG32(0)), g_ticket.data(), g_ticket.size());
    }
    vm_w32(ARG32(1), (u32)g_ticket.size());
    RET(0);
}
HLE(sceNp, sceNpManagerGetTicketParam) {  // (s32 id, SceNpTicketParam* out, 256 bytes)
    if (!g_settings.local_server) RET(0);
    const u32 out = ARG32(1);
    memset(vm_ptr(out), 0, 256);
    switch ((s32)ARG32(0)) {
        case 1: vm_w32(out, 0x100); break;
        case 2: vm_w64(out, unix_ms()); break;
        case 3: vm_w64(out, unix_ms() + 3600000); break;
        case 4: vm_w64(out, account_id()); break;
        case 5: write_online_id(out); break;
        case 6: vm_wstr(out, "gb", 4); break;
        case 7: vm_wstr(out, "un", 4); break;
        case 8: vm_wstr(out, g_service_id.c_str(), 0x18); break;
        case 11: vm_w32(out, 1990u << 16 | 1 << 8 | 1); break;  // date of birth, SceNpDate {u16 year, u8 month, u8 day}
        default: break;
    }
    RET(0);
}
