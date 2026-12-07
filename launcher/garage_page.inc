// The Garage page: credits, the player's name and the car list. Included by gt6_launcher.cpp after game_saves.inc.
// The save itself is handled by garage_core.inc. Every change here makes a backup first (the same kind as on the
// Game saves page), refuses to run while the game is, and reads the save back afterwards.

namespace garage_page {

#include "garage_cars.inc"
#include "garage_balance.inc"  // garage4 fix-pics: each model's factory front weight share
// "47 : 53" (front : rear), or "-" when the model isn't in the table
wstring balance_text(unsigned code) {
    for (const Balance& b : kBalance)
        if (b.code == code) {
            wchar_t t[32];
            if (b.front % 10) swprintf(t, 32, L"%.1f : %.1f", b.front / 10.0, 100 - b.front / 10.0);
            else swprintf(t, 32, L"%d : %d", b.front / 10, 100 - b.front / 10);
            return t;
        }
    return L"-";
}

using garage::Car;
using garage::Save;

Save g_save, g_other;
bool g_loaded, g_ok, g_show_other, g_msg_bad;
wstring g_load_err, g_msg, g_filter, g_other_name;
int g_sort;  // 0 newest first, 1 by car number, 2 by distance
int g_screen;  // 0 the list, 1 comparing cars, 2 one car's condition
int g_car_slot;  // the car on view 2
std::vector<int> g_picked;  // up to 4 slots to compare
bool g_pick_stats;  // the comparison's list of stats to choose from is open
const size_t kMaxCompare = 4;
enum { E_CASH, E_FIRST, E_LAST, E_SEARCH, E_COUNT };
HWND g_edit[E_COUNT];
const float kHeaderH = 232, kCarRowH = 46;  // the part that stays still, and the rows that scroll under it
const wchar_t* const kBackupLabel = L"Before Garage edit";

wstring save_dir() {
    for (auto& d : saves::gt6_dirs(saves::live_dir()))
        if (saves::ends_with(d, L"-GAME6")) return saves::live_dir() + L"\\" + d;
    return L"";
}
std::string to_ascii(const wstring& s) {
    std::string o;
    for (wchar_t c : s) o += c < 128 ? (char)c : '\x01';  // garage_core refuses it, with a clear message
    return o;
}
wstring edit_text(int i) {
    int n = GetWindowTextLengthW(g_edit[i]);
    wstring s(n, 0);
    GetWindowTextW(g_edit[i], &s[0], n + 1);
    return trim(s);
}
std::vector<wstring> g_car_dirs;  // garage4: <hdd0>\...\car\<user> folders with the game's car pictures, found again on reload
void reload() {
    g_car_dirs.clear();
    g4::forget_pictures();
    g_loaded = true;
    g_ok = false;
    g_load_err.clear();
    wstring dir = save_dir();
    if (dir.empty()) {
        g_load_err = L"There's no save yet. It's made the first time the game saves.";
    } else if (g_save.load(dir, &g_load_err)) {
        g_ok = true;
        SetWindowTextW(g_edit[E_CASH], std::to_wstring(g_save.cash()).c_str());
        SetWindowTextW(g_edit[E_FIRST], saves::from_utf8(g_save.first_name()).c_str());
        SetWindowTextW(g_edit[E_LAST], saves::from_utf8(g_save.last_name()).c_str());
    }
    saves::reload();
    update_edits_visible();
}
void say(const wstring& s, bool bad = false) {
    g_msg = s;
    g_msg_bad = bad;
    InvalidateRect(g_main, nullptr, FALSE);
}
// The game keeps a picture of each car under its garage id. A copy starts with the original's.
void copy_pictures(unsigned from, unsigned to) {
    const wstring tail = L"\\game\\BCES01893\\USRDIR\\car";
    wchar_t a[16], b[16];
    swprintf(a, 16, L"%08x.png", from);
    swprintf(b, 16, L"%08x.png", to);
    for (const wstring& root : {g_cfg[L"hdd0"] + tail, g_cfg[L"hdd0_read"] + tail}) {
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &d);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wstring user = d.cFileName;
            if (user == L"." || user == L".." || !(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            for (const wchar_t* size : {L"L", L"S"}) {
                wstring dst = g_cfg[L"hdd0"] + tail;
                CreateDirectoryW(dst.c_str(), nullptr);
                dst += L"\\" + user;
                CreateDirectoryW(dst.c_str(), nullptr);
                dst += L"\\garage";
                CreateDirectoryW(dst.c_str(), nullptr);
                dst += wstring(L"\\") + size;
                CreateDirectoryW(dst.c_str(), nullptr);
                CopyFileW((root + L"\\" + user + L"\\garage\\" + size + L"\\" + a).c_str(), (dst + L"\\" + b).c_str(), FALSE);
            }
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
}
// Changes a fresh copy of the save in memory; only if that works is a backup made and the change written.
void change(const wstring& what, const std::function<bool(Save&, wstring*)>& fn, const wstring& done) {
    if (saves::blocked_by_game()) return;
    wstring err, dir = save_dir();
    Save s;
    if (dir.empty() || !s.load(dir, &err) || !fn(s, &err)) return say(err.empty() ? L"There's no save to change." : err, true);
    if (!saves::make_backup(wstring(kBackupLabel) + L": " + what, &err)) return say(err, true);
    if (!s.write(&err)) {
        reload();
        return say(err, true);
    }
    reload();
    say(done);
}
const saves::Backup* last_backup() {
    for (auto& b : saves::g_list)
        if (b.ours && !b.title.compare(0, wcslen(kBackupLabel), kBackupLabel)) return &b;
    return nullptr;
}
void undo() {
    if (saves::blocked_by_game()) return;
    const saves::Backup* b = last_backup();
    if (!b) return say(L"There's no change to undo.", true);
    const wstring path = b->path;
    ask(L"Undo the last change?", b->title + L"\n\nThe save goes back to how it was before that. Your save as it is now is backed up first.", L"Undo", L"Cancel", [path] {
        for (auto& r : saves::g_list)
            if (r.path == path) {
                wstring err;
                saves::Backup copy = r;
                bool ok = saves::do_restore(copy, &err);
                if (ok) saves::delete_backup(copy);  // so the next Undo goes one further back
                reload();
                say(ok ? L"Put back: " + copy.title : err, !ok);
                return;
            }
    });
}
const CarSpec* car_spec(unsigned code) {
    static const std::map<unsigned, const CarSpec*> specs = [] {
        std::map<unsigned, const CarSpec*> m;
        for (const CarSpec& s : kCarSpecs) m[s.code] = &s;
        return m;
    }();
    auto it = specs.find(code);
    return it == specs.end() ? nullptr : it->second;
}
// garage4: a name with its runs of spaces made one ("Lancer    1600" in the game's database)
wstring clean_name(const wchar_t* n) {
    wstring o;
    for (; *n; n++)
        if (!(iswspace(*n) && (o.empty() || o.back() == L' '))) o += iswspace(*n) ? L' ' : *n;
    while (!o.empty() && o.back() == L' ') o.pop_back();
    return o;
}
// garage4: "-" in the list means unknown (electric cars and some race cars): no "cc" after it.
wstring cc_text(const wchar_t* cc) {
    return !cc || !*cc || !wcscmp(cc, L"-") ? wstring(L"-") : wstring(cc) + L" cc";
}
wstring car_title(const Car& c) {
    const CarSpec* s = car_spec(c.code);
    return s ? clean_name(s->name) : L"Car no. " + std::to_wstring(c.code);
}
wstring km_text(double metres) {
    wchar_t b[32];
    swprintf(b, 32, L"%.1f km", metres / 1000.0);
    return b;
}
// The list keeps weight to the nearest 2 kg, so a stock car would look 1 kg out.
int weight_now(const Car& c, const CarSpec* s) {
    if (!c.weight_now) return s ? s->weight : 0;
    return s && c.weight_now - s->weight < 2 && s->weight - c.weight_now < 2 ? s->weight : c.weight_now;
}
wstring car_detail(const Car& c) {
    const CarSpec* s = car_spec(c.code);
    const int pp = c.pp_now ? c.pp_now : s ? s->pp : 0, bhp = c.bhp_now ? c.bhp_now : s ? s->bhp : 0, kg = weight_now(c, s);
    wchar_t b[128];
    swprintf(b, 128, L"PP %d  \u00b7  %d BHP  \u00b7  %d kg  \u00b7  %.1f km%s", pp, bhp, kg, c.odometer / 1000.0, c.current ? L"  \u00b7  Driving now" : L"");
    return b;
}
int part_stage(const PartStage* table, size_t n, unsigned id) {
    const PartStage* end = table + n;
    const PartStage* p = std::lower_bound(table, end, id, [](const PartStage& a, unsigned v) { return a.id < v; });
    return p != end && p->id == id ? p->stage : -1;
}
wstring stage_text(const PartStage* table, size_t n, unsigned id, const wchar_t* word) {
    if (id == 0xffffffffu) return L"None";
    const int stage = part_stage(table, n, id);
    return stage < 0 ? L"Unknown part" : stage == 0 ? L"None" : wstring(word) + L" " + std::to_wstring(stage);
}
wstring swapped_text(unsigned part, unsigned stock) { return part == stock ? L"Original" : L"Changed in save (no. " + std::to_wstring(part) + L")"; }

// What can be shown in a comparison. Factory figures come from the game's car database, "now" figures from its list.
struct Stat {
    const wchar_t* key;
    const wchar_t* label;
    bool on_by_default;
    std::function<wstring(const Car&, const CarSpec&)> value;
    bool added_later = false;  // garage4 fix-pics: on by default even in an ini that saved its list before it existed
    const wchar_t* short_label = nullptr;  // garage4 fix-pics: the name in the Stats to show popover, when shorter
};
wstring num_text(long long v, const wchar_t* unit = L"") { return saves::with_commas(v) + unit; }
const std::vector<Stat>& all_stats() {
    static const std::vector<Stat> list = {
        {L"pp", L"PP now", true, [](const Car& c, const CarSpec& s) { return std::to_wstring(c.pp_now ? c.pp_now : s.pp); }},
        {L"pp0", L"PP, factory", false, [](const Car&, const CarSpec& s) { return std::to_wstring(s.pp); }},
        {L"power", L"Power now", true, [](const Car& c, const CarSpec& s) { return num_text(c.bhp_now ? c.bhp_now : s.bhp, L" BHP"); }},
        {L"power0", L"Power, factory", false, [](const Car&, const CarSpec& s) { return num_text(s.bhp, L" BHP"); }},
        {L"torque", L"Torque, factory", true, [](const Car&, const CarSpec& s) { wchar_t b[32]; swprintf(b, 32, L"%.1f kgfm", s.torque / 100.0); return wstring(b); }},
        {L"weight", L"Weight now", true, [](const Car& c, const CarSpec& s) { return num_text(weight_now(c, &s), L" kg"); }},
        {L"weight0", L"Weight, factory", false, [](const Car&, const CarSpec& s) { return num_text(s.weight, L" kg"); }},
        {L"balance", L"Weight balance (front : rear)", true, [](const Car&, const CarSpec& s) { return balance_text(s.code); }, true, L"Weight balance"},
        {L"drive", L"Drivetrain", true, [](const Car&, const CarSpec& s) { return wstring(s.drive); }},
        {L"aspiration", L"Aspiration", true, [](const Car&, const CarSpec& s) { return wstring(s.aspiration); }},
        {L"engine", L"Engine layout", true, [](const Car&, const CarSpec& s) { return wstring(s.layout); }},
        {L"cc", L"Displacement", true, [](const Car&, const CarSpec& s) { return cc_text(s.cc); }},
        {L"redline", L"Red line", false, [](const Car&, const CarSpec& s) { return num_text(s.redline * 100, L" rpm"); }},
        {L"length", L"Length", false, [](const Car&, const CarSpec& s) { return num_text(s.length, L" mm"); }},
        {L"width", L"Width", false, [](const Car&, const CarSpec& s) { return num_text(s.width, L" mm"); }},
        {L"height", L"Height", false, [](const Car&, const CarSpec& s) { return num_text(s.height, L" mm"); }},
        {L"wheelbase", L"Wheelbase", false, [](const Car&, const CarSpec& s) { return num_text(s.wheelbase, L" mm"); }},
        {L"year", L"Year", true, [](const Car&, const CarSpec& s) { return std::to_wstring(s.year); }},
        {L"maker", L"Maker", false, [](const Car&, const CarSpec& s) { wstring m = s.maker; if (!m.empty()) m[0] = towupper(m[0]); return m; }},
        {L"price", L"Dealer price", false, [](const Car&, const CarSpec& s) { return L"Cr. " + num_text(s.price); }},
        {L"odometer", L"Distance driven", true, [](const Car& c, const CarSpec&) { return km_text((double)c.odometer); }},
        {L"oil", L"Oil used for", true, [](const Car& c, const CarSpec&) { return km_text(std::max(0.f, c.oil_m)); }},
        {L"enginewear", L"Engine used for", true, [](const Car& c, const CarSpec&) { return km_text(c.engine_m); }},
        {L"body", L"Body used for", true, [](const Car& c, const CarSpec&) { return km_text(c.body_m); }},
        {L"dirt", L"Dirt", true, [](const Car& c, const CarSpec&) { return std::to_wstring(c.dirt * 100 / 255) + L"%"; }},
        {L"grime", L"Wheel dirt", false, [](const Car& c, const CarSpec&) { return std::to_wstring(c.grime * 100 / 255) + L"%"; }},
        {L"tune", L"Engine tune", true, [](const Car& c, const CarSpec&) { return stage_text(kNaTune, std::size(kNaTune), c.natune_part, L"Stage"); }},
        {L"turbo", L"Turbo kit", true, [](const Car& c, const CarSpec&) { return stage_text(kTurbo, std::size(kTurbo), c.turbo_part, L"Level"); }},
        {L"chassis", L"Chassis part", false, [](const Car& c, const CarSpec& s) { return swapped_text(c.chassis_part, s.chassis); }},
    };
    return list;
}
bool stat_on(const Stat& s) {
    const wstring& saved = g_cfg[L"garage_compare_stats"];
    if (saved.empty()) return s.on_by_default;
    if (s.added_later && (L"," + saved + L",").find(wstring(L",-") + s.key + L",") != wstring::npos) return false;  // ticked off
    if (s.added_later && (L"," + saved + L",").find(wstring(L",") + s.key + L",") == wstring::npos) return s.on_by_default;
    return (L"," + saved + L",").find(wstring(L",") + s.key + L",") != wstring::npos;
}
void toggle_stat(const Stat& s) {
    wstring out;
    for (const Stat& e : all_stats()) {
        const bool on = &e == &s ? !stat_on(e) : stat_on(e);
        if (on) out += (out.empty() ? L"" : L",") + wstring(e.key);
        else if (e.added_later) out += (out.empty() ? L"-" : L",-") + wstring(e.key);  // (remember it was ticked off)
    }
    g_cfg[L"garage_compare_stats"] = out.empty() ? L"none" : out;
    save_now();
}
bool is_picked(int slot) { return std::find(g_picked.begin(), g_picked.end(), slot) != g_picked.end(); }
void toggle_pick(int slot) {
    auto it = std::find(g_picked.begin(), g_picked.end(), slot);
    if (it != g_picked.end()) g_picked.erase(it);
    else if (g_picked.size() >= kMaxCompare) return say(L"You can compare up to 4 cars.", true);
    else g_picked.push_back(slot);
    InvalidateRect(g_main, nullptr, FALSE);
}
const Car* find_car(int slot) {
    for (auto& c : g_save.cars())
        if (c.slot == slot) return &c;
    return nullptr;
}
void set_view(int v) {
    g_screen = v;
    g_scroll[P_GARAGE] = 0;
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}
std::vector<Car> shown_cars(const Save& s) {
    std::vector<Car> out;
    wstring f = g_filter;
    std::transform(f.begin(), f.end(), f.begin(), towlower);
    for (auto& c : s.cars()) {
        wstring name = car_title(c) + L" " + std::to_wstring(c.code);
        std::transform(name.begin(), name.end(), name.begin(), towlower);
        if (f.empty() || name.find(f) != wstring::npos) out.push_back(c);
    }
    // garage4: 0 newest, 1 name, 2 power, 3 distance
    auto power = [](const Car& c) { const CarSpec* s = car_spec(c.code); return c.bhp_now ? c.bhp_now : s ? s->bhp : 0; };
    std::stable_sort(out.begin(), out.end(), [&](const Car& a, const Car& b) {
        return g_sort == 1 ? car_title(a) < car_title(b) : g_sort == 2 ? power(a) > power(b) : g_sort == 3 ? a.odometer > b.odometer : a.id > b.id;
    });
    return out;
}
void pick_other_save() {
    BROWSEINFOW bi{};
    bi.hwndOwner = g_main;
    bi.lpszTitle = L"Choose a GT6 save folder (one with files named GT6_1.0, GT6_1.1 and so on)";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi);
    if (!id) return;
    wchar_t b[MAX_PATH];
    bool got = SHGetPathFromIDListW(id, b);
    CoTaskMemFree(id);
    if (!got) return;
    wstring err;
    if (!g_other.load(b, &err)) return say(err, true);
    g_other_name = b;
    g_show_other = true;
    g_scroll[P_GARAGE] = 0;
    update_edits_visible();
    say(L"");
}

}  // namespace garage_page

// garage4: the page itself (tabs My garage, Compare cars, Car Dealers, GT Mode prizes) and its edit boxes.
#include "garage4_pages.inc"
