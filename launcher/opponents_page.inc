// The Opponents page: its options, then a tick box for every driver in opponents.txt (next to GT6.exe), so single
// drivers can be switched off without editing the file. An unticked driver's line is written back as "#off <line>";
// GT6.exe (runtime/core/opponents.cpp, roster()) drops everything after a '#', so that line is skipped. Ticking takes
// the "#off " away again. Every other line (the header comments, blank lines, other comments) is kept as it is and
// isn't shown; the file's order and line endings stay the same. The list is shown ranked best to worst (rating()),
// without reordering the file.

namespace oppp {

const int kFewDrivers = 20;  // a grid bigger than the roster repeats names in a race

struct Line {
    std::string raw;   // the line as in the file, without its line ending
    std::string eol;   // "\n", "\r\n" or "" (the last line)
    bool driver = false, off = false, rival = false;
    wstring name, country;
    int skill[4] = {};  // braking, cornering, accelerating, starting; 0 = empty (the event's own value)
    std::vector<std::string> part;  // the comma-separated fields, trimmed (rebuild() writes them back)
    std::string comment;            // a "# ..." note after the fields, kept when the line is rebuilt
};
std::vector<Line> g_lines;
wstring g_loaded_path;
FILETIME g_loaded_time{};
wstring g_error;  // why the list can't be shown or saved
size_t g_sel = SIZE_MAX;  // the driver line being edited (the editor in the card header)

wstring path() { return folder_of(g_cfg[L"gt6_exe"]) + L"\\opponents.txt"; }

std::string strip(const std::string& s) {
    size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
wstring from_utf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    if (n) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
// The same reading as roster() in opponents.cpp: the text before any '#', split at commas, a name in the first part.
void parse(Line& l) {
    l.off = !l.raw.compare(0, 5, "#off ");
    std::string s = l.off ? l.raw.substr(5) : l.raw;
    l.comment.clear();
    if (size_t h = s.find('#'); h != std::string::npos) l.comment = s.substr(h), s = s.substr(0, h);
    std::vector<std::string>& part = l.part;
    part.clear();
    size_t a = 0;
    for (size_t b; (b = s.find(',', a)) != std::string::npos; a = b + 1) part.push_back(strip(s.substr(a, b - a)));
    part.push_back(strip(s.substr(a)));
    l.driver = !part[0].empty();
    if (!l.driver) {
        l.off = false;  // a "#off" comment with no driver in it is left alone
        return;
    }
    l.name = from_utf8(part[0]);
    l.country = part.size() > 1 ? from_utf8(part[1]) : wstring();
    l.rival = part.size() > 6 && !part[6].empty();
    const int top[] = {200, 200, 100, 100};  // roster()'s clamps
    for (int k = 0; k < 4; k++)
        l.skill[k] = part.size() > 2 + (size_t)k && !part[2 + k].empty() ? std::clamp(atoi(part[2 + k].c_str()), 10, top[k]) : 0;
}

// Rivals grow: opponents_rivals.txt (written by GT6.exe next to opponents.txt) counts their races, each adding
// kRivalStep to braking, up to kRivalMax (runtime/core/opponents.cpp, rival_bonus()).
const int kRivalStep = 2, kRivalMax = 40;
std::map<wstring, int> g_rival_races;
void load_rivals() {
    g_rival_races.clear();
    FILE* f = _wfopen((folder_of(g_cfg[L"gt6_exe"]) + L"\\opponents_rivals.txt").c_str(), L"rb");
    if (!f) return;
    char buf[512];
    while (fgets(buf, sizeof(buf), f)) {
        std::string s = buf;
        if (size_t h = s.find('#'); h != std::string::npos) s = s.substr(0, h);
        const size_t c = s.find(',');
        if (c == std::string::npos) continue;
        const std::string name = strip(s.substr(0, c));
        if (!name.empty()) g_rival_races[from_utf8(name)] = atoi(s.c_str() + c + 1);
    }
    fclose(f);
}
// How good a driver is, out of 100: the values a race really uses (an empty value is the game's own 100, GT6.exe caps
// braking at 150 and cornering at 100, a rival's growth is added to braking), summed against the best possible
// 150 + 100 + 100 + 100. The game's own AI (100 in all four) rates 89.
int rating(const Line& l) {
    const int cap[] = {150, 100, 100, 100};
    int sum = 0;
    for (int k = 0; k < 4; k++) {
        int v = l.skill[k] ? l.skill[k] : 100;
        if (k == 0 && l.rival) {
            auto it = g_rival_races.find(l.name);
            if (it != g_rival_races.end()) v += std::min(kRivalMax, it->second * kRivalStep);
        }
        sum += std::min(v, cap[k]);
    }
    return (sum * 100 + 225) / 450;
}
int capped(const Line& l, int k) { return std::min(l.skill[k] ? l.skill[k] : 100, k == 0 ? 150 : 100); }

bool file_time(const wstring& p, FILETIME& t) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a)) return false;
    t = a.ftLastWriteTime;
    return true;
}
// Reads the file again when it's another file or it changed (edited by hand, or GT6.exe's folder changed).
void load() {
    const wstring p = path();
    FILETIME t{};
    const bool have = file_time(p, t);
    if (p == g_loaded_path && have && CompareFileTime(&t, &g_loaded_time) == 0) return;
    g_loaded_path = p;
    g_loaded_time = t;
    g_sel = SIZE_MAX;  // read again: the picked line may be another one now
    g_lines.clear();
    g_error.clear();
    FILE* f = have ? _wfopen(p.c_str(), L"rb") : nullptr;
    if (!f) {
        g_error = L"There's no opponents.txt next to GT6.exe (" + folder_of(g_cfg[L"gt6_exe"]) + L").";
        return;
    }
    std::string all;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) all.append(buf, n);
    fclose(f);
    for (size_t a = 0; a < all.size();) {
        size_t b = all.find('\n', a);
        Line l;
        if (b == std::string::npos) l.raw = all.substr(a), a = all.size();
        else l.raw = all.substr(a, b - a), l.eol = "\n", a = b + 1;
        if (!l.raw.empty() && l.raw.back() == '\r') l.raw.pop_back(), l.eol = "\r" + l.eol;
        parse(l);
        g_lines.push_back(std::move(l));
    }
    load_rivals();
}
bool save() {
    std::string all;
    for (auto& l : g_lines) all += l.raw + l.eol;
    const wstring p = path(), tmp = p + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    bool ok = f && fwrite(all.data(), 1, all.size(), f) == all.size();
    if (f) ok = fclose(f) == 0 && ok;
    ok = ok && MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        g_error = L"Couldn't save opponents.txt (is it read-only, or open in another program?).";
        g_loaded_path.clear();  // read it again: what's shown is what the file has
    } else {
        g_error.clear();
        file_time(p, g_loaded_time);
    }
    InvalidateRect(g_main, nullptr, FALSE);
    return ok;
}
void set_on(Line& l, bool on) {
    if (!l.driver || l.off != on) return;
    if (on) l.raw = l.raw.substr(5);
    else l.raw = "#off " + l.raw;
    l.off = !on;
}
void flip(size_t i) {
    if (i >= g_lines.size()) return;
    set_on(g_lines[i], g_lines[i].off);
    save();
}
void all(bool on) {
    for (auto& l : g_lines) set_on(l, on);
    save();
}

// ---- editing one driver: name, country, rival ----
// Clicking a name picks that driver; the editor in the card's header then changes their line in place (the other
// lines stay byte for byte). Changes are saved as they're typed.
std::string utf8_of(const wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    if (n) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, nullptr, nullptr);
    return s;
}
// Writes a driver's fields back into its line: ", " between them, empty fields at the end dropped, "#off " and any
// "# note" kept.
void rebuild(Line& l) {
    while (l.part.size() > 2 && l.part.back().empty()) l.part.pop_back();
    std::string s;
    for (size_t k = 0; k < l.part.size(); k++) s += (k ? ", " : "") + l.part[k];
    l.raw = (l.off ? "#off " : "") + s + (l.comment.empty() ? "" : "  " + l.comment);
    parse(l);
}
// A rival's record in opponents_rivals.txt goes by name, so a renamed rival keeps it.
void rename_rival(const std::string& from, const std::string& to) {
    const wstring p = folder_of(g_cfg[L"gt6_exe"]) + L"\\opponents_rivals.txt", tmp = p + L".tmp";
    FILE* f = _wfopen(p.c_str(), L"rb");
    if (!f) return;
    std::string all, out;
    char buf[4096];
    for (size_t n; (n = fread(buf, 1, sizeof(buf), f)) > 0;) all.append(buf, n);
    fclose(f);
    bool changed = false;
    for (size_t a = 0; a < all.size();) {
        size_t b = all.find('\n', a);
        b = b == std::string::npos ? all.size() : b + 1;
        std::string line = all.substr(a, b - a);
        a = b;
        const size_t c = line.find(',');
        if (line[0] != '#' && c != std::string::npos && strip(line.substr(0, c)) == from) line = to + line.substr(c), changed = true;
        out += line;
    }
    if (!changed) return;
    if ((f = _wfopen(tmp.c_str(), L"wb"))) {
        bool ok = fwrite(out.data(), 1, out.size(), f) == out.size();
        ok = fclose(f) == 0 && ok;
        if (!ok || !MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING)) DeleteFileW(tmp.c_str());
    }
    load_rivals();
}

const wchar_t* country_name(const wstring& code) {
    static const std::pair<const wchar_t*, const wchar_t*> k[] = {
        {L"AR", L"Argentina"}, {L"AT", L"Austria"}, {L"AU", L"Australia"}, {L"BE", L"Belgium"}, {L"BR", L"Brazil"},
        {L"CA", L"Canada"}, {L"CH", L"Switzerland"}, {L"CL", L"Chile"}, {L"CN", L"China"}, {L"CO", L"Colombia"},
        {L"CZ", L"Czechia"}, {L"DE", L"Germany"}, {L"DK", L"Denmark"}, {L"EE", L"Estonia"}, {L"ES", L"Spain"},
        {L"FI", L"Finland"}, {L"FR", L"France"}, {L"GB", L"Great Britain"}, {L"GR", L"Greece"}, {L"HK", L"Hong Kong"},
        {L"HR", L"Croatia"}, {L"HU", L"Hungary"}, {L"ID", L"Indonesia"}, {L"IE", L"Ireland"}, {L"IL", L"Israel"},
        {L"IN", L"India"}, {L"IT", L"Italy"}, {L"JP", L"Japan"}, {L"KR", L"South Korea"}, {L"LU", L"Luxembourg"},
        {L"MC", L"Monaco"}, {L"MX", L"Mexico"}, {L"MY", L"Malaysia"}, {L"NL", L"Netherlands"}, {L"NO", L"Norway"},
        {L"NZ", L"New Zealand"}, {L"PH", L"Philippines"}, {L"PL", L"Poland"}, {L"PT", L"Portugal"}, {L"RO", L"Romania"},
        {L"RU", L"Russia"}, {L"SE", L"Sweden"}, {L"SG", L"Singapore"}, {L"SI", L"Slovenia"}, {L"SK", L"Slovakia"},
        {L"SM", L"San Marino"}, {L"TH", L"Thailand"}, {L"TR", L"Turkey"}, {L"TW", L"Taiwan"}, {L"UA", L"Ukraine"},
        {L"US", L"USA"}, {L"UY", L"Uruguay"}, {L"VE", L"Venezuela"}, {L"ZA", L"South Africa"}};
    for (auto& e : k)
        if (code == e.first) return e.second;
    return code.empty() ? L"" : L"(unknown code)";
}

const size_t kNone = SIZE_MAX;

HWND g_name_edit, g_country_edit;
HFONT g_edit_font_set;
bool g_filling;  // SetWindowText's own EN_CHANGE, not typing
bool picked() { return g_sel < g_lines.size() && g_lines[g_sel].driver; }
void fill_edits() {
    if (!g_name_edit || !picked()) return;
    g_filling = true;
    SetWindowTextW(g_name_edit, g_lines[g_sel].name.c_str());
    SetWindowTextW(g_country_edit, g_lines[g_sel].country.c_str());
    g_filling = false;
}
void pick(size_t i) {
    g_sel = g_sel == i ? kNone : i;  // a second click on the same driver closes the editor
    fill_edits();
    InvalidateRect(g_main, nullptr, FALSE);
}
wstring edit_text(HWND h) {
    int n = GetWindowTextLengthW(h);
    wstring s(n, 0);
    GetWindowTextW(h, &s[0], n + 1);
    return s;
}
void edit_changed(HWND h) {
    if (g_filling || !h || (h != g_name_edit && h != g_country_edit) || !picked()) return;
    Line& l = g_lines[g_sel];
    if (h == g_name_edit) {
        wstring w;
        for (wchar_t c : edit_text(h))
            if (c != L',' && c != L'#' && c >= L' ') w += c;
        std::string name = strip(utf8_of(w));
        while (name.size() > 31) {  // roster() keeps 31 bytes; cut whole letters
            name.pop_back();
            while (!name.empty() && (name.back() & 0xC0) == 0x80) name.pop_back();
            if (!name.empty() && (unsigned char)name.back() >= 0xC0) name.pop_back();
        }
        if (name.empty() || name == l.part[0]) return;  // an empty name would drop the driver: keep the last one
        const std::string old = l.part[0];
        l.part[0] = name;
        rebuild(l);
        if (save() && l.rival) rename_rival(old, name);
    } else {
        std::string code;
        for (wchar_t c : edit_text(h))
            if (iswalpha(c) && c < 128) code += (char)towupper(c);
        if (l.part.size() < 2) l.part.resize(2);
        if (code == l.part[1]) return;
        l.part[1] = code;
        rebuild(l);
        save();
    }
}
void set_rival(bool on) {
    if (!picked()) return;
    Line& l = g_lines[g_sel];
    if (l.part.size() < 7) l.part.resize(7);
    l.part[6] = on ? "rival" : "";
    rebuild(l);
    save();
}
// Shown only while a driver is picked, this page is up and its editor row is on screen.
void place(HWND h, float x, float y, float w, bool show) {
    if (show) {
        SetWindowPos(h, nullptr, pxx(x), pxy(y), px(w), px(18), SWP_NOZORDER | SWP_NOACTIVATE);
        if (!IsWindowVisible(h)) ShowWindow(h, SW_SHOWNA);
    } else if (IsWindowVisible(h)) {
        if (GetFocus() == h) SetFocus(g_main);
        ShowWindow(h, SW_HIDE);
    }
}
void edits_visible(bool page_shown) {
    if (g_name_edit && !page_shown) place(g_name_edit, 0, 0, 0, false), place(g_country_edit, 0, 0, 0, false);
}
void make_edits() {
    if (g_name_edit || !g_edit_font) return;
    HINSTANCE inst = GetModuleHandleW(nullptr);
    g_name_edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, g_main, nullptr, inst, nullptr);
    g_country_edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_UPPERCASE, 0, 0, 10, 10, g_main, nullptr, inst, nullptr);
    SendMessageW(g_name_edit, EM_SETLIMITTEXT, 31, 0);
    SendMessageW(g_country_edit, EM_SETLIMITTEXT, 2, 0);
    fill_edits();
}

// The editor row in the card's header, at (x, y), kCW wide and 40 high.
void draw_editor(float x, float y) {
    make_edits();
    if (g_name_edit && g_edit_font_set != g_edit_font) {
        g_edit_font_set = g_edit_font;
        SendMessageW(g_name_edit, WM_SETFONT, (WPARAM)g_edit_font, TRUE);
        SendMessageW(g_country_edit, WM_SETFONT, (WPARAM)g_edit_font, TRUE);
    }
    const bool on = picked();
    const bool visible = on && !g_confirm.open && !g_dd.open && y >= g_view.y && y + 30 <= g_view.y + g_view.h;
    if (!on) {
        text(L"Click a driver's name to rename them, change their country or make them a rival.", x + 16, y, kCW - 32, 30, F_SMALL, C_MUTED);
    } else {
        const Line& l = g_lines[g_sel];
        text(L"Name", x + 16, y, 44, 30, F_SMALL, C_MUTED);
        rrect(x + 60, y, 200, 30, 6, C_CTRL);
        text(L"Country", x + 272, y, 54, 30, F_SMALL, C_MUTED);
        rrect(x + 326, y, 44, 30, 6, C_CTRL);
        text(country_name(l.country), x + 378, y, 118, 30, F_SMALL, C_MUTED);
        hudp::tick(x + 500, y, 104, l.rival, L"★ Rival", false, [] { set_rival(!g_lines[g_sel].rival); }, [] { set_rival(!g_lines[g_sel].rival); });
        button(L"Done", x + kCW - 90, y, 76, 30, [] { pick(g_sel); });
    }
    if (g_name_edit) {
        place(g_name_edit, x + 70, y + 6, 180, visible);
        place(g_country_edit, x + 334, y + 6, 28, visible);
    }
}

// ---- Create opponents.txt: a new roster of 40 made-up drivers ----
// For a game folder with no opponents.txt (the GitHub release doesn't ship one), or to start over. Ranked from a
// rating of about 99 down to about 88 (the game's own AI is 89), three rivals among the best six. Names are an
// initial and a surname from the pool for their country; none twice.
const int kNewDrivers = 40;
struct Rng {
    unsigned long long s;
    int operator()(int n) {  // 0..n-1
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        return n > 0 ? (int)(s % (unsigned long long)n) : 0;
    }
};
std::string make_roster() {
    static const char* const pool[][7] = {
        {"GB", "Ashworth", "Pemberton", "Holloway", "Thackeray", "Whitcombe", "Brightwell"},
        {"US", "Calloway", "Brannigan", "Whitaker", "Delancey", "Stroud", "Harlan"},
        {"JP", "Kurosawa", "Hayashida", "Morikawa", "Tsujimoto", "Okabe", "Shimura"},
        {"DE", "Brandauer", "Kessler", "Lindemann", "Vogtmann", "Ehrhardt", "Falkner"},
        {"FR", "Delorme", "Marchand", "Fontaine", "Lefebvre", "Beaumont", "Rochefort"},
        {"IT", "Bellandi", "Castoldi", "Ferraresi", "Morandini", "Tagliaferri", "Vescovi"},
        {"ES", "Arrieta", "Castellote", "Iturbe", "Montalvo", "Navarrete", "Olabarri"},
        {"NZ", "Ranfurly", "Te Awa", "McCaskill", "Hollis", "Tamihana", "Brodie"},
        {"AU", "Kingsford", "Mulgrave", "Treloar", "Banfield", "Coburn", "Yarrow"},
        {"BR", "Albuquerque", "Braganza", "Carvalhal", "Damasceno", "Figueira", "Taveira"},
        {"NL", "Brouwer", "de Kock", "Hoogland", "Kuipers", "van Dalen", "Verhagen"},
        {"BE", "Claessens", "Dewitte", "Goossens", "Lambrechts", "Peeters", "Vandamme"},
        {"SE", "Bergqvist", "Ekholm", "Lundgren", "Sjoberg", "Strandberg", "Wikstrom"},
        {"FI", "Haapala", "Kettunen", "Laaksonen", "Nurmela", "Saarinen", "Vainikka"},
        {"CA", "Beaulieu", "Dunmore", "Gagnon", "Lachance", "McAllister", "Tremblay"},
        {"MX", "Arredondo", "Cervantes", "Escobedo", "Galindo", "Saldana", "Villasenor"},
        {"AT", "Haberl", "Kofler", "Moser", "Pichler", "Stadler", "Wimmer"},
        {"PT", "Alvarenga", "Barroso", "Cordeiro", "Fragoso", "Magalhaes", "Quintela"},
        {"DK", "Bjerregaard", "Dalsgaard", "Hojgaard", "Kjeldsen", "Mortensen", "Vestergaard"},
        {"AR", "Bustamante", "Echeverria", "Larranaga", "Mendizabal", "Ocampo", "Zabaleta"},
        {"ZA", "Botha", "du Plessis", "Kruger", "Naidoo", "Venter", "van Wyk"},
        {"KR", "Baek", "Hwang", "Jeon", "Kwon", "Seo", "Yoon"}};
    const int nc = sizeof(pool) / sizeof(pool[0]);
    Rng r{GetTickCount64() * 0x9E3779B97F4A7C15ull | 1};
    std::set<std::string> used;
    std::string out =
        "# GT6 driver roster (Opponents page, \"Driver roster\"). One driver a line:\n"
        "#   name, country, braking, cornering, accelerating, starting, rival\n"
        "# Names fit in 31 letters. Country is a 2-letter code; a country the game has no flag for shows no flag. Braking and cornering are 10-200, the others 10-100;\n"
        "# 100 is the game's own skill. GT6.exe caps braking at 150 and cornering at 100 (higher cornering made the AI go off at corners); below 100 is a weaker driver. Leave a value empty to keep what the event sets.\n"
        "# Put rival in the last column for your rivals: one of them is on the grid of every race, shown with a star before the name.\n"
        "# Made by the launcher's Create button: made-up drivers, best first. Edit or replace them freely.\n";
    int rivals[3];
    for (int k = 0; k < 3;) {  // three different seats among the best six
        int s = r(6);
        bool dup = false;
        for (int j = 0; j < k; j++) dup |= rivals[j] == s;
        if (!dup) rivals[k++] = s;
    }
    for (int k = 0; k < kNewDrivers; k++) {
        std::string name, cc;
        do {
            const int c = r(nc);
            cc = pool[c][0];
            name = std::string(1, "ABCDEFGHJKLMNOPRSTW"[r(19)]) + ". " + pool[c][1 + r(6)];
        } while (used.count(name.substr(3)));
        used.insert(name), used.insert(name.substr(3));  // no surname twice either
        const int braking = std::clamp(150 - (k * 11) / 10 + r(5) - 2, 100, 150);
        const int cornering = k < 12 ? 100 : 100 - r((k - 10) / 4 + 2);
        const int worst = 2 + k / 5;  // accelerating and starting drop a little further down the list
        const int accel = 100 - r(worst + 1), start = 100 - r(worst + 1);
        bool rival = false;
        for (int j : rivals) rival |= j == k;
        char line[160];
        snprintf(line, sizeof(line), "%s, %s, %d, %d, %d, %d%s\n", name.c_str(), cc.c_str(), braking, cornering, accel, start,
                 rival ? ", rival" : "");
        out += line;
    }
    return out;
}
// Writes a new roster. An opponents.txt already there becomes opponents.txt.bak, and opponents_rivals.txt (the old
// rivals' growth and records) becomes opponents_rivals.txt.bak, so the new rivals start fresh.
void create() {
    const wstring dir = folder_of(g_cfg[L"gt6_exe"]), p = path(), tmp = p + L".tmp";
    const std::string all = make_roster();
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    bool ok = f && fwrite(all.data(), 1, all.size(), f) == all.size();
    if (f) ok = fclose(f) == 0 && ok;
    if (ok && GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) ok = MoveFileExW(p.c_str(), (p + L".bak").c_str(), MOVEFILE_REPLACE_EXISTING);
    ok = ok && MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) {
        DeleteFileW(tmp.c_str());
        g_loaded_path.clear();
        load();
        g_error = L"Couldn't write opponents.txt in " + dir + L" (is the folder read-only?).";
    } else {
        const wstring rv = dir + L"\\opponents_rivals.txt";
        if (GetFileAttributesW(rv.c_str()) != INVALID_FILE_ATTRIBUTES) MoveFileExW(rv.c_str(), (rv + L".bak").c_str(), MOVEFILE_REPLACE_EXISTING);
        g_loaded_path.clear();  // read the new file
    }
    InvalidateRect(g_main, nullptr, FALSE);
}
bool folder_there() {
    const DWORD a = GetFileAttributesW(folder_of(g_cfg[L"gt6_exe"]).c_str());
    return !g_cfg[L"gt6_exe"].empty() && a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
void ask_create() {
    ask(L"Make a new roster?",
        L"This replaces opponents.txt with 40 new made-up drivers, all on, with 3 new rivals. Your current list is kept as "
        L"opponents.txt.bak, and your rivals' records as opponents_rivals.txt.bak.",
        L"Make new roster", L"Cancel", [] { create(); });
}

// The driver list, under the page's options. Returns the y below it.
float draw_roster(float x, float y) {
    load();
    draw_section(L"Drivers in opponents.txt", x, y);
    y += 26;
    if (g_lines.empty() && !g_error.empty()) {
        edits_visible(false);
        const bool can = folder_there();
        rrect(x, y, kCW, 56, 12, C_CARD);
        text(g_error, x + 16, y, kCW - (can ? 250 : 32), 56, F_BODY, C_AMBER, DT_LEFT | DT_VCENTER | DT_WORDBREAK);
        if (can) button(L"Create opponents.txt", x + kCW - 224, y + 12, 210, 32, [] { create(); }, true);
        return y + 56;
    }
    std::vector<size_t> drivers;
    int on = 0;
    for (size_t i = 0; i < g_lines.size(); i++)
        if (g_lines[i].driver) drivers.push_back(i), on += !g_lines[i].off;
    const int n = (int)drivers.size();
    // best first: the rating, then cornering, then braking (the two that matter most for pace), then file order
    std::vector<int> rate(g_lines.size());
    for (size_t i : drivers) rate[i] = rating(g_lines[i]);
    std::stable_sort(drivers.begin(), drivers.end(), [&](size_t a, size_t b) {
        if (rate[a] != rate[b]) return rate[a] > rate[b];
        if (capped(g_lines[a], 1) != capped(g_lines[b], 1)) return capped(g_lines[a], 1) > capped(g_lines[b], 1);
        return capped(g_lines[a], 0) > capped(g_lines[b], 0);
    });

    // header: the count, the warning, All on / All off
    const float hh = 124;  // count and buttons, the note, the editor row
    const float top = y;
    const int cols = kCW >= 600 ? 2 : 1;
    const float rh = 32, pad = 8, cw = (kCW - pad * 2) / cols;
    const int rows = (n + cols - 1) / cols;
    rrect(x, y, kCW, hh + rows * rh + pad, 12, C_CARD);
    wchar_t count[64];
    swprintf(count, 64, L"%d of %d drivers on", on, n);
    text(count, x + 16, y + 12, kCW - 370, 24, F_VALUE, C_TEXT);
    button(L"New roster", x + kCW - 344, y + 12, 114, 32, [] { ask_create(); });
    button(L"All on", x + kCW - 222, y + 12, 100, 32, [] { all(true); });
    button(L"All off", x + kCW - 114, y + 12, 100, 32, [] { all(false); });
    wstring note;
    COLORREF nc = C_MUTED;
    if (!g_error.empty()) note = g_error, nc = C_AMBER;
    else if (on == 0) note = L"No drivers on: races use the game's own AI drivers, as with the roster off.", nc = C_AMBER;
    else if (on < kFewDrivers) note = L"Fewer than 20 drivers on: in a race with a bigger grid some names show twice.", nc = C_AMBER;
    else if (g_cfg[L"ai_roster"] != L"1") note = L"The driver roster above is off, so races don't use this list until it's on.";
    else if (g_game) note = L"The game reads this list when it starts: changes show the next time it starts.";
    else note = L"Ranked best to worst, with each driver's rating out of 100 on the right. Untick a driver to leave them out of races.";
    text(note, x + 16, y + 42, kCW - 32, 40, F_SMALL, nc, DT_LEFT | DT_WORDBREAK);
    draw_editor(x, y + 84);
    y += hh;

    // the drivers, best first, down the first column then the second
    for (int k = 0; k < n; k++) {
        const size_t i = drivers[k];
        const Line& l = g_lines[i];
        const int c = k / rows, r = k % rows;
        const float rx = x + pad + c * cw, ry = y + r * rh;
        hudp::tick(rx, ry, cw - 4, !l.off, std::to_wstring(k + 1) + L".  " + l.name, i == g_sel, [i] { flip(i); }, [i] { pick(i); });
        const COLORREF dim = l.off ? C_DIM : C_MUTED;
        if (l.rival) text(L"★ rival", rx + cw - 160, ry, 60, 30, F_SMALL, l.off ? C_DIM : C_AMBER, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        text(l.country, rx + cw - 92, ry, 32, 30, F_SMALL, dim, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        text(std::to_wstring(rate[i]), rx + cw - 52, ry, 40, 30, F_SMALL, l.off ? C_DIM : C_TEXT, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    return top + hh + rows * rh + pad;
}

void draw(float x, float y) {
    const float scroll = g_scroll[P_OPPONENTS];
    float end = draw_options(P_OPPONENTS, x, draw_page_title(P_OPPONENTS, x, y));
    end = draw_roster(x, end + 4);
    g_page_h[P_OPPONENTS] = end + 24 + scroll;
}

}  // namespace oppp
