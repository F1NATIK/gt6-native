// Daily Spin: once a day the player spins a wheel on the Home page and wins credits or one of two cars, which change
// every day. Each prize unlocks with the km driven that day (1 km for 5,000 ... 200 km for a DREAM car), and km can be
// banked for the next day instead of spinning. Collect writes the prize into the save (with a backup, as the Garage page does); Decline turns it down.
// The spin is used up when the wheel starts, so closing the launcher or declining doesn't give another one that day.
// A prize not yet collected or declined waits for the next time the wheel is opened.
// State lives in gt6-launcher-spin.ini next to the launcher (not gt6-launcher.ini: that's the game's settings file).
// Included by gt6_launcher.cpp after garage_page.inc.

namespace spin {

enum Kind { K_CASH, K_CAR };
struct Slice {
    Kind kind;
    long long cash;   // K_CASH
    int car;          // K_CAR: today's first or second car
    float deg;        // how wide it's drawn
    int weight;       // chance out of 100
    COLORREF c;
    const wchar_t* label;
    int km;           // km driven today that unlock it (a car that's a DREAM car needs kDreamKm instead)
};
// Rarer prizes get thinner slices, so the wheel looks as honest as it is.
const Slice kSlices[6] = {
    {K_CASH, 5000, 0, 88, 40, RGB(0, 229, 255), L"5,000", 1},
    {K_CAR, 0, 0, 48, 5,RGB(57, 255, 136), L"CAR", 100},
    {K_CASH, 10000, 0, 74, 30, RGB(255, 46, 196), L"10,000", 10},
    {K_CASH, 1000000, 0, 38, 5, RGB(255, 210, 40), L"1M", 150},
    {K_CASH, 100000, 0, 64, 15, RGB(160, 90, 255), L"100,000", 50},
    {K_CAR, 0, 1, 48, 5,RGB(255, 120, 30), L"CAR", 100},
};
const int kStreakForBonus = 7;  // seven days in a row: the car slices' chances double (taken from 5,000)
const int kDreamKm = 200;              // a car slice whose car is a DREAM car
const long long kDreamPrice = 250000;  // (DREAM: this price or more)

bool g_open;
int g_state;          // 0 ready, 1 spinning, 2 showing the prize, 3 nothing to do today
int g_prize = -1;     // the slice won
int g_prize_car = -1; // its car's code (the day it was won)
float g_angle;        // the wheel's turn, degrees
float g_from, g_to;
DWORD g_start;
const DWORD kSpinMs = 5600;
const UINT_PTR TIMER_SPIN = 10;
wstring g_msg;
bool g_msg_bad;

wstring ini() { return g_dir + L"\\gt6-launcher-spin.ini"; }
int get(const wchar_t* k, int def = 0) { return (int)GetPrivateProfileIntW(L"spin", k, def, ini().c_str()); }
void put(const wchar_t* k, long long v) { WritePrivateProfileStringW(L"spin", k, std::to_wstring(v).c_str(), ini().c_str()); }

int day_number(const SYSTEMTIME& t) { return t.wYear * 10000 + t.wMonth * 100 + t.wDay; }
int today() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    return day_number(t);
}
int yesterday() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    FILETIME f;
    SystemTimeToFileTime(&t, &f);
    ULARGE_INTEGER u;
    u.LowPart = f.dwLowDateTime;
    u.HighPart = f.dwHighDateTime;
    u.QuadPart -= 864000000000ULL;
    f = {u.LowPart, u.HighPart};
    FileTimeToSystemTime(&f, &t);
    return day_number(t);
}
bool spun_today() { return get(L"last_day") == today(); }  // (or banked today: either uses the day)
bool pending() { return get(L"pending_slice", -1) >= 0; }
bool available() { return !spun_today() || pending(); }
int streak() {
    const int last = get(L"last_day");
    return last == today() || last == yesterday() ? get(L"streak") : 0;
}

// ---- today's two cars ---------------------------------------------------------------------------
unsigned mix(unsigned x) {
    x ^= x >> 16;
    x *= 0x7feb352d;
    x ^= x >> 15;
    x *= 0x846ca68b;
    return x ^ (x >> 16);
}
// Two random cars from the whole list, different every day (and never the same car twice on one day)
const garage_page::CarSpec* car_of_day(int which, int day) {
    const unsigned n = (unsigned)(sizeof(garage_page::kCarSpecs) / sizeof(garage_page::kCarSpecs[0]));
    const unsigned a = mix((unsigned)day * 2654435761u) % n;
    if (!which) return &garage_page::kCarSpecs[a];
    const unsigned b = mix((unsigned)day * 2654435761u + 0x9e3779b9u) % (n - 1);
    return &garage_page::kCarSpecs[b >= a ? b + 1 : b];
}
const garage_page::CarSpec* car_by_code(unsigned code) { return garage_page::car_spec(code); }
// Each model's stock part ids (the same generated table as garage4's Car Dealers; if both are merged, include it once
// and use garage_page::stock_parts instead).
#include "garage_parts.inc"
// Each model's maker / country / category / dirt flag for its Car List entry (generated, like garage_parts.inc).
#include "garage_listinfo.inc"
// Writes a new car's Car List maker, country, drivetrain, year, aspiration and length from the car database.
const ListInfo* list_info(unsigned code) {
    for (const ListInfo& x : kListInfo)
        if (x.code == code) return &x;
    return nullptr;
}
bool set_list_model(garage::Save& save, int slot, const garage_page::CarSpec& c, wstring* err) {
    const ListInfo* li = list_info(c.code);
    if (!li) return true;  // (not in the table: leave the entry as it is)
    const wstring d = c.drive, a = c.aspiration;
    const int drive = d == L"FF" ? 1 : d == L"4WD" ? 2 : d == L"MR" ? 3 : d == L"RR" ? 4 : 0;
    const int asp = a == L"TURBO" ? 1 : a == L"SuperCharger" ? 2 : a == L"-" && c.redline == 0 ? 4 : 0;  // (no redline: electric)
    return save.set_list_model(slot, li->tuner, li->country, drive, c.year, asp, li->category == 1, li->dirt != 0, c.length, err);
}
const unsigned* stock_parts(unsigned code) {
    for (const StockParts& p : kStockParts)
        if (p.code == code) return p.part;
    return nullptr;
}

// ---- today's km ---------------------------------------------------------------------------------
// The save keeps one lifetime total of the km you've driven yourself. Today's km = what was banked + how far the
// total has moved since the launcher first saw it today. In gt6-launcher-spin.ini (metres):
//   km_day / km_start_m   the day and the total when it was first seen that day
//   banked_m / banked_day km carried over, and the day they were banked (Bank uses that day instead of spinning)
// At a new day the banked km stay only if yesterday was banked; then the km driven after banking count too.
// Spinning uses all of them.
long long g_total_m = -1;  // the save's total, metres (-1: no save / not read)
FILETIME g_km_ft{};
wstring g_km_dir;
DWORD g_km_check;
bool g_km_read;

bool is_dream(const garage_page::CarSpec* c) { return c && c->price >= kDreamPrice; }
int need_km(int i, int day) {
    const Slice& s = kSlices[i];
    return s.kind == K_CAR && is_dream(car_of_day(s.car, day)) ? kDreamKm : s.km;
}
void sync_day() {
    if (g_total_m < 0) return;
    const int d = today(), kd = get(L"km_day");
    if (kd != d) {
        if (!(kd && get(L"banked_day") == kd && kd == yesterday())) {  // (not banked yesterday: start again from 0)
            put(L"banked_m", 0);
            put(L"km_start_m", g_total_m);
        }
        put(L"km_day", d);
    }
    if (g_total_m < get(L"km_start_m")) put(L"km_start_m", g_total_m);  // (an older save was put back)
}
// Reads the save's total again when its file changes (the game saved, or closed), at most every 2 seconds.
void refresh_km(bool force = false) {
    if (!force && g_km_read && GetTickCount() - g_km_check < 2000) return;
    g_km_check = GetTickCount();
    g_km_read = true;
    const wstring dir = garage_page::save_dir();
    WIN32_FILE_ATTRIBUTE_DATA a{};
    if (dir.empty() || !GetFileAttributesExW((dir + L"\\GT6_1.1").c_str(), GetFileExInfoStandard, &a)) {
        g_total_m = -1;
        return;
    }
    if (force || g_total_m < 0 || dir != g_km_dir || CompareFileTime(&a.ftLastWriteTime, &g_km_ft) != 0) {
        garage::Save s;
        wstring err;
        if (s.load(dir, &err)) {
            const double km = s.driven_km();
            g_total_m = km < 0 ? -1 : (long long)std::llround(km * 1000);
            g_km_ft = a.ftLastWriteTime;
            g_km_dir = dir;
        }
    }
    sync_day();
}
long long banked_m() { return get(L"banked_m"); }
long long today_m() { return g_total_m < 0 ? 0 : banked_m() + std::max(0LL, g_total_m - (long long)get(L"km_start_m")); }
bool banked_today() { return get(L"banked_day") == today() && get(L"last_day") == today(); }
bool can_spin() { return today_m() >= 1000LL * kSlices[0].km; }
bool unlocked(int i) { return today_m() >= 1000LL * need_km(i, today()); }
wstring km_str(long long m) {
    wchar_t b[32];
    swprintf(b, 32, m < 100000 ? L"%.1f km" : L"%.0f km", m / 1000.0);
    return b;
}
wstring whole_km(long long m) { return saves::with_commas(m / 1000) + L" km"; }
wstring to_go(int i) {  // "38 km to go"
    const long long left = 1000LL * need_km(i, today()) - today_m();
    return saves::with_commas((left + 999) / 1000) + L" km to go";
}

wstring prize_text(int slice, unsigned car) {
    const Slice& s = kSlices[slice];
    if (s.kind == K_CASH) return L"Cr. " + saves::with_commas(s.cash);
    const auto* c = car_by_code(car);
    return c ? wstring(c->name) : L"A car";
}

// ---- spinning -----------------------------------------------------------------------------------
float slice_start(int i) {
    float a = 0;
    for (int k = 0; k < i; k++) a += kSlices[k].deg;
    return a;
}
// Each slice's chance with m metres driven: locked slices get none, so the wheel only lands on unlocked ones
// (the chances of those keep their proportions). Returns the total.
int weights(long long m, int day, int st, int w[6]) {
    for (int i = 0; i < 6; i++) w[i] = m >= 1000LL * need_km(i, day) ? kSlices[i].weight : 0;
    if (st + 1 >= kStreakForBonus)  // (today's spin makes the streak)
        for (int i = 0; i < 6; i++)
            if (kSlices[i].kind == K_CAR && w[i] > 0 && w[0] >= w[i]) {
                w[0] -= w[i];
                w[i] *= 2;
            }
    int sum = 0;
    for (int i = 0; i < 6; i++) sum += w[i];
    return sum;
}
int pick_from(const int w[6], int r) {  // r in [0, total)
    int i = 0;
    while (i < 5 && r >= w[i]) r -= w[i++];
    return i;
}
int pick() {
    int w[6];
    const int sum = weights(today_m(), today(), streak(), w);
    if (sum <= 0) return 0;
    std::random_device rd;
    std::mt19937 rng(rd() ^ GetTickCount());
    return pick_from(w, std::uniform_int_distribution<int>(0, sum - 1)(rng));
}
// --spin-test: a quick check of the above, written to spin-test.txt next to the launcher, then the launcher quits.
void self_test() {
    std::wstring out;
    int bad = 0;
    std::mt19937 rng(12345);
    int dream_day = 0, plain_day = 0;
    for (int d = 20261201; d < 20261231 && (!dream_day || !plain_day); d++) {
        const bool a = is_dream(car_of_day(0, d)), b = is_dream(car_of_day(1, d));
        if (a != b && !dream_day) dream_day = d;  // (one dream car, one not)
        if (!a && !b && !plain_day) plain_day = d;
    }
    for (int day : {dream_day, plain_day}) {
        out += L"day " + std::to_wstring(day) + L": car 1 " + (is_dream(car_of_day(0, day)) ? L"DREAM" : L"normal") + L" needs " + std::to_wstring(need_km(1, day)) +
               L" km, car 2 " + (is_dream(car_of_day(1, day)) ? L"DREAM" : L"normal") + L" needs " + std::to_wstring(need_km(5, day)) + L" km\r\n";
        for (int st : {0, 6})
            for (double km : {0.5, 1.0, 9.9, 10.0, 49.0, 50.0, 99.9, 100.0, 149.0, 150.0, 199.9, 200.0, 500.0}) {
                const long long m = (long long)std::llround(km * 1000);
                int w[6], n[6] = {};
                const int sum = weights(m, day, st, w);
                wchar_t b[200];
                if (sum <= 0) {
                    swprintf(b, 200, L"  %6.1f km streak %d: wheel locked%s\r\n", km, st + 1, m >= 1000 ? L"  << WRONG" : L"");
                    out += b;
                    if (m >= 1000) bad++;
                    continue;
                }
                const int N = 200000;
                for (int k = 0; k < N; k++) n[pick_from(w, std::uniform_int_distribution<int>(0, sum - 1)(rng))]++;
                swprintf(b, 200, L"  %6.1f km streak %d:", km, st + 1);
                out += b;
                for (int i = 0; i < 6; i++) {
                    const bool open = m >= 1000LL * need_km(i, day);
                    const wchar_t* name = kSlices[i].kind == K_CAR ? (kSlices[i].car ? L"car2" : L"car1") : kSlices[i].label;
                    swprintf(b, 200, L"  %ls %s%.1f%%", name, open ? L"" : L"(locked) ", 100.0 * n[i] / N);
                    out += b;
                    if (!open && n[i]) bad++;
                }
                out += L"\r\n";
            }
    }
    out += bad ? L"FAILED: " + std::to_wstring(bad) + L" problems\r\n" : L"OK: never landed on a locked slice\r\n";
    FILE* f = _wfopen((g_dir + L"\\spin-test.txt").c_str(), L"wb");
    if (f) {
        std::string a(out.begin(), out.end());
        fwrite(a.data(), 1, a.size(), f);
        fclose(f);
    }
    ExitProcess(bad ? 1 : 0);
}
float ease(float t) { return 1 - std::pow(1 - t, 4.f); }
void start_spin() {
    if (g_state != 0) return;
    refresh_km(true);
    if (!can_spin()) return;
    const int day = today();
    put(L"streak", streak() + 1);  // (before last_day moves, so yesterday still counts)
    put(L"last_day", day);
    g_prize = pick();
    // the spin uses all of today's km, banked ones too
    put(L"spun_m", today_m());
    put(L"banked_m", 0);
    put(L"banked_day", 0);
    put(L"km_start_m", g_total_m);
    const Slice& s = kSlices[g_prize];
    g_prize_car = s.kind == K_CAR ? (int)car_of_day(s.car, day)->code : -1;
    put(L"pending_slice", g_prize);
    put(L"pending_car", g_prize_car);
    // the pointer is at the top (wheel angle 0 there): land somewhere inside the slice, not on its edge
    std::random_device rd;
    std::mt19937 rng(rd());
    const float inside = slice_start(g_prize) + s.deg * std::uniform_real_distribution<float>(0.2f, 0.8f)(rng);
    g_from = std::fmod(g_angle, 360.f);
    g_to = 360.f * 6 + (360.f - inside);
    g_start = GetTickCount();
    g_state = 1;
    g_msg.clear();
    SetTimer(g_main, TIMER_SPIN, 15, nullptr);
}
void tick() {
    const float t = std::min(1.f, (GetTickCount() - g_start) / (float)kSpinMs);
    g_angle = g_from + (g_to - g_from) * ease(t);
    if (t >= 1) {
        g_state = 2;
        g_start = GetTickCount();  // (the win flash)
        SetTimer(g_main, TIMER_SPIN, 15, nullptr);
        g_angle = std::fmod(g_to, 360.f);
    }
    InvalidateRect(g_main, nullptr, FALSE);
}
// The wheel's timer: the spin, the win flash and the lights, then once a second for the countdown
void timer() {
    if (!g_open) return KillTimer(g_main, TIMER_SPIN), void();
    if (g_state == 1) return tick();
    if (g_state == 2 && GetTickCount() - g_start > 900) SetTimer(g_main, TIMER_SPIN, 250, nullptr);  // (the bulbs)
    if (g_state == 3) SetTimer(g_main, TIMER_SPIN, 1000, nullptr);
    InvalidateRect(g_main, nullptr, FALSE);
}

void finish(const wstring& msg, bool bad) {
    g_msg = msg;
    g_msg_bad = bad;
    if (!bad) {
        WritePrivateProfileStringW(L"spin", L"pending_slice", L"-1", ini().c_str());
        WritePrivateProfileStringW(L"spin", L"pending_car", L"-1", ini().c_str());
        g_state = 3;
        SetTimer(g_main, TIMER_SPIN, 1000, nullptr);
    }
    InvalidateRect(g_main, nullptr, FALSE);
}
void collect() {
    if (saves::blocked_by_game()) return;
    const Slice& s = kSlices[g_prize];
    const wstring what = L"Daily Spin prize: " + prize_text(g_prize, g_prize_car);
    wstring err, dir = garage_page::save_dir();
    garage::Save save;
    if (dir.empty()) return finish(L"There's no save yet. Play until the game saves once, then collect it here.", true);
    if (!save.load(dir, &err)) return finish(err, true);
    if (s.kind == K_CASH) {
        if (!save.set_cash(std::min(save.cash() + s.cash, garage::kMaxCredits), &err)) return finish(err, true);
    } else {
        const auto* c = car_by_code((unsigned)g_prize_car);
        int made = -1;
        if (!c || !save.add_model(c->code, c->chassis, c->engine, c->drivetrain, &err, &made, stock_parts(c->code))) return finish(err.empty() ? L"That car isn't in the game's list." : err, true);
        // the Car List's PP / power / weight were the template car's: put the model's factory ones (as garage4's buy()).
        // Power: the game's own figure (GENERIC_CAR.Power, PS) when known, else the catalogue's; race cars with
        // neither keep the list power they had.
        const garage::Car* nc = nullptr;
        for (const auto& k : save.cars())
            if (k.slot == made) nc = &k;
        if (nc) {
            const ListInfo* li = list_info(c->code);
            const int ps = li && li->ps > 0 ? li->ps : c->bhp > 0 ? (int)(c->bhp / 0.9863 + 0.5) : (int)(nc->bhp_now / 0.9863 + 0.5);
            if (!save.set_list_stats(made, c->pp, ps, c->weight, &err)) return finish(err, true);
            // and its maker, country, drivetrain, year, aspiration and length (they were the template car's too)
            if (!spin::set_list_model(save, made, *c, &err)) return finish(err, true);  // (qualified: garage4_dealers.inc has a same-named one in garage_page, found by ADL)
        }
    }
    if (!saves::make_backup(what, &err)) return finish(err, true);
    if (!save.write(&err)) return finish(err, true);
    put(L"collected", get(L"collected") + 1);
    g_garage_stale();
    finish(s.kind == K_CASH ? L"Added to your credits. Have fun!" : L"It's in your garage. Have fun!", false);
}
void decline() {
    put(L"declined", get(L"declined") + 1);
    finish(L"Prize turned down. See you tomorrow.", false);
}

// Bank: no spin today; today's km (banked ones too) carry into tomorrow, and so do km driven later today.
void bank() {
    if (g_state != 0) return;
    refresh_km(true);
    const long long m = today_m();
    put(L"streak", streak() + 1);  // (banking keeps the streak going)
    put(L"last_day", today());
    put(L"banked_m", m);
    put(L"banked_day", today());
    put(L"km_start_m", std::max(0LL, g_total_m));
    g_msg = whole_km(m) + L" banked. They're waiting for you tomorrow.";
    g_msg_bad = false;
    g_state = 3;
    SetTimer(g_main, TIMER_SPIN, 1000, nullptr);
    InvalidateRect(g_main, nullptr, FALSE);
}
void ask_bank() {
    const wstring k = whole_km(today_m());
    ask(L"Bank " + k + L" for tomorrow?", L"You won't spin today. Tomorrow starts with " + k + L", plus whatever you drive after this.", L"Bank", L"Not now", [] { bank(); });
}

void open() {
    if (wcsstr(GetCommandLineW(), L"--spin-test")) self_test();
    g_open = true;
    g_msg.clear();
    refresh_km(true);
    if (pending()) {
        g_prize = get(L"pending_slice", -1);
        g_prize_car = get(L"pending_car", -1);
        if (g_prize < 0 || g_prize > 5) g_prize = 0;
        g_state = 2;
        g_start = GetTickCount() - 2000;  // (no flash again)
        g_angle = 360.f - (slice_start(g_prize) + kSlices[g_prize].deg / 2);
    } else {
        g_state = spun_today() ? 3 : 0;
    }
    SetTimer(g_main, TIMER_SPIN, g_state == 2 ? 250 : 1000, nullptr);
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}
void close() {
    if (g_state == 1) return;  // (it lands first)
    g_open = false;
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}

wstring countdown() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    const int left = 86400 - (t.wHour * 3600 + t.wMinute * 60 + t.wSecond);
    wchar_t b[32];
    swprintf(b, 32, L"%02d:%02d:%02d", left / 3600, left / 60 % 60, left % 60);
    return b;
}

// ---- drawing ------------------------------------------------------------------------------------
gp::PointF at(float cx, float cy, float r, float deg) {  // deg 0 at the top, clockwise
    const float a = (deg - 90) * 3.14159265f / 180;
    return gp::PointF((cx + r * std::cos(a)) * g_s, (cy + r * std::sin(a)) * g_s);
}
void glow_ring(float cx, float cy, float r, COLORREF c, float width) {
    for (int k = 4; k >= 1; k--) {
        gp::Pen p(col(c, (BYTE)(k == 1 ? 255 : 26)), (width + (k - 1) * 5) * g_s);
        g_g->DrawEllipse(&p, (cx - r) * g_s, (cy - r) * g_s, 2 * r * g_s, 2 * r * g_s);
    }
}
void lock_icon(float x, float y, COLORREF c) {  // centred on x, top at y, 12 x 14
    gp::Pen p(col(c), 1.8f * g_s);
    g_g->DrawArc(&p, (x - 4) * g_s, y * g_s, 8 * g_s, 10 * g_s, 180, 180);
    g_g->DrawLine(&p, (x - 4) * g_s, (y + 5) * g_s, (x - 4) * g_s, (y + 6) * g_s);
    g_g->DrawLine(&p, (x + 4) * g_s, (y + 5) * g_s, (x + 4) * g_s, (y + 6) * g_s);
    rrect(x - 6, y + 6, 12, 9, 2, c);
}
void label_at(const wstring& s, float x, float y, float w, FontId f, COLORREF c) { text(s, x - w / 2, y - 14, w, 28, f, c, DT_CENTER | DT_VCENTER | DT_SINGLELINE); }

void draw_wheel(float cx, float cy, float R) {
    // the glow behind it
    for (int k = 0; k < 6; k++) {
        gp::SolidBrush b(col(rgb(120, 40, 255), 10));
        const float r = R + 46 - k * 7;
        g_g->FillEllipse(&b, (cx - r) * g_s, (cy - r) * g_s, 2 * r * g_s, 2 * r * g_s);
    }
    circle(cx, cy, R + 10, rgb(8, 6, 18));
    const int won = g_state == 2 ? g_prize : -1;
    const float flash = g_state == 2 ? std::max(0.f, 1 - (GetTickCount() - g_start) / 900.f) : 0;
    const bool show_locks = g_state == 0 || g_state == 3;
    for (int i = 0; i < 6; i++) {
        const Slice& s = kSlices[i];
        const float a0 = slice_start(i) + g_angle;
        const bool locked = show_locks && !unlocked(i);
        // dark slice with the colour as a gradient towards the rim
        gp::GraphicsPath path;
        path.AddPie((cx - R) * g_s, (cy - R) * g_s, 2 * R * g_s, 2 * R * g_s, a0 - 90, s.deg);
        gp::PathGradientBrush pb(&path);
        pb.SetCenterPoint(gp::PointF(cx * g_s, cy * g_s));
        const bool lit = i == won;
        BYTE edge = lit ? (BYTE)std::min(255.f, 170 + 85 * flash) : locked ? (BYTE)28 : (BYTE)(won >= 0 ? 60 : 130);
        pb.SetCenterColor(col(rgb(10, 8, 22)));
        gp::Color edges[1] = {col(s.c, edge)};
        int n = 1;
        pb.SetSurroundColors(edges, &n);
        g_g->FillPath(&pb, &path);
        // neon dividers
        gp::Pen div(col(s.c, 200), 2 * g_s);
        g_g->DrawLine(&div, gp::PointF(cx * g_s, cy * g_s), at(cx, cy, R, a0));
        // the label, in the middle of the slice
        const float mid = a0 + s.deg / 2;
        const gp::PointF p = at(cx, cy, R * 0.66f, mid);
        const COLORREF tc = locked ? rgb(95, 92, 115) : lit || won < 0 ? C_TEXT : rgb(150, 150, 170);
        if (s.kind == K_CAR) {
            label_at(L"CAR", p.X / g_s, p.Y / g_s - 8, 90, F_VALUE, tc);
            label_at(is_dream(car_of_day(s.car, today())) ? L"DREAM" : (s.car ? L"2" : L"1"), p.X / g_s, p.Y / g_s + 12, 90, F_SECTION, locked ? rgb(95, 92, 115) : s.c);
        } else {
            label_at(s.label, p.X / g_s, p.Y / g_s, 90, s.cash >= 100000 ? F_VALUE : F_BTN, tc);
        }
        if (locked) {  // a padlock and the km still to drive, nearer the hub
            const gp::PointF q = at(cx, cy, R * 0.40f, mid);
            lock_icon(q.X / g_s, q.Y / g_s - 16, rgb(200, 190, 230));
            const long long left = 1000LL * need_km(i, today()) - today_m();
            label_at(saves::with_commas((left + 999) / 1000) + L" km", q.X / g_s, q.Y / g_s + 8, 70, F_SMALL, rgb(200, 190, 230));
        }
    }
    glow_ring(cx, cy, R, rgb(255, 46, 196), 3);
    glow_ring(cx, cy, R + 10, rgb(0, 229, 255), 1.5f);
    // bulbs on the rim
    for (int k = 0; k < 24; k++) {
        const bool on = g_state == 1 ? ((GetTickCount() / 90 + k) % 3 == 0) : g_state == 2 ? (GetTickCount() / 250 + k) % 2 == 0 : k % 2 == 0;
        const gp::PointF p = at(cx, cy, R + 5, k * 15.f);
        circle(p.X / g_s, p.Y / g_s, on ? 3.2f : 2.2f, on ? rgb(255, 240, 200) : rgb(90, 70, 110));
    }
    // the hub
    circle(cx, cy, 46, rgb(8, 6, 18));
    glow_ring(cx, cy, 46, rgb(0, 229, 255), 2);
    const bool can = g_state == 0 && can_spin();
    const bool ho = can && hot(cx - 46, cy - 46, 92, 92);
    circle(cx, cy, 38, can ? (ho ? C_ACCENT_HI : C_ACCENT) : rgb(30, 26, 44));
    if (g_state == 0 && !can) {
        lock_icon(cx, cy - 20, rgb(200, 190, 230));
        text(L"1 km", cx - 40, cy - 2, 80, 22, F_BTN, rgb(200, 190, 230), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    } else {
        text(g_state == 1 ? L"• • •" : can ? L"SPIN" : L"✓", cx - 40, cy - 14, 80, 28, F_PLAY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    if (can) hit(cx - 46, cy - 46, 92, 92, [] { start_spin(); });
    // the pointer at the top: it kicks back as a divider passes under it
    float kick = 0;
    for (int i = 0; i < 6; i++) {
        float d = std::fmod(slice_start(i) + g_angle, 360.f);
        if (d < 0) d += 360;
        if (d > 180) d -= 360;  // (signed distance from the top)
        if (d > -10 && d < 0) kick = std::max(kick, (10 + d) / 10 * 22);
    }
    if (g_state != 1) kick = 0;
    gp::Matrix m;
    g_g->GetTransform(&m);
    g_g->TranslateTransform(cx * g_s, (cy - R - 14) * g_s);
    g_g->RotateTransform(-kick);
    gp::PointF tri[3] = {gp::PointF(-14 * g_s, -12 * g_s), gp::PointF(14 * g_s, -12 * g_s), gp::PointF(0, 26 * g_s)};
    for (int k = 3; k >= 1; k--) {
        gp::Pen glow(col(rgb(255, 210, 40), (BYTE)(k == 1 ? 255 : 40)), (2 + (k - 1) * 5) * g_s);
        glow.SetLineJoin(gp::LineJoinRound);
        g_g->DrawPolygon(&glow, tri, 3);
    }
    gp::SolidBrush pb(col(rgb(255, 230, 120)));
    g_g->FillPolygon(&pb, tri, 3);
    g_g->SetTransform(&m);
}

void draw() {
    fill(0, 0, kW, kH, rgb(0, 0, 0), 175);
    const float w = std::min(kW - 60, 980.f), h = std::min(kH - 40, 640.f);
    const float x = (kW - w) / 2, y = (kH - h) / 2;
    rrect(x, y, w, h, 18, rgb(12, 10, 24));
    rrect_line(x, y, w, h, 18, rgb(255, 46, 196), 1.5f);
    rrect_line(x + 4, y + 4, w - 8, h - 8, 15, rgb(60, 30, 90), 1);
    // close
    {
        const float bx = x + w - 46, by = y + 14;
        const bool ho = g_state != 1 && hot(bx, by, 32, 32);
        if (ho) rrect(bx, by, 32, 32, 8, C_CTRL_HI);
        const COLORREF c = g_state == 1 ? C_DIM : ho ? C_TEXT : C_MUTED;
        line(bx + 10, by + 10, bx + 22, by + 22, c, 1.8f);
        line(bx + 22, by + 10, bx + 10, by + 22, c, 1.8f);
        if (g_state != 1) hit(bx, by, 32, 32, [] { close(); });
    }
    const float R = std::min(230.f, (h - 110) / 2);
    const float cx = x + 40 + R + 20, cy = y + h / 2 + 14;
    text(L"DAILY SPIN", x + 32, y + 22, 400, 40, F_H1, rgb(0, 229, 255));
    draw_wheel(cx, cy, R);

    // the right side: today's cars, then the prize or the countdown
    const float rx = cx + R + 60, rw = x + w - 32 - rx;
    float ry = y + 76;
    const int day = today();
    draw_section(L"Today's cars", rx, ry);
    ry += 26;
    for (int k = 0; k < 2; k++) {
        const auto* c = car_of_day(k, day);
        const COLORREF dot = kSlices[k ? 5 : 1].c;
        rrect(rx, ry, rw, 58, 10, rgb(22, 18, 40));
        rrect(rx, ry + 12, 3, 34, 1.5f, dot);
        text((c->price >= 250000 ? L"DREAM CAR " : L"CAR ") + std::to_wstring(k + 1), rx + 14, ry + 6, rw - 28, 18, F_SECTION, dot);
        text(c->name, rx + 14, ry + 22, rw - 28, 20, F_BODY_B, C_TEXT);
        text(L"Cr. " + saves::with_commas(c->price) + L"  ·  " + std::to_wstring(c->bhp) + L" BHP  ·  PP " + std::to_wstring(c->pp), rx + 14, ry + 40, rw - 28, 16, F_SMALL, C_MUTED);
        ry += 66;
    }
    ry += 8;
    const int st = streak();
    text(L"Streak: " + std::to_wstring(st) + (st == 1 ? L" day" : L" days") +
             (st + (g_state == 0 ? 1 : 0) >= kStreakForBonus ? L"  ·  car chances doubled!" : L"  ·  " + std::to_wstring(kStreakForBonus) + L" in a row doubles the car chances"),
         rx, ry, rw, 20, F_SMALL, st + (g_state == 0 ? 1 : 0) >= kStreakForBonus ? rgb(57, 255, 136) : C_MUTED);
    ry += 28;

    // today's km and what they unlock
    if (g_state == 0 || g_state == 3) {
        const long long m = today_m(), bk = banked_m();
        if (g_total_m < 0) {
            text(L"No save yet: drive once and let the game save.", rx, ry, rw, 20, F_SMALL, C_AMBER);
        } else if (g_state == 3 && banked_today()) {
            text(L"Banked for tomorrow: " + whole_km(bk), rx, ry, rw, 20, F_BODY_B, rgb(0, 229, 255));
        } else if (g_state == 0) {
            text(L"Today: " + km_str(m) + (bk > 0 ? L"  (" + whole_km(bk) + L" banked)" : L""), rx, ry, rw, 20, F_BODY_B, C_TEXT);
        } else {
            text(L"Driven since your spin: " + km_str(m), rx, ry, rw, 20, F_BODY_B, C_MUTED);
        }
        ry += 26;
        if (g_state == 0) {
            int order[6] = {0, 1, 2, 3, 4, 5};
            const int day = today();
            std::stable_sort(order, order + 6, [day](int a, int b) { return need_km(a, day) < need_km(b, day); });
            const float cw = rw / 2;
            for (int k = 0; k < 6; k++) {
                const int i = order[k];
                const Slice& s = kSlices[i];
                const bool open = unlocked(i);
                const float lx = rx + (k / 3) * cw, ly = ry + (k % 3) * 20;
                const wstring what = s.kind == K_CASH ? wstring(s.label == wstring(L"1M") ? L"1,000,000" : s.label)
                                                      : (is_dream(car_of_day(s.car, day)) ? L"Dream car " : L"Car ") + std::to_wstring(s.car + 1);
                circle(lx + 5, ly + 9, 4, open ? s.c : rgb(60, 56, 80));
                text(std::to_wstring(need_km(i, day)) + L" km  " + what, lx + 14, ly, cw - 44, 18, F_SMALL, open ? C_TEXT : C_DIM, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                text(open ? L"✓" : L"", lx + cw - 30, ly, 20, 18, F_SMALL, rgb(57, 255, 136), DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            }
            ry += 66;
        }
    }

    if (g_state == 0) {
        const bool can = can_spin();
        const long long m = today_m();
        if (g_total_m < 0) {
            text(L"The wheel unlocks once you've driven 1 km.", rx, ry, rw, 24, F_VALUE, C_MUTED);
        } else if (!can) {
            text(L"Drive 1 km to unlock the wheel", rx, ry, rw, 24, F_VALUE, C_TEXT);
            ry += 28;
            text(to_go(0) + L". Race, drive or practise: any km you drive yourself count.", rx, ry, rw, 40, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
        } else {
            int w[6];
            const int sum = weights(m, today(), streak(), w);
            wstring odds;
            for (int i : {0, 2, 4, 3, 1, 5}) {
                if (!w[i]) continue;
                const Slice& s = kSlices[i];
                if (!odds.empty()) odds += L"  ·  ";
                wchar_t b[16];
                swprintf(b, 16, L" %.0f%%", 100.0 * w[i] / sum);
                odds += (s.kind == K_CASH ? wstring(s.label == wstring(L"1M") ? L"1,000,000" : s.label) : L"Car " + std::to_wstring(s.car + 1)) + b;
            }
            int next = -1;  // the nearest locked prize
            for (int i = 0; i < 6; i++)
                if (!unlocked(i) && (next < 0 || need_km(i, today()) < need_km(next, today()))) next = i;
            text(next < 0 ? L"Everything's unlocked. Press SPIN." : L"Spin now, or drive on: " + to_go(next) + L" for the next prize.", rx, ry, rw, 40, F_SMALL, C_TEXT, DT_LEFT | DT_WORDBREAK);
            ry += 38;
            text(odds, rx, ry, rw, 40, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        }
        const float by = y + h - 80;
        if (can) button(L"SPIN", rx, by, 150, 48, [] { start_spin(); }, true);
        if (m > 0) button(L"Bank km", rx + (can ? 162 : 0), by, 130, 48, [] { ask_bank(); });
    } else if (g_state == 1) {
        text(L"Spinning…", rx, ry, rw, 24, F_VALUE, C_MUTED);
    } else if (g_state == 2) {
        const float fl = std::max(0.f, 1 - (GetTickCount() - g_start) / 900.f);
        const Slice& s = kSlices[g_prize];
        const float ch = 150;
        rrect(rx, ry, rw, ch, 14, rgb(22, 18, 40));
        rrect_line(rx, ry, rw, ch, 14, s.c, 2 + 3 * fl);
        text(L"YOU WON", rx + 20, ry + 16, rw - 40, 20, F_SECTION, s.c);
        text(prize_text(g_prize, (unsigned)g_prize_car), rx + 20, ry + 38, rw - 40, 64, F_H1, C_TEXT, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
        text(s.kind == K_CASH ? L"Goes into your credits." : L"Goes into your garage, brand new.", rx + 20, ry + ch - 34, rw - 40, 20, F_SMALL, C_MUTED);
        const float by = y + h - 80;
        button(L"Collect", rx, by, 150, 48, [] { collect(); }, true);
        button(L"Decline", rx + 162, by, 120, 48, [] {
            ask(L"Turn this prize down?", L"You won't get it, and today's spin is used. The next spin is tomorrow.", L"Decline", L"Keep it", [] { decline(); });
        });
    } else {
        text(L"Next spin in", rx, ry, rw, 20, F_SMALL, C_MUTED);
        text(countdown(), rx, ry + 18, rw, 50, F_HERO, C_TEXT);
        text(L"Come back tomorrow for two new cars on the wheel.", rx, ry + 76, rw, 20, F_SMALL, C_MUTED);
    }
    if (!g_msg.empty()) text(g_msg, rx, y + h - 26 - (g_state == 3 ? 0 : 64) - 2, rw, 22, F_SMALL, g_msg_bad ? C_AMBER : rgb(57, 255, 136), DT_LEFT | DT_WORDBREAK);
}

// The Home page's button, beside Play
void draw_home_button(float x, float y) {
    const bool ready = available();
    const float w = 196, h = 52;
    const bool ho = hot(x, y, w, h);
    rrect(x, y, w, h, 10, ho ? rgb(40, 22, 62) : rgb(26, 16, 44), 235);
    rrect_line(x, y, w, h, 10, ready ? rgb(255, 46, 196) : rgb(80, 60, 110), ready ? 1.6f : 1);
    // a small wheel
    const float cx = x + 28, cy = y + h / 2;
    for (int i = 0; i < 6; i++) {
        gp::SolidBrush b(col(kSlices[i].c, ready ? 230 : 110));
        g_g->FillPie(&b, (cx - 13) * g_s, (cy - 13) * g_s, 26 * g_s, 26 * g_s, slice_start(i) - 90, kSlices[i].deg);
    }
    circle(cx, cy, 4, rgb(12, 10, 24));
    text(L"DAILY SPIN", x + 52, y + 7, w - 60, 20, F_BTN, C_TEXT);
    SYSTEMTIME t;
    GetLocalTime(&t);
    const int left = 1440 - (t.wHour * 60 + t.wMinute);
    const wstring next = L"Next spin in " + (left >= 60 ? std::to_wstring(left / 60) + L"h " : L"") + std::to_wstring(left % 60) + L"m";
    refresh_km();
    const bool can = can_spin();
    const wstring line = pending() ? L"Prize waiting!" : ready ? (can ? L"Ready, " + whole_km(today_m()) : L"Drive 1 km to unlock") : banked_today() ? whole_km(banked_m()) + L" banked" : next;
    text(line, x + 52, y + 26, w - 60, 18, F_SMALL, pending() || (ready && can) ? rgb(57, 255, 136) : ready ? rgb(0, 229, 255) : C_MUTED);
    hit(x, y, w, h, [] { open(); });
}

}  // namespace spin
