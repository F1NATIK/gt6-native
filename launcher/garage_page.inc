// The Garage page: credits, the player's name and the car list. Included by gt6_launcher.cpp after game_saves.inc.
// The save itself is handled by garage_core.inc. Every change here makes a backup first (the same kind as on the
// Game saves page), refuses to run while the game is, and reads the save back afterwards.

namespace garage_page {

#include "garage_cars.inc"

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
void reload() {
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
wstring car_title(const Car& c) {
    const CarSpec* s = car_spec(c.code);
    return s ? s->name : L"Car no. " + std::to_wstring(c.code);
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
        {L"drive", L"Drivetrain", true, [](const Car&, const CarSpec& s) { return wstring(s.drive); }},
        {L"aspiration", L"Aspiration", true, [](const Car&, const CarSpec& s) { return wstring(s.aspiration); }},
        {L"engine", L"Engine layout", true, [](const Car&, const CarSpec& s) { return wstring(s.layout); }},
        {L"cc", L"Displacement", true, [](const Car&, const CarSpec& s) { return wstring(s.cc) + L" cc"; }},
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
    return (L"," + saved + L",").find(wstring(L",") + s.key + L",") != wstring::npos;
}
void toggle_stat(const Stat& s) {
    wstring out;
    for (const Stat& e : all_stats()) {
        const bool on = &e == &s ? !stat_on(e) : stat_on(e);
        if (on) out += (out.empty() ? L"" : L",") + wstring(e.key);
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
    std::stable_sort(out.begin(), out.end(), [](const Car& a, const Car& b) {
        return g_sort == 1 ? a.code < b.code : g_sort == 2 ? a.odometer > b.odometer : a.id > b.id;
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

void draw_garage_cars(float x, float top) {
    using namespace garage_page;
    Save& src = g_show_other ? g_other : g_save;
    std::vector<Car> list = shown_cars(src);
    float y = top - g_scroll[P_GARAGE];
    if (list.empty()) {
        rrect(x, y, kCW, 54, 10, C_CARD);
        text(g_filter.empty() ? L"No cars here." : L"No cars match that search.", x + 16, y, kCW - 32, 54, F_BODY, C_MUTED);
        y += 54;
    }
    for (const Car& c : list) {
        if (y + kCarRowH > top && y < kH) {
            rrect(x, y, kCW, kCarRowH - 6, 8, C_CARD);
            const int slot = c.slot;
            const bool clear = y >= top;  // no clicks on a row sliding under the fixed part
            const float tx = g_show_other ? x + 14 : x + 42;
            text(car_title(c), tx, y + 2, x + kCW - 262 - tx, 20, F_BODY_B, C_TEXT);
            text(car_detail(c), tx, y + 20, x + kCW - 262 - tx, 18, F_SMALL, C_MUTED);
            if (!g_show_other) {
                const bool on = is_picked(slot);
                rrect(x + 12, y + 10, 20, 20, 5, on ? C_ACCENT : C_CTRL);
                if (on) text(L"\u2713", x + 12, y + 10, 20, 20, F_SMALL, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                if (clear) hit(x + 6, y, 32, kCarRowH - 6, [slot] { toggle_pick(slot); });
            }
            const float by = y + 5, bh = kCarRowH - 16;
            if (g_show_other) {
                if (clear) button(L"Add", x + kCW - 78, by, 66, bh, [slot] {
                    change(L"add a car", [slot](Save& s, wstring* err) { return s.add_car_from(g_other, slot, err); }, L"Car added.");
                }, true);
            } else if (clear) {
                const unsigned from = c.id;
                button(L"Condition", x + kCW - 262, by, 86, bh, [slot] {
                    g_car_slot = slot;
                    set_view(2);
                });
                button(L"Copy", x + kCW - 170, by, 74, bh, [slot, from] {
                    int made = -1;
                    change(L"copy a car", [slot, &made](Save& s, wstring* err) { return s.duplicate_car(slot, err, &made); }, L"Car copied. It's the newest car in the game's Car List.");
                    if (made >= 0) copy_pictures(from, (unsigned)made);
                });
                const wstring title = car_title(c);
                button(L"Remove", x + kCW - 88, by, 76, bh, [slot, title] {
                    if (saves::blocked_by_game()) return;
                    ask(L"Remove this car?", title + L"\n\nIt leaves the garage, as if sold, but you get no credits for it. Undo last change brings it back.", L"Remove", L"Cancel", [slot] {
                        change(L"remove a car", [slot](Save& s, wstring* err) { return s.remove_car(slot, err); }, L"Car removed.");
                    });
                });
            }
        }
        y += kCarRowH;
    }
    g_page_h[P_GARAGE] = y + 24 + g_scroll[P_GARAGE];
}

void draw_garage_compare(float x) {
    using namespace garage_page;
    const float top = kPad + 96;
    std::vector<const Car*> cars;
    for (int slot : g_picked)
        if (const Car* c = find_car(slot)) cars.push_back(c);
    const float lw = 150, cw = cars.empty() ? 0 : (kCW - lw) / cars.size();
    float y = top - g_scroll[P_GARAGE];
    auto row = [&](const wstring& label, int i, const std::function<wstring(const Car&, const CarSpec&)>& fn) {
        if (y + 30 > top && y < kH) {
            if (i & 1) rrect(x, y, kCW, 30, 6, C_CARD);
            text(label, x + 12, y, lw - 16, 30, F_SMALL, C_MUTED);
            for (size_t k = 0; k < cars.size(); k++) {
                const CarSpec* s = car_spec(cars[k]->code);
                text(s ? fn(*cars[k], *s) : wstring(L"-"), x + lw + k * cw, y, cw - 8, 30, F_BODY, C_TEXT);
            }
        }
        y += 30;
    };
    if (g_pick_stats) {
        // three columns of tick boxes; what's chosen stays in the launcher's ini
        const auto& stats = all_stats();
        const float sw = kCW / 3;
        const int rows = (int)(stats.size() + 2) / 3;
        rrect(x, y, kCW, rows * 32.f + 16, 10, C_CARD);
        for (size_t i = 0; i < stats.size(); i++) {
            const float sx = x + 12 + (i % 3) * sw, sy = y + 8 + (i / 3) * 32.f;
            const bool on = stat_on(stats[i]);
            rrect(sx, sy + 5, 20, 20, 5, on ? C_ACCENT : C_CTRL);
            if (on) text(L"\u2713", sx, sy + 5, 20, 20, F_SMALL, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            text(stats[i].label, sx + 28, sy, sw - 44, 30, F_BODY, C_TEXT);
            if (sy >= top) {
                const Stat* st = &stats[i];
                hit(sx, sy, sw - 16, 30, [st] {
                    toggle_stat(*st);
                    InvalidateRect(g_main, nullptr, FALSE);
                });
            }
        }
        y += rows * 32.f + 28;
    }
    int i = 0;
    for (const Stat& st : all_stats())
        if (stat_on(st)) row(st.label, i++, st.value);
    g_page_h[P_GARAGE] = y + 24 + g_scroll[P_GARAGE];
    fill(kSide, 0, kW - kSide, top - 4, C_BG);
    text(L"Compare cars", x, kPad, 300, 34, F_H1, C_TEXT);
    button(L"Back", x + kCW - 76, kPad, 76, 32, [] { set_view(0); });
    button(g_pick_stats ? L"Hide stats list" : L"Choose stats", x + kCW - 206, kPad, 122, 32, [] {
        g_pick_stats = !g_pick_stats;
        g_scroll[P_GARAGE] = 0;
        InvalidateRect(g_main, nullptr, FALSE);
    });
    for (size_t k = 0; k < cars.size(); k++) text(car_title(*cars[k]), x + lw + k * cw, kPad + 42, cw - 8, 44, F_BODY_B, C_TEXT, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
}
void draw_garage_condition(float x) {
    using namespace garage_page;
    const Car* c = find_car(g_car_slot);
    if (!c) return set_view(0);
    float y = kPad;
    text(car_title(*c), x, y, kCW - 90, 34, F_H1, C_TEXT);
    button(L"Back", x + kCW - 76, y, 76, 32, [] { set_view(0); });
    y += 46;
    const float gap = 10, tw = (kCW - gap * 4) / 5;
    const std::pair<const wchar_t*, wstring> tiles[] = {{L"Distance driven", km_text((double)c->odometer)}, {L"Oil used for", km_text(std::max(0.f, c->oil_m))}, {L"Engine used for", km_text(c->engine_m)}, {L"Body used for", km_text(c->body_m)}, {L"Dirt", std::to_wstring(c->dirt * 100 / 255) + L"%"}};
    int n = 0;
    for (auto& t : tiles) saves::stat_tile(x + (n++) * (tw + gap), y, tw, t.first, t.second);
    y += 62 + 18;
    const wstring note = L"These are in distance because that's what the save holds. The game decides when to recommend a service from them, and the point it does that isn't known yet: its Pit Service page has the last word.";
    const float nh = text_height(note, kCW, F_SMALL);
    text(note, x, y, kCW, nh + 2, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
    y += nh + 18;
    draw_section(L"Service, free", x, y);
    y += 28;
    struct Job {
        const wchar_t* label;
        int what;
        const wchar_t* done;
    };
    static const Job jobs[] = {{L"Wash", Save::SERVICE_WASH, L"Car washed."}, {L"Change oil", Save::SERVICE_OIL, L"Oil changed."}, {L"Overhaul engine", Save::SERVICE_ENGINE, L"Engine overhauled."},
                               {L"Restore body", Save::SERVICE_BODY, L"Body restored."}, {L"All of it", Save::SERVICE_WASH | Save::SERVICE_OIL | Save::SERVICE_ENGINE | Save::SERVICE_BODY, L"Car serviced."}};
    float bx = x;
    const int slot = c->slot;
    for (const Job& j : jobs) {
        const float bw = 128;
        const Job* jp = &j;
        button(j.label, bx, y, bw, 34, [slot, jp] {
            change(jp->label, [slot, jp](Save& s, wstring* err) { return s.service_car(slot, jp->what, err); }, jp->done);
        }, j.what > 8);
        bx += bw + 10;
    }
    y += 34 + 12;
    const bool running = saves::game_is_running();
    if (running || !g_msg.empty()) text(running ? L"Close the game before changing anything here." : g_msg, x, y, kCW, 22, F_SMALL, running || g_msg_bad ? C_AMBER : C_GREEN);
    g_page_h[P_GARAGE] = 0;
}
void draw_garage(float x, float) {
    using namespace garage_page;
    if (!g_loaded) reload();
    if (g_ok && g_screen == 1) return draw_garage_compare(x);
    if (g_ok && g_screen == 2) return draw_garage_condition(x);
    // the cars first, because they slide under the part that stays still
    const float top = kPad + kHeaderH;
    if (g_ok) draw_garage_cars(x, top);
    fill(kSide, 0, kW - kSide, top - 8, C_BG);
    float y = draw_page_title(P_GARAGE, x, kPad);
    if (!g_ok) {
        const float h = text_height(g_load_err, kCW - 32, F_BODY) + 28;
        rrect(x, y, kCW, h, 10, C_CARD);
        text(g_load_err, x + 16, y + 14, kCW - 32, h - 28, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
        g_page_h[P_GARAGE] = 0;
        return;
    }
    // credits and name: the edit boxes are real windows placed over these
    const float gap = 10, cw = 220, nw = kCW - cw - gap, h = 66;
    rrect(x, y, cw, h, 10, C_CARD);
    text(L"Credits", x + 14, y + 7, 100, 18, F_SMALL, C_MUTED);
    rrect(x + 14, y + 28, 118, 28, 6, C_CTRL);
    button(L"Set", x + cw - 76, y + 26, 62, 32, [] {
        const wstring v = edit_text(E_CASH);
        for (wchar_t c : v)
            if (!iswdigit(c)) return say(L"Credits have to be a whole number.", true);
        const long long n = _wtoi64(v.c_str());
        change(L"credits", [n](Save& s, wstring* err) { return s.set_cash(n, err); }, L"Credits changed.");
    });
    const float nx = x + cw + gap;
    rrect(nx, y, nw, h, 10, C_CARD);
    text(L"First name", nx + 14, y + 7, 110, 18, F_SMALL, C_MUTED);
    text(L"Last name", nx + 150, y + 7, 110, 18, F_SMALL, C_MUTED);
    rrect(nx + 14, y + 28, 126, 28, 6, C_CTRL);
    rrect(nx + 150, y + 28, 126, 28, 6, C_CTRL);
    button(L"Set", nx + nw - 76, y + 26, 62, 32, [] {
        const std::string a = to_ascii(edit_text(E_FIRST)), b = to_ascii(edit_text(E_LAST));
        change(L"name", [a, b](Save& s, wstring* err) { return s.set_name(a, b, err); }, L"Name changed.");
    });
    y += h + 10;
    // the rest of the page's actions
    const bool running = saves::game_is_running();
    button(L"Undo last change", x, y, 150, 32, [] { undo(); });
    wstring info = running ? L"Close the game before changing anything here." : g_msg.empty() ? L"Each change backs up your save first. The backups are on the Game saves page." : g_msg;
    text(info, x + 162, y, kCW - 162 - 136, 32, F_SMALL, running || (g_msg_bad && !g_msg.empty()) ? C_AMBER : g_msg.empty() ? C_MUTED : C_GREEN);
    wstring cmp = L"Compare (" + std::to_wstring(g_picked.size()) + L")";
    button(cmp, x + kCW - 126, y, 126, 32, [] {
        if (g_picked.empty()) return say(L"Tick up to 4 cars below, then press Compare.", true);
        set_view(1);
    }, !g_picked.empty());
    y += 32 + 12;
    // the list's heading
    if (g_show_other) {
        text(L"Cars in that save", x, y, 150, 30, F_BODY_B, C_TEXT);
        text(g_other_name, x + 150, y, kCW - 240, 30, F_SMALL, C_MUTED);
        button(L"Back", x + kCW - 80, y, 80, 30, [] {
            g_show_other = false;
            g_scroll[P_GARAGE] = 0;
            update_edits_visible();
            InvalidateRect(g_main, nullptr, FALSE);
        });
    } else {
        text(std::to_wstring(g_save.cars().size()) + L" cars", x, y, 70, 30, F_BODY_B, C_TEXT);
        rrect(x + 72, y + 1, 150, 28, 6, C_CTRL);
        static const wchar_t* const names[3] = {L"Newest", L"Number", L"Distance"};
        const float sw = 76, sx = x + kCW - sw * 3 - 128;
        rrect(sx, y, sw * 3, 30, 8, C_CTRL);
        for (int i = 0; i < 3; i++) {
            const float bx = sx + sw * i;
            const bool cur = g_sort == i;
            if (cur) rrect(bx + 2, y + 2, sw - 4, 26, 6, C_ACCENT);
            else if (hot(bx, y, sw, 30)) rrect(bx + 2, y + 2, sw - 4, 26, 6, C_CTRL_HI);
            text(names[i], bx, y, sw, 30, cur ? F_BTN : F_SMALL, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (!cur)
                hit(bx, y, sw, 30, [i] {
                    g_sort = i;
                    g_scroll[P_GARAGE] = 0;
                    InvalidateRect(g_main, nullptr, FALSE);
                });
        }
        button(L"Add from a save", x + kCW - 120, y, 120, 30, [] { pick_other_save(); });
    }
}
void place_garage_edits() {
    using namespace garage_page;
    const float x = kX, y = kPad + 62;  // below the page title
    const float nx = x + 220 + 10;
    SetWindowPos(g_edit[E_CASH], nullptr, pxx(x + 20), pxy(y + 39), px(106), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g_edit[E_FIRST], nullptr, pxx(nx + 20), pxy(y + 39), px(114), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g_edit[E_LAST], nullptr, pxx(nx + 156), pxy(y + 39), px(114), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g_edit[E_SEARCH], nullptr, pxx(x + 80), pxy(y + 66 + 10 + 32 + 12 + 11), px(136), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
}
void garage_edits_visible(bool page_shown) {
    using namespace garage_page;
    for (int i = 0; i < E_COUNT; i++)
        if (g_edit[i]) {
            bool show = page_shown && g_ok && g_screen == 0 && (i != E_SEARCH || !g_show_other);
            ShowWindow(g_edit[i], show ? SW_SHOWNA : SW_HIDE);
        }
}
void garage_edit_changed(HWND h) {
    using namespace garage_page;
    if (h != g_edit[E_SEARCH]) return;
    g_filter = edit_text(E_SEARCH);
    g_scroll[P_GARAGE] = 0;
    InvalidateRect(g_main, nullptr, FALSE);
}
// A new font size after the window was resized (the launcher's WM_SIZE), and the edits put in their new places.
void garage_refont(HFONT font) {
    using namespace garage_page;
    for (int i = 0; i < E_COUNT; i++)
        if (g_edit[i]) SendMessageW(g_edit[i], WM_SETFONT, (WPARAM)font, TRUE);
    if (g_edit[0]) place_garage_edits();
}
void create_garage_edits(HINSTANCE inst, HFONT font) {
    using namespace garage_page;
    for (int i = 0; i < E_COUNT; i++) {
        g_edit[i] = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL | (i == E_CASH ? ES_NUMBER : 0), 0, 0, 10, 10, g_main, nullptr, inst, nullptr);
        SendMessageW(g_edit[i], WM_SETFONT, (WPARAM)font, TRUE);
    }
    SendMessageW(g_edit[E_CASH], EM_SETLIMITTEXT, 9, 0);
    SendMessageW(g_edit[E_FIRST], EM_SETLIMITTEXT, 16, 0);
    SendMessageW(g_edit[E_LAST], EM_SETLIMITTEXT, 16, 0);
    SendMessageW(g_edit[E_SEARCH], EM_SETCUEBANNER, TRUE, (LPARAM)L"Search");
    place_garage_edits();
}
