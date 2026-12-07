// garage4: the Garage page in the GT4 launcher's style. Included at the end of garage_page.inc, so everything in
// namespace garage_page (the save, change(), undo(), car_spec(), all_stats() ...) is here to use.
//   tabs: My garage | Compare cars | Car Dealers | GT Mode prizes, with a one-line save summary under them
//   every change to the save still goes through change(): backup first, refused while the game runs, read back after

#include "career_data.inc"  // GT Mode event names and prize cars from the player's own game files
#include "car_thumbs.inc"   // garage4 fix-pics: car pictures made from the player's own game files

namespace garage_page {

int g_tab;        // 0 My garage, 1 Compare cars, 2 Car Dealers, 3 GT Mode prizes
int g_sel = -1;   // the car on My garage's detail card (its slot)
float g_list_scroll, g_list_h, g_detail_scroll, g_detail_h, g_tab_scroll[4], g_tab_h[4], g_pop_scroll, g_pop_h;
int g_cmp[4] = {-1, -1, -1, -1};  // Compare cars: the slot on each card, -1 none
bool g_cmp_filled;
bool g_names_open;  // the Credits and name popover (it has the edit boxes)
bool g_page_shown;
Rect g_edit_rc[E_COUNT];
const float kTopH = 158;  // title, description, tabs and summary (below kPad): the part that stays still

// ---- units (launcher only, kept in the ini) ----
int power_unit() { const wstring& v = g_cfg[L"garage_power_unit"]; return v == L"hp" ? 1 : v == L"kw" ? 2 : 0; }
int torque_unit() { const wstring& v = g_cfg[L"garage_torque_unit"]; return v == L"kgfm" ? 1 : v == L"lbft" ? 2 : 0; }
double power_num(int bhp) { return power_unit() == 0 ? bhp * 1.01387 : power_unit() == 1 ? bhp : bhp * 0.745700; }
double torque_num(int t100) { return torque_unit() == 0 ? t100 / 100.0 * 9.80665 : torque_unit() == 1 ? t100 / 100.0 : t100 / 100.0 * 7.23301; }
const wchar_t* power_word() { return power_unit() == 0 ? L"PS" : power_unit() == 1 ? L"hp" : L"kW"; }
wstring power_text(int bhp) { return bhp <= 0 ? L"-" : saves::with_commas(std::lround(power_num(bhp))) + L" " + power_word(); }
wstring torque_text(int t100) {
    if (t100 <= 0) return L"-";
    wchar_t b[40];
    if (torque_unit() == 1) swprintf(b, 40, L"%.1f kgfm", torque_num(t100));
    else swprintf(b, 40, L"%ld %ls", std::lround(torque_num(t100)), torque_unit() == 0 ? L"Nm" : L"lb-ft");
    return b;
}

// ---- makers: the game's id ("alfaromeo") shown as the start of its cars' names ("Alfa Romeo") ----
wstring maker_name(const wchar_t* id) {
    static std::map<wstring, wstring> names = [] {
        std::map<wstring, wstring> m;
        for (const CarSpec& s : kCarSpecs) {
            if (m.count(s.maker)) continue;
            wstring want = s.maker, got, shown, word, all = wstring(s.name) + L" ";
            for (size_t a = 0, b; (b = all.find(L' ', a)) != wstring::npos; a = b + 1) {
                word = all.substr(a, b - a);
                if (word.empty()) continue;
                for (wchar_t c : word)
                    if (iswalnum(c)) got += towlower(c);
                shown += (shown.empty() ? L"" : L" ") + word;
                if (got == want) {
                    m[s.maker] = shown;
                    break;
                }
                if (got.size() >= want.size()) break;
            }
        }
        return m;
    }();
    auto it = names.find(id);
    if (it != names.end()) return it->second;
    // not at the start of any car name: "au_ford" -> "Au Ford", short ids like "asl" -> "ASL"
    wstring s = id;
    const bool caps = s.size() <= 3;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == L'_') s[i] = L' ';
        else if (caps || i == 0 || s[i - 1] == L' ') s[i] = towupper(s[i]);
    }
    return s;
}
wstring maker_of(unsigned code) {
    const CarSpec* s = car_spec(code);
    return s ? maker_name(s->maker) : L"";
}

// ---- pictures: the game's own picture of each owned car, else one per model in <launcher>\car_pictures\<code>.png ----
// (made from the player's game files by car_thumbs.inc on first use; the save's garage pictures are only used when
// they're plain PNGs: the game's own are stored scrambled, so they fail to load and the model picture shows)
const std::vector<wstring>& car_dirs() {
    if (!g_car_dirs.empty()) return g_car_dirs;
    for (const wstring& root : {g_cfg[L"hdd0"], g_cfg[L"hdd0_read"]}) {
        const wstring base = root + L"\\game\\BCES01893\\USRDIR\\car";
        WIN32_FIND_DATAW d;
        HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &d);
        if (h == INVALID_HANDLE_VALUE) continue;
        do
            if ((d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && d.cFileName[0] != L'.') g_car_dirs.push_back(base + L"\\" + d.cFileName + L"\\garage\\L\\");
        while (FindNextFileW(h, &d));
        FindClose(h);
    }
    if (g_car_dirs.empty()) g_car_dirs.push_back(L"?");
    return g_car_dirs;
}
// <code>.png, or for a car with several versions <code>_NN.png (the lowest NN). Found once per code.
gp::Bitmap* model_picture(unsigned code, bool side = false) {
    static std::map<unsigned, wstring> paths[2];
    static int gen = -1;
    carpics::ensure();  // garage4 fix-pics
    if (gen != carpics::g_gen) {  // (more pictures were written: look again)
        gen = carpics::g_gen;
        paths[0].clear(), paths[1].clear();
    }
    auto it = paths[side].find(code);
    if (it == paths[side].end()) {
        wstring found;
        const wstring sub = side ? L"\\car_pictures_S\\" : L"\\car_pictures\\";
        for (const wstring& d : {g_dir + sub, folder_of(g_cfg[L"gt6_exe"]) + sub}) {
            const wstring exact = d + std::to_wstring(code) + L".png";
            if (file_exists(exact)) {
                found = exact;
                break;
            }
            WIN32_FIND_DATAW f;
            HANDLE h = FindFirstFileW((d + std::to_wstring(code) + L"_*.png").c_str(), &f);
            if (h == INVALID_HANDLE_VALUE) continue;
            wstring best = f.cFileName;
            while (FindNextFileW(h, &f))
                if (wstring(f.cFileName) < best) best = f.cFileName;
            FindClose(h);
            found = d + best;
            break;
        }
        it = paths[side].emplace(code, found).first;
    }
    return it->second.empty() ? nullptr : g4::picture(it->second);
}
gp::Bitmap* owned_picture(unsigned id) {
    wchar_t b[24];
    swprintf(b, 24, L"%08x.png", id);
    for (const wstring& d : car_dirs())
        if (gp::Bitmap* p = g4::picture(d + b)) return p;
    return nullptr;
}
gp::Bitmap* car_picture(const Car& c) {
    if (gp::Bitmap* p = owned_picture(c.id)) return p;
    return model_picture(c.code);
}
gp::Bitmap* code_picture(unsigned code) {
    if (gp::Bitmap* p = model_picture(code)) return p;
    for (auto& c : g_save.cars())
        if (c.code == code)
            if (gp::Bitmap* p = owned_picture(c.id)) return p;
    return nullptr;
}
void draw_car_picture(gp::Bitmap* b, unsigned code, float x, float y, float w, float h) {
    if (b) {
        g4::placeholder(x, y, w, h, L"");  // (the game's thumbnails have see-through backgrounds)
        g4::draw_picture(b, x + 6, y + 6, w - 12, h - 12, false);
    } else {
        g4::placeholder(x, y, w, h, maker_of(code));
    }
}

// ---- small helpers ----
int bhp_of(const Car& c) { const CarSpec* s = car_spec(c.code); return c.bhp_now ? c.bhp_now : s ? s->bhp : 0; }
int pp_of(const Car& c) { const CarSpec* s = car_spec(c.code); return c.pp_now ? c.pp_now : s ? s->pp : 0; }
wstring row_line(const Car& c) {
    const CarSpec* s = car_spec(c.code);
    wchar_t b[160];
    swprintf(b, 160, L"%.1f km  ·  %ls  ·  PP %d  ·  %ls kg%ls", c.odometer / 1000.0, power_text(bhp_of(c)).c_str(), pp_of(c), saves::with_commas(weight_now(c, s)).c_str(),
             c.current ? L"  ·  driving" : L"");
    return b;
}
void select_car(int slot) {
    g_sel = slot;
    g_detail_scroll = 0;
    InvalidateRect(g_main, nullptr, FALSE);
}
void set_tab(int t) {
    g_tab = t;
    g4::close_popover();
    update_edits_visible();
    InvalidateRect(g_main, nullptr, FALSE);
}
// Oil, engine and body as fractions of a reference distance, for the bars. The game's own limits aren't known yet.
const float kOilRef = 5000e3f, kEngineRef = 100000e3f, kBodyRef = 50000e3f;

// ---- edit boxes: placed where the last paint drew their boxes ----
void place_edit(int i, float x, float y, float w) {
    Rect r{x, y, w, 18};
    if (r.x == g_edit_rc[i].x && r.y == g_edit_rc[i].y && r.w == g_edit_rc[i].w) return;
    g_edit_rc[i] = r;
    if (g_edit[i]) SetWindowPos(g_edit[i], nullptr, pxx(x), pxy(y), px(w), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
}
void apply_edits() {
    const bool pop = g4::popover_open();
    for (int i = 0; i < E_COUNT; i++) {
        if (!g_edit[i]) continue;
        bool show = g_page_shown && g_ok && g_edit_rc[i].w > 0;
        if (i == E_SEARCH) show = show && g_tab == 0 && !g_show_other && !pop;
        else show = show && pop && g_names_open;
        if (!!IsWindowVisible(g_edit[i]) != show) ShowWindow(g_edit[i], show ? SW_SHOWNA : SW_HIDE);
    }
}
void edit_box(int i, float x, float y, float w) {
    rrect(x, y, w, 30, 7, C_CTRL);
    place_edit(i, x + 10, y + 6, w - 20);
}

// ---- popovers ----
// A list of owned cars to pick from, under (x, y).
void open_car_picker(float x, float y, float w, std::function<void(int)> pick) {
    g_names_open = false;
    g_pop_scroll = 0;
    g4::open_popover([x, y, w, pick] {
        const auto& cars = g_save.cars();
        const float pw = std::max(w, 340.f), rh = 44;
        float py = y, ph = std::min(cars.size() * rh + 12, 440.f);
        if (py + ph > kH - 12) py = std::max(12.f, kH - 12 - ph);
        const float px0 = std::min(x, kW - pw - 12);
        g4::pop_card(px0, py, pw, ph);
        g4::scroll_region(px0, py + 6, pw, ph - 12, &g_pop_scroll, g_pop_h);
        g4::Clip clip(px0, py + 6, pw - 8, ph - 12);
        float ry = py + 6 - g_pop_scroll;
        std::vector<Car> all = g_save.cars();
        std::stable_sort(all.begin(), all.end(), [](const Car& a, const Car& b) { return car_title(a) < car_title(b); });
        for (const Car& c : all) {
            if (ry + rh > py && ry < py + ph) {
                if (hot(px0 + 6, ry, pw - 20, rh - 2)) rrect(px0 + 6, ry, pw - 20, rh - 2, 7, C_CTRL_HI);
                g4::caps_label(maker_of(c.code), px0 + 16, ry + 3, pw - 40);
                text(car_title(c), px0 + 16, ry + 19, pw - 40, 20, F_BODY, C_TEXT);
                const int slot = c.slot;
                hit(px0 + 6, ry, pw - 20, rh - 2, [pick, slot] {
                    g4::close_popover();
                    pick(slot);
                });
            }
            ry += rh;
        }
        g_pop_h = ry + g_pop_scroll - (py + 6);
    });
}
void open_names() {
    g_names_open = true;
    g4::open_popover([] {
        const float w = 440, h = 236, x = (kW - w) / 2, y = (kH - h) / 2;
        g4::pop_card(x, y, w, h);
        text(L"Credits and name", x + 24, y + 18, w - 48, 28, F_VALUE, C_TEXT);
        text(L"Credits", x + 24, y + 56, 120, 18, F_SMALL, C_MUTED);
        edit_box(E_CASH, x + 24, y + 76, 200);
        g4::tbutton(L"Set credits", x + w - 24 - 130, y + 76, 130, 30, [] {
            const wstring v = edit_text(E_CASH);
            for (wchar_t c : v)
                if (!iswdigit(c)) return say(L"Credits have to be a whole number.", true);
            const long long n = _wtoi64(v.c_str());
            g4::close_popover();
            change(L"credits", [n](Save& s, wstring* err) { return s.set_cash(n, err); }, L"Credits changed.");
        });
        text(L"First name", x + 24, y + 118, 120, 18, F_SMALL, C_MUTED);
        text(L"Last name", x + 164, y + 118, 120, 18, F_SMALL, C_MUTED);
        edit_box(E_FIRST, x + 24, y + 138, 130);
        edit_box(E_LAST, x + 164, y + 138, 130);
        g4::tbutton(L"Set name", x + w - 24 - 130, y + 138, 130, 30, [] {
            const std::string a = to_ascii(edit_text(E_FIRST)), b = to_ascii(edit_text(E_LAST));
            g4::close_popover();
            change(L"name", [a, b](Save& s, wstring* err) { return s.set_name(a, b, err); }, L"Name changed.");
        });
        text(L"Each change backs up your save first.", x + 24, y + h - 44, w - 48 - 100, 30, F_SMALL, C_MUTED);
        g4::tbutton(L"Close", x + w - 24 - 90, y + h - 46, 90, 30, [] { g4::close_popover(); });
        apply_edits();
    }, true);
}

// ---- the parts that stay still: title, tabs, save summary ----
void draw_top(float x) {
    fill(kSide, 0, kW - kSide, kPad + kTopH - 8, C_BG);
    text(kPageNames[P_GARAGE], x, kPad - 6, kCW, 34, F_H1, C_TEXT);
    text(L"Your cars, read from your save: details, condition and a side-by-side compare. Car Dealers sells any car in the game.", x, kPad + 30, kCW, 22, F_BODY, C_MUTED);
    g4::tabs(x, kPad + 62, {L"My garage", L"Compare cars", L"Car Dealers", L"GT Mode prizes"}, g_tab, [](int t) { set_tab(t); });
    const float y = kPad + 114;
    wstring dir = save_dir();
    dir = dir.substr(dir.find_last_of(L'\\') + 1);
    const wstring name = saves::from_utf8(g_save.first_name() + " " + g_save.last_name());
    const wstring sum = dir + L"   ·   " + name + L"   ·   Cr. " + saves::with_commas(g_save.cash()) + L"   ·   " + std::to_wstring(g_save.cars().size()) + L" cars";
    text(sum, x, y, kCW * 0.55f, 28, F_SMALL, C_MUTED);
    const bool running = saves::game_is_running();
    const float bw1 = 136, bw2 = 132, bx = x + kCW - bw1 - bw2 - 8;
    wstring msg = running ? L"Close the game before changing anything here." : g_msg;
    bool pic_note = false;
    if (msg.empty()) msg = carpics::note(), pic_note = true;  // garage4 fix-pics: making the car pictures, or why not
    if (!msg.empty()) text(msg, x + kCW * 0.55f, y, bx - x - kCW * 0.55f - 10, 28, F_SMALL, pic_note ? (carpics::g_state == 3 ? C_AMBER : C_MUTED) : running || g_msg_bad ? C_AMBER : C_GREEN, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    g4::tbutton(L"Credits and name", bx, y, bw1, 28, [] { open_names(); });
    g4::tbutton(L"Undo last change", bx + bw1 + 8, y, bw2, 28, [] { undo(); });
}

// ---- My garage ----
void draw_list(float x, float top, float w, float bottom) {
    const std::vector<Car> list = shown_cars(g_show_other ? g_other : g_save);
    if (g_sel < 0 || !find_car(g_sel)) {
        const std::vector<Car> mine = shown_cars(g_save);
        g_sel = mine.empty() ? -1 : mine[0].slot;
    }
    rrect(x, top, w, bottom - top, 14, C_CARD);
    float y = top + 14;
    if (g_show_other) {
        text(L"Cars in that save", x + 16, y, w - 120, 26, F_BODY_B, C_TEXT);
        g4::tbutton(L"Back", x + w - 16 - 80, y, 80, 28, [] {
            g_show_other = false;
            g_list_scroll = 0;
            update_edits_visible();
            InvalidateRect(g_main, nullptr, FALSE);
        });
        y += 30;
        text(g_other_name, x + 16, y, w - 32, 20, F_SMALL, C_MUTED);
        y += 28;
    } else {
        text(std::to_wstring(g_save.cars().size()) + L" cars", x + 16, y, 120, 28, F_VALUE, C_TEXT);
        g4::tbutton(L"Add from a save", x + w - 16 - 130, y, 130, 28, [] { pick_other_save(); });
        y += 38;
        g4::seg(x + 16, y, w - 32, 30, {L"Newest", L"Name", L"Power", L"Distance"}, g_sort, [](int i) {
            g_sort = i;
            g_list_scroll = 0;
        });
        y += 40;
        edit_box(E_SEARCH, x + 16, y, w - 32);
        y += 40;
    }
    const float lt = y, lh = bottom - 10 - lt, rh = 58;
    g4::scroll_region(x + 6, lt, w - 8, lh, &g_list_scroll, g_list_h);
    g4::Clip clip(x + 6, lt, w - 14, lh);
    float ry = lt - g_list_scroll;
    if (list.empty()) text(g_filter.empty() ? L"No cars here." : L"No cars match that search.", x + 16, ry, w - 32, 40, F_BODY, C_MUTED);
    for (const Car& c : list) {
        if (ry + rh > lt && ry < lt + lh) {
            const int slot = c.slot;
            const bool cur = !g_show_other && slot == g_sel, ho = hot(x + 10, ry, w - 26, rh - 6);
            if (cur || ho) rrect(x + 10, ry, w - 26, rh - 6, 9, cur ? g4::C_TEAL_BG : rgb(27, 32, 40));
            if (cur) rrect_line(x + 10.5f, ry + 0.5f, w - 27, rh - 7, 9, g4::C_TEAL, 1.5f);
            const float tw = w - 26 - (g_show_other ? 90 : 20);
            text(car_title(c), x + 22, ry + 6, tw, 22, F_BODY_B, C_TEXT);
            text(row_line(c), x + 22, ry + 28, tw, 18, F_SMALL, C_MUTED);
            if (g_show_other) {
                g4::tbutton(L"Add", x + w - 16 - 74, ry + 12, 64, 28, [slot] {
                    change(L"add a car", [slot](Save& s, wstring* err) { return s.add_car_from(g_other, slot, err); }, L"Car added.");
                }, true);
            } else {
                hit(x + 10, ry, w - 26, rh - 6, [slot] { select_car(slot); });
            }
        }
        ry += rh;
    }
    g_list_h = ry + g_list_scroll - lt + 6;
}
void draw_detail(float x, float top, float w, float bottom) {
    rrect(x, top, w, bottom - top, 14, C_CARD);
    const Car* c = find_car(g_sel);
    if (!c) {
        text(L"No car chosen.", x + 24, top + 24, w - 48, 30, F_BODY, C_MUTED);
        return;
    }
    const CarSpec* s = car_spec(c->code);
    g4::scroll_region(x, top + 4, w, bottom - top - 8, &g_detail_scroll, g_detail_h);
    g4::Clip clip(x, top + 4, w - 8, bottom - top - 8);
    const float pad = 22, iw = w - pad * 2;
    float y = top + pad - g_detail_scroll;
    // the picture on the left, the name and the car's buttons on the right
    const float picw = iw * 0.52f, ph = picw * 0.62f, nx = x + pad + picw + 20, nw = iw - picw - 20;
    draw_car_picture(car_picture(*c), c->code, x + pad, y, picw, ph);
    float ny = y + 6;
    g4::caps_label(maker_of(c->code), nx, ny, nw);
    ny += 22;
    const float th = std::min(text_height(car_title(*c), nw, F_H1), 70.f);
    text(car_title(*c), nx, ny, nw, th + 2, F_H1, C_TEXT, DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS);
    ny += th + 8;
    wstring sub;
    if (s) sub = (s->year ? std::to_wstring(s->year) + L"  ·  " : L"") + s->drive + L"  ·  " + s->layout + L" " + cc_text(s->cc);
    text(sub, nx, ny, nw, 20, F_BODY, C_MUTED);
    ny += 26;
    text(km_text((double)c->odometer) + L" driven  ·  car no. " + std::to_wstring(c->code), nx, ny, nw, 20, F_BODY, C_MUTED);
    ny += 26;
    if (c->current) text(L"The car you drive", nx, ny, nw, 20, F_SMALL, g4::C_TEAL), ny += 24;
    ny += 8;
    {  // the car's actions
        const int slot = c->slot;
        const unsigned from = c->id;
        const wstring title = car_title(*c);
        const float bw = std::min(110.f, (nw - 16) / 3);
        g4::tbutton(L"Compare", nx, ny, bw, 30, [slot] {
            g_cmp[0] = slot;
            g_cmp_filled = true;
            set_tab(1);
        });
        g4::tbutton(L"Copy", nx + bw + 8, ny, bw, 30, [slot, from] {
            int made = -1;
            change(L"copy a car", [slot, &made](Save& s, wstring* err) { return s.duplicate_car(slot, err, &made); }, L"Car copied. It's the newest car in the game's Car List.");
            if (made >= 0) copy_pictures(from, (unsigned)made);
        });
        g4::tbutton(L"Remove", nx + (bw + 8) * 2, ny, bw, 30, [slot, title] {
            if (saves::blocked_by_game()) return;
            ask(L"Remove this car?", title + L"\n\nIt leaves the garage, as if sold, but you get no credits for it. Undo last change brings it back.", L"Remove", L"Cancel", [slot] {
                change(L"remove a car", [slot](Save& s, wstring* err) { return s.remove_car(slot, err); }, L"Car removed.");
            });
        });
        ny += 40;
    }
    y = std::max(y + ph, ny) + 26;
    // two columns: Performance and Condition
    const float gap = 24, cw = (iw - gap) / 2, lx = x + pad, rx = lx + cw + gap;
    float ly = y, ry = y;
    g4::caps_label(L"Performance", lx, ly, cw, C_MUTED);
    ly += 26;
    if (s) {
        const int bhp = bhp_of(*c), kg = weight_now(*c, s);
        wchar_t pw[48];
        swprintf(pw, 48, L"%.2f kg/%ls", bhp ? kg / power_num(bhp) : 0.0, power_word());
        const std::pair<wstring, wstring> rows[] = {
            {L"Power", power_text(bhp)},
            {L"Torque", torque_text(s->torque)},
            {L"Weight", saves::with_commas(kg) + L" kg"},
            {L"Power to weight", bhp ? wstring(pw) : L"-"},
            {L"Weight balance (F : R)", balance_text(s->code)},
            {L"PP", std::to_wstring(pp_of(*c))},
            {L"Drivetrain", s->drive},
            {L"Aspiration", s->aspiration},
            {L"Engine", wstring(s->layout) + L", " + cc_text(s->cc)},
            {L"Red line", saves::with_commas(s->redline * 100) + L" rpm"},
            {L"Engine tune", stage_text(kNaTune, std::size(kNaTune), c->natune_part, L"Stage")},
            {L"Turbo kit", stage_text(kTurbo, std::size(kTurbo), c->turbo_part, L"Level")},
        };
        for (auto& r : rows) {
            g4::spec_row(lx, ly, cw, r.first, r.second);
            ly += 28;
        }
    }
    g4::caps_label(L"Condition", rx, ry, cw, C_MUTED);
    ry += 26;
    struct Cond {
        const wchar_t* label;
        wstring value;
        float frac;
    } conds[] = {
        {L"Oil used for", km_text(std::max(0.f, c->oil_m)), std::max(0.f, c->oil_m) / kOilRef},
        {L"Dirt", std::to_wstring(c->dirt * 100 / 255) + L"%", c->dirt / 255.f},
        {L"Engine used for", km_text(c->engine_m), c->engine_m / kEngineRef},
        {L"Body used for", km_text(c->body_m), c->body_m / kBodyRef},
    };
    for (auto& k : conds) {
        text(k.label, rx, ry, cw * 0.55f, 22, F_SMALL, C_MUTED);
        text(k.value, rx + cw * 0.45f, ry, cw * 0.55f, 22, F_BODY, C_TEXT, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        g4::bar(rx, ry + 25, cw, k.frac);
        ry += 42;
    }
    ry += 4;
    struct Job {
        const wchar_t* label;
        int what;
        const wchar_t* done;
    };
    static const Job jobs[] = {{L"Oil change", Save::SERVICE_OIL, L"Oil changed."}, {L"Wash car", Save::SERVICE_WASH, L"Car washed."},
                               {L"Engine overhaul", Save::SERVICE_ENGINE, L"Engine overhauled."}, {L"Restore body", Save::SERVICE_BODY, L"Body restored."}};
    const int slot = c->slot;
    for (int i = 0; i < 4; i++) {
        const Job* jp = &jobs[i];
        const float bw = (cw - 8) / 2;
        g4::tbutton(jp->label, rx + (i % 2) * (bw + 8), ry + (i / 2) * 38, bw, 32, [slot, jp] {
            change(jp->label, [slot, jp](Save& s, wstring* err) { return s.service_car(slot, jp->what, err); }, jp->done);
        });
    }
    ry += 76;
    g4::tbutton(L"All of it", rx, ry, cw, 32, [slot] {
        change(L"All of it", [slot](Save& s, wstring* err) { return s.service_car(slot, Save::SERVICE_WASH | Save::SERVICE_OIL | Save::SERVICE_ENGINE | Save::SERVICE_BODY, err); }, L"Car serviced.");
    }, true);
    ry += 42;
    const wstring note = L"Free, straight into your save. Bars are full at 5,000 km of oil, 100,000 km of engine and 50,000 km of body: the game's own service points aren't known, its Pit Service page has the last word.";
    const float nh = text_height(note, cw, F_SMALL);
    text(note, rx, ry, cw, nh + 2, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    ry += nh + 8;
    g_detail_h = std::max(ly, ry) + pad + g_detail_scroll - top;
}
void draw_my_garage(float x, float top) {
    const float bottom = kH - kPad + 8, lw = std::clamp(kCW * 0.40f, 300.f, 440.f), rx = x + lw + 16, rw = kCW - lw - 16;
    // three tiles: how many cars need what
    int oil = 0, dirty = 0, body = 0;
    for (auto& c : g_save.cars()) {
        oil += c.oil_m >= kOilRef;
        dirty += c.dirt >= 64;
        body += c.body_m >= kBodyRef;
    }
    const wstring of = L"of " + std::to_wstring(g_save.cars().size()) + L" cars";
    const std::pair<const wchar_t*, int> tiles[] = {{L"need an oil change", oil}, {L"need a wash", dirty}, {L"need body work", body}};
    const float tw = (lw - 16) / 3;
    for (int i = 0; i < 3; i++) {
        const float tx = x + i * (tw + 8);
        rrect(tx, top, tw, 74, 12, C_CARD);
        text(std::to_wstring(tiles[i].second), tx + 14, top + 8, tw - 24, 34, F_H1, tiles[i].second ? C_AMBER : C_TEXT);
        text(tiles[i].first, tx + 14, top + 44, tw - 24, 20, F_SMALL, C_MUTED);
    }
    (void)of;
    draw_list(x, top + 84, lw, bottom);
    draw_detail(rx, top, rw, bottom);
}

// ---- Compare cars ----
// What a stat is as a number, and whether more is better (+1) or less (-1). 0: not ranked.
int stat_rank(const wstring& key, const Car& c, const CarSpec& s, double* v) {
    if (key == L"pp") return *v = pp_of(c), 1;
    if (key == L"pp0") return *v = s.pp, 1;
    if (key == L"power") return *v = bhp_of(c), 1;
    if (key == L"power0") return *v = s.bhp, 1;
    if (key == L"torque") return *v = s.torque, 1;
    if (key == L"weight") return *v = weight_now(c, &s), -1;
    if (key == L"weight0") return *v = s.weight, -1;
    if (key == L"redline") return *v = s.redline, 1;
    if (key == L"oil") return *v = c.oil_m, -1;
    if (key == L"enginewear") return *v = c.engine_m, -1;
    if (key == L"body") return *v = c.body_m, -1;
    if (key == L"dirt") return *v = c.dirt, -1;
    if (key == L"grime") return *v = c.grime, -1;
    return 0;
}
wstring stat_value(const Stat& st, const Car& c, const CarSpec& s) {
    const wstring k = st.key;
    if (k == L"power") return power_text(bhp_of(c));
    if (k == L"power0") return power_text(s.bhp);
    if (k == L"torque") return torque_text(s.torque);
    return st.value(c, s);
}
void open_stats_picker(float x, float y) {
    g_names_open = false;
    g4::open_popover([x, y] {
        const auto& stats = all_stats();
        const int cols = 4, rows = (int)(stats.size() + cols - 1) / cols;
        const float pw = std::min(kCW, 860.f), colw = (pw - 32) / cols, ph = rows * 32.f + 100;
        const float px0 = std::min(x, kX + kCW - pw), py = std::min(y, kH - ph - 12);
        g4::pop_card(px0, py, pw, ph);
        text(L"Stats to show", px0 + 20, py + 14, 300, 26, F_VALUE, C_TEXT);
        for (size_t i = 0; i < stats.size(); i++) {
            const float sx = px0 + 16 + (i / rows) * colw, sy = py + 50 + (i % rows) * 32.f;
            const bool on = stat_on(stats[i]);
            g4::tick_box(sx + 4, sy + 5, on);
            text(stats[i].short_label ? stats[i].short_label : stats[i].label, sx + 32, sy, colw - 40, 30, F_BODY, on ? C_TEXT : C_MUTED);
            const Stat* st = &stats[i];
            hit(sx, sy, colw - 8, 30, [st] {
                toggle_stat(*st);
                InvalidateRect(g_main, nullptr, FALSE);
            });
        }
        const float by = py + ph - 44;
        g4::tbutton(L"Show all", px0 + 20, by, 100, 30, [] {
            wstring out;
            for (const Stat& e : all_stats()) out += (out.empty() ? L"" : L",") + wstring(e.key);
            g_cfg[L"garage_compare_stats"] = out;
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
        g4::tbutton(L"Defaults", px0 + 128, by, 100, 30, [] {
            g_cfg[L"garage_compare_stats"] = L"";
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
        g4::tbutton(L"Done", px0 + pw - 20 - 90, by, 90, 30, [] { g4::close_popover(); }, true);
    });
}
void draw_compare(float x, float top) {
    if (!g_cmp_filled) {  // the first time: the chosen car and the next ones in the list
        g_cmp_filled = true;
        int n = 0;
        if (g_sel >= 0) g_cmp[n++] = g_sel;
        for (const Car& c : shown_cars(g_save))
            if (n < 4 && c.slot != g_sel) g_cmp[n++] = c.slot;
    }
    for (int& s : g_cmp)
        if (s >= 0 && !find_car(s)) s = -1;
    const float bottom = kH - kPad + 8, h = bottom - top;
    float& scroll = g_tab_scroll[1];
    g4::scroll_region(x, top, kCW + 10, h, &scroll, g_tab_h[1]);
    g4::Clip clip(x - 2, top, kCW + 4, h);
    float y = top - scroll;
    // units
    const float uw = 170, gap = 12, cx0 = x + uw + 16, cw = (kCW - uw - 16 - gap * 3) / 4, ch = 34 + cw * 0.56f + 120;
    rrect(x, y, uw, ch, 14, C_CARD);
    g4::caps_label(L"Units", x + 14, y + 12, uw - 28, C_MUTED);
    text(L"Power", x + 14, y + 38, uw - 28, 18, F_SMALL, C_MUTED);
    g4::seg(x + 12, y + 58, uw - 24, 30, {L"PS", L"hp", L"kW"}, power_unit(), [](int i) {
        g_cfg[L"garage_power_unit"] = i == 0 ? L"ps" : i == 1 ? L"hp" : L"kw";
        save_now();
    });
    text(L"Torque", x + 14, y + 100, uw - 28, 18, F_SMALL, C_MUTED);
    g4::seg(x + 12, y + 120, uw - 24, 30, {L"Nm", L"kgfm", L"lb-ft"}, torque_unit(), [](int i) {
        g_cfg[L"garage_torque_unit"] = i == 0 ? L"nm" : i == 1 ? L"kgfm" : L"lbft";
        save_now();
    });
    text(L"Only in the launcher: the game keeps its own units.", x + 14, y + 160, uw - 28, 60, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    // the four cars
    const Car* cars[4];
    for (int k = 0; k < 4; k++) {
        cars[k] = g_cmp[k] >= 0 ? find_car(g_cmp[k]) : nullptr;
        const float kx = cx0 + k * (cw + gap);
        rrect(kx, y, cw, ch, 14, C_CARD);
        text(wstring(L"CAR ") + (wchar_t)(L'A' + k), kx + 14, y + 10, cw - 28, 18, F_SECTION, C_MUTED);
        const float pw = cw - 24, ph = cw * 0.56f;
        const Car* c = cars[k];
        if (c) draw_car_picture(car_picture(*c), c->code, kx + 12, y + 34, pw, ph);
        else rrect(kx + 12, y + 34, pw, ph, 10, g4::C_PIC_BG);
        float ty = y + 34 + ph + 12;
        g4::caps_label(c ? maker_of(c->code) : L"", kx + 14, ty, cw - 28);
        ty += 24;
        const float px0 = kx + 12, py0 = ty;
        g4::picker(px0, py0, cw - 24, 34, c ? car_title(*c) : L"Pick a car", [k, px0, py0, cw] { open_car_picker(px0, py0 + 38, cw - 24, [k](int slot) { g_cmp[k] = slot; }); });
        if (c) {
            const int slot = c->slot;
            g4::link(L"View in garage", kx + 14, ty + 46, cw - 28, [slot] {
                select_car(slot);
                set_tab(0);
            }, DT_CENTER);
        }
    }    y += ch + 18;
    // which stats, then the table
    int on = 0, all = 0;
    for (const Stat& st : all_stats()) on += stat_on(st), all++;
    const float sbx = x, sby = y;
    g4::picker(sbx, sby, 240, 32, L"Stats to show (" + std::to_wstring(on) + L" of " + std::to_wstring(all) + L")", [sbx, sby] { open_stats_picker(sbx, sby + 38); });
    y += 46;
    g4::caps_label(L"Specifications", x, y, 300, C_MUTED);
    y += 26;
    int row = 0;
    for (const Stat& st : all_stats()) {
        if (!stat_on(st)) continue;
        const float rh = 34;
        rrect(x, y, kCW, rh - 2, 7, row++ & 1 ? C_BG : C_CARD);
        text(st.label, x + 14, y, uw - 20, rh - 2, F_SMALL, C_MUTED);
        // the best value in the row, when there are two or more to rank
        double best = 0;
        int dir = 0, count = 0;
        bool differ = false;
        for (int k = 0; k < 4; k++) {
            const CarSpec* s = cars[k] ? car_spec(cars[k]->code) : nullptr;
            double v;
            if (!s || !(dir = stat_rank(st.key, *cars[k], *s, &v))) continue;
            if (count && v != best) differ = true;
            if (!count || (dir > 0 ? v > best : v < best)) best = v;
            count++;
        }
        for (int k = 0; k < 4; k++) {
            const float kx = cx0 + k * (cw + gap);
            const CarSpec* s = cars[k] ? car_spec(cars[k]->code) : nullptr;
            if (!s) {
                if (cars[k]) text(L"-", kx + 14, y, cw - 28, rh - 2, F_BODY, C_DIM);
                continue;
            }
            double v;
            const bool top_value = count > 1 && differ && stat_rank(st.key, *cars[k], *s, &v) && v == best;
            if (top_value) rrect(kx, y + 2, cw, rh - 6, 6, g4::C_TEAL_BG), rrect_line(kx, y + 2, cw, rh - 6, 6, g4::C_TEAL, 1);
            text(stat_value(st, *cars[k], *s), kx + 14, y, cw - 28, rh - 2, top_value ? F_BODY_B : F_BODY, top_value ? g4::C_TEAL_HI : C_TEXT);
        }
        y += rh;
    }
    if (!row) text(L"No stats chosen.", x + 14, y, kCW, 30, F_BODY, C_MUTED), y += 30;
    g_tab_h[1] = y + 16 + scroll - top;
}

}  // namespace garage_page

#include "garage4_dealers.inc"  // Car Dealers and GT Mode prizes tabs

void draw_garage(float x, float) {
    using namespace garage_page;
    if (!g_loaded) reload();
    g_page_h[P_GARAGE] = 0;  // (each part scrolls on its own)
    if (!g_ok) {
        text(kPageNames[P_GARAGE], x, kPad, kCW, 34, F_H1, C_TEXT);
        const float h = text_height(g_load_err, kCW - 32, F_BODY) + 28;
        rrect(x, kPad + 50, kCW, h, 10, C_CARD);
        text(g_load_err, x + 16, kPad + 64, kCW - 32, h - 28, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
        apply_edits();
        return;
    }
    const float top = kPad + kTopH;
    switch (g_tab) {
    case 0: draw_my_garage(x, top); break;
    case 1: draw_compare(x, top); break;
    case 2: draw_dealers(x, top); break;
    default: draw_prizes(x, top); break;
    }
    draw_top(x);
    apply_edits();
}
void place_garage_edits() {
    using namespace garage_page;
    for (int i = 0; i < E_COUNT; i++) g_edit_rc[i] = {};  // (placed again by the next paint, at the new scale)
    InvalidateRect(g_main, nullptr, FALSE);
}
void garage_edits_visible(bool page_shown) {
    using namespace garage_page;
    g_page_shown = page_shown;
    apply_edits();
}
void garage_edit_changed(HWND h) {
    using namespace garage_page;
    if (h != g_edit[E_SEARCH]) return;
    g_filter = edit_text(E_SEARCH);
    g_list_scroll = 0;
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
}
