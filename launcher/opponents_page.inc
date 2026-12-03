// The Opponents page: its options, then a tick box for every driver in opponents.txt (next to GT6.exe), so single
// drivers can be switched off without editing the file. An unticked driver's line is written back as "#off <line>";
// GT6.exe (runtime/core/opponents.cpp, roster()) drops everything after a '#', so that line is skipped. Ticking takes
// the "#off " away again. Every other line (the header comments, blank lines, other comments) is kept as it is and
// isn't shown; the file's order and line endings stay the same.

namespace oppp {

const int kFewDrivers = 20;  // a grid bigger than the roster repeats names in a race

struct Line {
    std::string raw;   // the line as in the file, without its line ending
    std::string eol;   // "\n", "\r\n" or "" (the last line)
    bool driver = false, off = false, rival = false;
    wstring name, country;
};
std::vector<Line> g_lines;
wstring g_loaded_path;
FILETIME g_loaded_time{};
wstring g_error;  // why the list can't be shown or saved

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
    if (size_t h = s.find('#'); h != std::string::npos) s = s.substr(0, h);
    std::vector<std::string> part;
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
}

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

// The driver list, under the page's options. Returns the y below it.
float draw_roster(float x, float y) {
    load();
    draw_section(L"Drivers in opponents.txt", x, y);
    y += 26;
    if (g_lines.empty() && !g_error.empty()) {
        rrect(x, y, kCW, 56, 12, C_CARD);
        text(g_error, x + 16, y, kCW - 32, 56, F_BODY, C_AMBER, DT_LEFT | DT_VCENTER | DT_WORDBREAK);
        return y + 56;
    }
    std::vector<size_t> drivers;
    int on = 0;
    for (size_t i = 0; i < g_lines.size(); i++)
        if (g_lines[i].driver) drivers.push_back(i), on += !g_lines[i].off;
    const int n = (int)drivers.size();

    // header: the count, the warning, All on / All off
    const float hh = 80;
    const float top = y;
    const int cols = kCW >= 600 ? 2 : 1;
    const float rh = 32, pad = 8, cw = (kCW - pad * 2) / cols;
    const int rows = (n + cols - 1) / cols;
    rrect(x, y, kCW, hh + rows * rh + pad, 12, C_CARD);
    wchar_t count[64];
    swprintf(count, 64, L"%d of %d drivers on", on, n);
    text(count, x + 16, y + 12, kCW - 260, 24, F_VALUE, C_TEXT);
    button(L"All on", x + kCW - 222, y + 12, 100, 32, [] { all(true); });
    button(L"All off", x + kCW - 114, y + 12, 100, 32, [] { all(false); });
    wstring note;
    COLORREF nc = C_MUTED;
    if (!g_error.empty()) note = g_error, nc = C_AMBER;
    else if (on == 0) note = L"No drivers on: races use the game's own AI drivers, as with the roster off.", nc = C_AMBER;
    else if (on < kFewDrivers) note = L"Fewer than 20 drivers on: in a race with a bigger grid some names show twice.", nc = C_AMBER;
    else if (g_cfg[L"ai_roster"] != L"1") note = L"The driver roster above is off, so races don't use this list until it's on.";
    else if (g_game) note = L"The game reads this list when it starts: changes show the next time it starts.";
    else note = L"Untick a driver to leave them out of races. The star marks a rival.";
    text(note, x + 16, y + 42, kCW - 32, 40, F_SMALL, nc, DT_LEFT | DT_WORDBREAK);
    y += hh;

    // the drivers, in file order, down the first column then the second
    for (int k = 0; k < n; k++) {
        const size_t i = drivers[k];
        const Line& l = g_lines[i];
        const int c = k / rows, r = k % rows;
        const float rx = x + pad + c * cw, ry = y + r * rh;
        hudp::tick(rx, ry, cw - 4, !l.off, l.name, false, [i] { flip(i); }, [i] { flip(i); });
        const COLORREF dim = l.off ? C_DIM : C_MUTED;
        if (l.rival) text(L"★ rival", rx + cw - 120, ry, 60, 30, F_SMALL, l.off ? C_DIM : C_AMBER, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        text(l.country, rx + cw - 52, ry, 40, 30, F_SMALL, dim, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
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
