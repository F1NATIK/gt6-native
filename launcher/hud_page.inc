// The launcher's HUD page, with sub-tabs (Phone: the phone dashboard, at the end of this file). Displays: the option table's HUD rows. HUD layout: the race picture with a
// box for each of the game's overlay pieces (runtime/core/hud.cpp), dragged to set hud_<piece>_x/_y, and tick lists to turn
// them on and to hide the game's own pieces. Radar: every hud_radar_* key the game reads, with a preview.
// The boxes' default places and sizes are hud.cpp's, in units of a 1280x720 picture.
wstring editor_dir();  // (gt6_launcher.cpp: the Phone tab's preview uses the Track Editor's small web server)
wstring server_dir();
int server_port();

namespace hudp {

int g_tab;           // 0 Displays, 1 HUD layout, 2 Radar, 3 Second display, 4 Phone
int g_sel = 2;       // the picked piece (HudPiece order)
gp::Bitmap* g_stage;  // a race picture with no HUD on it
const COLORREF C_TEAL = rgb(52, 198, 180), C_TEAL_D = rgb(27, 72, 70), C_GOLD = rgb(242, 179, 61);

struct Piece {
    const wchar_t* name;
    const wchar_t* on;   // its switch
    const wchar_t* id;   // in hud_<id>_x/_y
};
const Piece kPieces[11] = {{L"MFD", L"hud_mfd", L"mfd"},           {L"Fuel readout", L"hud_overlay", L"fuel"}, {L"Radar", L"hud_radar", L"radar"},
                           {L"Track map", L"hud_map", L"map"},      {L"Timing tower", L"hud_tower", L"tower"}, {L"Race time", L"hud_time", L"time"},
                           {L"Clock", L"hud_clock", L"clock"},      {L"Track wetness", L"hud_rain", L"rain"},   {L"Tyres", L"hud_tyres", L"tyres"},
                           {L"Headlights", L"hud_lights", L"lights"}, {L"Speedo and tacho", L"hud_dash", L"dash"}};
struct Own {
    const wchar_t* name;
    const wchar_t* hide;
};
const Own kOwn[13] = {{L"Track map", L"hud_hide_map"},       {L"Position", L"hud_hide_pos"},          {L"Lap counter", L"hud_hide_lap"},       {L"Lap timer (middle)", L"hud_hide_laptime"},
                      {L"Total time", L"hud_hide_time"},        {L"Best and last lap", L"hud_hide_best"}, {L"Standings", L"hud_hide_tower"},
                      {L"Fuel gauge", L"hud_hide_fuel"},        {L"Time of day", L"hud_hide_clock"},     {L"Track wetness", L"hud_hide_rain"},
                      {L"Tyre condition", L"hud_hide_tyres"},   {L"G-meter", L"hud_hide_gmeter"},        {L"Dials and warning lamps (speedo, tacho)", L"hud_hide_lights"}};

// reads a key without adding it: g_cfg[] would add an empty one, and save_ini would write it as key=, which the game reads as 0
wstring get(const wstring& key) {
    auto it = g_cfg.find(key);
    if (it == g_cfg.end() || it->second.empty()) return wstring();
    // the other spellings settings.cpp accepts, turned into the one this page writes
    const wstring& v = it->second;
    const bool digit = iswdigit(v[0]) != 0;
    const int n = _wtoi(v.c_str());
    if (key == L"hud_radar_show" && digit) return n == 0 ? L"off" : n == 1 ? L"near" : L"always";
    if (key == L"hud_tower_name" && digit) return n == 1 ? L"short" : n == 2 ? L"car" : L"driver";
    if (key == L"hud_tower_flags" || key == L"hud_radar_labels" || key == L"hud_radar_square" || key == L"hud_clock_pc")
        return (n != 0 || v == L"on" || v == L"square" || v == L"pc") ? L"1" : L"0";
    if (key == L"hud_clock_24h") return v == L"12" ? L"12" : (v == L"24" || n != 0) ? L"24" : L"12";
    if (key == L"hud_style") return v == L"gt6" || (digit && n != 0) ? L"1" : L"0";
    return v;
}
int num(const wchar_t* key, int def) {
    const wstring v = get(key);
    return v.empty() ? def : _wtoi(v.c_str());
}
bool on(const wchar_t* key) { return num(key, 0) != 0; }
wstring pos_key(int i, bool y) { return wstring(L"hud_") + kPieces[i].id + (y ? L"_y" : L"_x"); }
// a position key: percent with decimals (whole percents made the boxes jump up to 13 picture pixels from where they were let go)
float numf(const wstring& key, float def) {
    const wstring v = get(key);
    return v.empty() ? def : (float)_wtof(v.c_str());
}
wstring pct(float f) {  // "37.25", "37.5", "37"
    wchar_t b[32];
    swprintf(b, 32, L"%.2f", f);
    wstring s = b;
    while (s.back() == L'0') s.pop_back();
    if (s.back() == L'.') s.pop_back();
    return s;
}
float pos(int i, bool y) { return numf(pos_key(i, y), -1); }

// ---- where hud.cpp puts each piece ---------------------------------------------------------------------------
float unit() {
    const int s = num(L"hud_scale", 0);
    return 1.25f * (s > 0 ? s / 2.0f : 1.0f);
}
int tower_cols() {
    const wstring c = get(L"hud_tower_cols").empty() ? L"gap" : get(L"hud_tower_cols");
    int n = 0;
    for (const wchar_t* k : {L"gap", L"int", L"best", L"last"}) n += c.find(k) != wstring::npos;
    return n;
}
struct R {
    float x, y, w, h;
};

// ---- the real HUD: the launcher started again with --hud-serve (launcher/hud_render.cpp) draws it with the game's own code -----------------
// It runs once in the background; each time a setting changes it is given a copy of the settings and writes a 1280x720
// picture of the HUD over a made-up race, and where each piece went (and its default place).
namespace live {
HANDLE g_proc, g_in, g_out;
bool g_failed;
wstring g_last;                 // the settings the picture was drawn with
gp::Bitmap* g_pic;              // premultiplied, 1280x720
std::vector<uint32_t> g_px;
bool g_have[11];
R g_at[11], g_def[11];          // in picture units (1280x720)
wstring temp(const wchar_t* name) {
    wchar_t t[MAX_PATH];
    GetTempPathW(MAX_PATH, t);
    return wstring(t) + name;
}
bool start() {
    if (g_proc) return true;
    if (g_failed) return false;
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    const wstring exe = self;  // (the preview is built into the launcher: a second copy of it with --hud-serve)

    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE in_r, in_w, out_r, out_w;
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0)) return !(g_failed = true);
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = in_r;
    si.hStdOutput = out_w;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    wstring cmd = L"\"" + exe + L"\" --hud-serve";
    const bool ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(in_r);
    CloseHandle(out_w);
    if (!ok) {
        CloseHandle(in_w);
        CloseHandle(out_r);
        return !(g_failed = true);
    }
    CloseHandle(pi.hThread);
    g_proc = pi.hProcess, g_in = in_w, g_out = out_r;
    return true;
}
std::string utf8(const wstring& w) {
    std::string s(WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr), 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), (int)s.size(), nullptr, nullptr);
    return s;
}
// Draws the HUD again if a setting changed. False when there is no picture (the helper missing or failed).
bool update() {
    wstring now;
    for (auto& [k, v] : g_cfg)
        if (k.rfind(L"hud_", 0) == 0 || k == L"hud2" || k == L"hud2_pieces") now += k + L"=" + v + L"\n";
    if (g_pic && now == g_last) return true;
    if (!start()) return false;
    const wstring ini = temp(L"gt6_hud_preview.ini"), raw = temp(L"gt6_hud_preview.raw"), txt = temp(L"gt6_hud_preview.txt");
    {
        const std::string s = utf8(now);
        FILE* f = _wfopen(ini.c_str(), L"wb");
        if (!f) return g_pic != nullptr;
        fwrite(s.data(), 1, s.size(), f);
        fclose(f);
    }
    const std::string line = utf8(ini + L"|1280|720|" + raw + L"|" + txt + L"|0") + "\n";
    DWORD n = 0;
    char reply[16] = {};
    DWORD got = 0;
    if (!WriteFile(g_in, line.data(), (DWORD)line.size(), &n, nullptr)) {
        g_failed = true, g_proc = nullptr;
        return g_pic != nullptr;
    }
    for (DWORD k = 0; k < sizeof(reply) - 1; k++) {  // one line back
        if (!ReadFile(g_out, reply + k, 1, &got, nullptr) || !got) {
            g_failed = true, g_proc = nullptr;
            return g_pic != nullptr;
        }
        if (reply[k] == '\n') break;
    }
    if (strncmp(reply, "ok", 2)) return g_pic != nullptr;
    g_last = now;
    FILE* f = _wfopen(raw.c_str(), L"rb");
    if (!f) return g_pic != nullptr;
    g_px.resize(1280 * 720);
    const size_t read = fread(g_px.data(), 4, g_px.size(), f);
    fclose(f);
    if (read != g_px.size()) return g_pic != nullptr;
    delete g_pic;
    g_pic = new gp::Bitmap(1280, 720, 1280 * 4, PixelFormat32bppPARGB, (BYTE*)g_px.data());
    for (bool& h : g_have) h = false;
    if (FILE* t = _wfopen(txt.c_str(), L"r")) {
        int i, x, y, w, h, dx, dy;
        while (fscanf(t, "%d %d %d %d %d %d %d", &i, &x, &y, &w, &h, &dx, &dy) == 7)
            if (i >= 0 && i < 11) g_have[i] = true, g_at[i] = {(float)x, (float)y, (float)w, (float)h}, g_def[i] = {(float)dx, (float)dy, (float)w, (float)h};
        fclose(t);
    }
    return true;
}
}  // namespace live

R default_rect(int i) {
    if (live::g_pic && live::g_have[i]) return live::g_def[i];  // (the real HUD's own sizes)
    const float u = unit(), W = 1280, H = 720;
    float bottom = H - 24 * u;
    R piece_rect(int i);
    if (i == 0 && on(L"hud_overlay")) bottom = piece_rect(1).y - 4 * u;  // the MFD sits on the fuel readout, wherever that is
    switch (i) {
    case 0: return {W - 24 * u - 232 * u, bottom - 124 * u, 232 * u, 124 * u};
    case 1: return {W - 24 * u - 232 * u, bottom - 58 * u, 232 * u, 58 * u};
    case 2: {
        const float s = 130 * u * std::max(25, num(L"hud_radar_size", 100)) / 100.0f;
        return {W - 24 * u - s, H * 0.30f, s, s};
    }
    case 3: return {24 * u, H - 143 * u - H * 0.12f, 200 * u, 143 * u};
    case 4: {
        const int name = get(L"hud_tower_name") == L"short" ? 1 : get(L"hud_tower_name") == L"car" ? 2 : 0;
        const float nw = name == 1 ? 44 * u : name == 2 ? 150 * u : 120 * u, fw = num(L"hud_tower_flags", 1) ? 22 * u : 0;
        const int rows = num(L"hud_tower_rows", 0) > 0 ? num(L"hud_tower_rows", 0) : 8;  // (a sample race of 8)
        return {W * 0.02f, H * 0.25f, 34 * u + fw + nw + tower_cols() * 58 * u + 10 * u, 18 * u + 22 * u * rows + 6 * u};
    }
    case 5: return {W - 24 * u - 150 * u, 20 * u, 150 * u, 50 * u};
    case 6: return {W * 0.02f, H * 0.17f, 96 * u, 42 * u};
    case 7: return {W * 0.02f + 102 * u, H * 0.17f, 84 * u, 42 * u};
    case 8: return {24 * u + 208 * u, H - 88 * u - H * 0.12f, 118 * u, 88 * u};
    default: return {W * 0.02f + 192 * u, H * 0.17f, 70 * u, 42 * u};
    }
}
// as hud.cpp's place(): the launcher's percent of the picture for the top left, kept inside it
R piece_rect(int i) {
    R r = default_rect(i);
    if (pos(i, false) >= 0) r.x = pos(i, false) * 1280 / 100.0f;
    if (pos(i, true) >= 0) r.y = pos(i, true) * 720 / 100.0f;
    r.x = std::max(0.0f, std::min(r.x, 1280 - r.w));
    r.y = std::max(0.0f, std::min(r.y, 720 - r.h));
    return r;
}
void set_pos(int i, float x, float y) {  // x, y in picture units, top left
    const R r = default_rect(i);
    x = std::max(0.0f, std::min(x, 1280 - r.w));
    y = std::max(0.0f, std::min(y, 720 - r.h));
    g_cfg[pos_key(i, false)] = pct(x * 100 / 1280);
    g_cfg[pos_key(i, true)] = pct(y * 100 / 720);
}
void back_to_default(int i) {
    g_cfg.erase(pos_key(i, false));
    g_cfg.erase(pos_key(i, true));
}

// ---- small controls -------------------------------------------------------------------------------------------
void tick(float x, float y, float w, bool checked, const wstring& label, bool cur, std::function<void()> flip, std::function<void()> pick) {
    const float h = 30;
    if (cur) rrect(x, y, w, h, 6, rgb(26, 38, 48));
    else if (hot(x, y, w, h)) rrect(x, y, w, h, 6, rgb(24, 33, 43));
    rrect(x + 8, y + 5, 20, 20, 5, checked ? C_TEAL : rgb(14, 20, 26));
    if (!checked) rrect_line(x + 8, y + 5, 20, 20, 5, rgb(44, 56, 67), 1.5f);
    else {
        line(x + 13, y + 15, x + 17, y + 19, rgb(6, 34, 31), 2.5f);
        line(x + 17, y + 19, x + 24, y + 11, rgb(6, 34, 31), 2.5f);
    }
    text(label, x + 38, y, w - 44, h, F_BODY, checked ? C_TEXT : C_MUTED);
    hit(x, y, 36, h, std::move(flip));
    hit(x + 36, y, w - 36, h, std::move(pick));
}
// one of several values for a key; an empty key counts as `def`
void seg(float x, float y, float w, const wstring& key, const std::vector<Choice>& items, const wstring& def) {
    const float h = 34;
    rrect(x, y, w, h, 8, C_CTRL);
    const float bw = w / items.size();
    const wstring cur = get(key).empty() ? def : get(key);
    for (size_t i = 0; i < items.size(); i++) {
        const float bx = x + bw * i;
        const bool is = cur == items[i].value;
        if (is) rrect(bx + 2, y + 2, bw - 4, h - 4, 6, C_TEAL_D);
        else if (hot(bx, y, bw, h)) rrect(bx + 2, y + 2, bw - 4, h - 4, 6, C_CTRL_HI);
        text(items[i].label, bx + 2, y, bw - 4, h, is ? F_BTN : F_BODY, is ? rgb(201, 246, 238) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (!is) {
            const wstring v = items[i].value;
            hit(bx, y, bw, h, [key, v] { set_value(key, v); });
        }
    }
}
// a number key from lo to hi in steps; shown with its unit
void range(float x, float y, float w, const wstring& key, int lo, int hi, int step, int def, const wstring& unit) {
    const int v = std::clamp(num(key.c_str(), def), lo, hi);
    const float cy = y + 17, fx = x + w * (v - lo) / (float)(hi - lo);
    rrect(x, cy - 3, w, 6, 3, C_CTRL_HI);
    rrect(x, cy - 3, std::max(fx - x, 6.0f), 6, 3, C_TEAL);
    circle(fx, cy, 8, C_TEXT);
    text(std::to_wstring(v) + unit, x + w + 10, y, 90, 34, F_BODY, C_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (g_layer >= g_top_layer) {
        Hit hh{x - 8, y, w + 16, 34, nullptr, nullptr};
        hh.drag = [x, w, key, lo, hi, step](float mx) {
            int nv = lo + (int)((std::clamp((mx - x) / w, 0.f, 1.f) * (hi - lo)) / step + 0.5f) * step;
            g_cfg[key] = std::to_wstring(std::clamp(nv, lo, hi));
            InvalidateRect(g_main, nullptr, FALSE);
        };
        g_hits.push_back(std::move(hh));
    }
}
float label(float x, float y, const wstring& s, const wstring& sub = L"") {
    text(s, x, y + (sub.empty() ? 0 : -7), 140, 34, F_BODY, C_TEXT);
    if (!sub.empty()) text(sub, x, y + 13, 140, 22, F_SMALL, C_DIM);
    return y;
}

// ---- the radar, drawn as the game draws it ----------------------------------------------------------------------
unsigned hexcol(const wstring& s, unsigned def) {
    if (s.empty() || s == L"auto") return def;
    return (unsigned)wcstoul(s.c_str(), nullptr, 16) & 0xFFFFFF;
}
const wchar_t* const kColNames[5] = {L"you", L"other", L"close", L"side", L"bg"};
const unsigned kColDef[5] = {0xF2B33D, 0xFFFFFF, 0xF08A3C, 0xE5484D, 0x000000};
std::vector<wstring> radar_cols() {
    std::vector<wstring> c = {L"f2b33d", L"ffffff", L"f08a3c", L"e5484d", L"000000"};
    const wstring v = get(L"hud_radar_colours");
    size_t a = 0;
    for (int i = 0; i < 5 && a <= v.size() && !v.empty(); i++) {
        size_t b = v.find(L',', a);
        c[i] = v.substr(a, b == wstring::npos ? wstring::npos : b - a);
        if (b == wstring::npos) break;
        a = b + 1;
    }
    return c;
}
void set_radar_col(int i, const wstring& v) {
    auto c = radar_cols();
    c[i] = v;
    set_value(L"hud_radar_colours", c[0] + L"," + c[1] + L"," + c[2] + L"," + c[3] + L"," + c[4]);
}
COLORREF cref(unsigned c) { return RGB(c >> 16 & 255, c >> 8 & 255, c & 255); }
// A piece's look: its own hud_<id>_style, else the overall hud_style (modern, game); and its background's opacity in %
// (its own hud_<id>_opacity, else the look's: modern 83, GT4 80, game 35; the radar's is hud_radar_bg).
wstring piece_style(int i) {
    const wstring v = get((L"hud_" + wstring(kPieces[i].id) + L"_style").c_str());
    if (v == L"modern" || v == L"gt4" || v == L"game") return v;
    return get(L"hud_style") == L"1" || get(L"hud_style") == L"gt6" ? L"game" : get(L"hud_style") == L"2" ? L"gt4" : L"modern";
}
int piece_opacity(int i) {
    const int o = num((L"hud_" + wstring(kPieces[i].id) + L"_opacity").c_str(), -1);
    if (o >= 0) return std::min(o, 100);
    if (i == 2) return std::clamp(num(L"hud_radar_bg", 80), 0, 100);
    const wstring st = piece_style(i);
    return st == L"game" ? 35 : st == L"gt4" ? 80 : 83;
}
void car_shape(float cx, float cy, float l, float w, COLORREF c, BYTE a) { rrect(cx - w / 2, cy - l / 2, w, l, std::min(w, l) / 3, c, a); }
void draw_radar(float x, float y, float size) {
    const bool sq = on(L"hud_radar_square");
    const float r = size / 2, cx = x + r, cy = y + r;
    const int range_m = std::clamp(num(L"hud_radar_range", 30), 5, 200);
    const BYTE bga = (BYTE)(piece_opacity(2) * 255 / 100), ca = (BYTE)(std::clamp(num(L"hud_radar_cars", 100), 0, 100) * 255 / 100);
    const auto c = radar_cols();
    const COLORREF you = cref(hexcol(c[0], kColDef[0])), other = cref(hexcol(c[1], kColDef[1])), close = cref(hexcol(c[2], kColDef[2])),
                   side = cref(hexcol(c[3], kColDef[3])), bg = cref(hexcol(c[4], kColDef[4]));
    gp::GraphicsPath clip;
    if (sq) make_rrect(clip, x, y, size, size, 6);
    else clip.AddEllipse(x * g_s, y * g_s, size * g_s, size * g_s);
    g_g->SetClip(&clip);
    fill(x, y, size, size, bg, bga);
    gp::Pen ring(col(RGB(255, 255, 255), 46), 1 * g_s);
    for (float f : {1 / 3.0f, 2 / 3.0f}) g_g->DrawEllipse(&ring, (cx - r * f) * g_s, (cy - r * f) * g_s, 2 * r * f * g_s, 2 * r * f * g_s);
    g_g->DrawLine(&ring, cx * g_s, y * g_s, cx * g_s, (y + size) * g_s);
    g_g->DrawLine(&ring, x * g_s, cy * g_s, (x + size) * g_s, cy * g_s);
    if (on(L"hud_radar_labels") && r >= 45)
        for (float f : {1 / 3.0f, 2 / 3.0f, 1.0f})
            text(std::to_wstring((int)(range_m * f + 0.5f)) + L" m", cx + 3, cy - r * f + 1, 50, 14, F_SMALL, rgb(150, 156, 162));
    // the sample race: one alongside on the left, two ahead, one behind (metres left, metres ahead)
    const float sc = r / range_m, cl = 4.2f * sc, cw = 1.8f * sc;
    struct S {
        float l, f;
    };
    bool left = false;
    for (S s : {S{3.0f, 1.5f}, S{-1.5f, 14.0f}, S{2.0f, 22.0f}, S{-4.0f, -11.0f}}) {
        const float d = sqrtf(s.l * s.l + s.f * s.f);
        if (d > range_m * 1.1f) continue;
        const bool along = fabsf(s.f) < 6 && fabsf(s.l) < 3.5f;
        left = left || (along && s.l > 0);
        car_shape(cx - s.l * sc, cy - s.f * sc, cl, cw, along ? side : d < 12 ? close : other, ca);
    }
    car_shape(cx, cy, cl, cw, you, 255);
    if (left) rrect(sq ? x + 2 : cx - r + r * 0.08f, cy - size * 0.18f, size * 0.035f, size * 0.36f, 2, side, 230);
    g_g->ResetClip();
    if (sq) rrect_line(x + 1, y + 1, size - 2, size - 2, 6, rgb(70, 74, 78));
    else {
        gp::Pen edge(col(RGB(255, 255, 255), 56), 1 * g_s);
        g_g->DrawEllipse(&edge, (x + 0.5f) * g_s, (y + 0.5f) * g_s, (size - 1) * g_s, (size - 1) * g_s);
    }
}

// ---- HUD layout -------------------------------------------------------------------------------------------------
void draw_piece(int i, float bx, float by, float bw, float bh, float s) {
    if (i == 2) {
        draw_radar(bx, by, bw);
        return;
    }
    const BYTE a = (BYTE)(piece_opacity(i) * 255 / 100);
    const bool gt4 = piece_style(i) == L"gt4";
    if (a) rrect(bx, by, bw, bh, gt4 ? 0.09f * std::min(bw, bh) : std::min(6.0f, bh * 0.12f), gt4 ? rgb(0, 0, 0) : rgb(7, 9, 12), a);
    static const wchar_t* const head[11] = {L"MFD", L"FUEL", L"", L"", L"DRIVER", L"TOTAL TIME", L"TIME", L"WATER", L"TYRES", L"LAMP", L"SPEED"};
    static const wchar_t* const val[11] = {L"Brake balance", L"24.6 L", L"", L"", L"", L"1:23.456", L"16:10", L"0%", L"", L"LOW", L"3  142 km/h"};
    if (i == 3) {  // a track outline with cars on it
        gp::Pen p(col(RGB(207, 216, 222)), std::max(1.5f, bh * 0.03f) * g_s);
        g_g->DrawEllipse(&p, (bx + bw * 0.12f) * g_s, (by + bh * 0.16f) * g_s, bw * 0.76f * g_s, bh * 0.68f * g_s);
        circle(bx + bw * 0.5f, by + bh * 0.16f, std::max(3.0f, bh * 0.05f), C_GOLD);
        circle(bx + bw * 0.86f, by + bh * 0.5f, std::max(3.0f, bh * 0.045f), rgb(79, 139, 214));
        return;
    }
    if (i == 4) {
        const int rows = num(L"hud_tower_rows", 0) > 0 ? num(L"hud_tower_rows", 0) : 8;
        const float rh = (bh - 24 * s) / rows;
        text(head[i], bx + 8, by + 2, bw - 16, 18 * s, F_SMALL, rgb(120, 126, 132));
        for (int k = 0; k < rows; k++) {
            const float ry = by + 18 * s + k * rh;
            if (k == rows - 3) rrect(bx + 2, ry, bw - 4, rh, 2, C_GOLD, 40);
            circle(bx + 14 * s, ry + rh / 2, rh * 0.3f, k == rows - 3 ? C_GOLD : rgb(79 + k * 20, 139, 214 - k * 15));
            if (rh >= 11) text(std::to_wstring(k + 1), bx + 26 * s, ry, 40, rh, F_SMALL, k == rows - 3 ? C_GOLD : C_TEXT);
        }
        return;
    }
    if (i == 8) {  // four tyres
        for (int k = 0; k < 4; k++) rrect(bx + bw * (k % 2 ? 0.62f : 0.18f), by + bh * (k < 2 ? 0.18f : 0.56f), bw * 0.2f, bh * 0.28f, 3, k == 1 ? C_AMBER : C_GREEN, 200);
        return;
    }
    text(head[i], bx + 8, by + 2, bw - 16, bh * 0.4f, F_SMALL, rgb(120, 126, 132));
    text(val[i], bx + 8, by + bh * 0.38f, bw - 16, bh * 0.55f, F_BODY_B, C_TEXT);
    if (i == 1) rrect(bx + 8, by + bh - 8, (bw - 16) * 0.62f, 3, 1.5f, C_ACCENT);
}

namespace two {
unsigned pieces();
}
float g_stage_x, g_stage_y, g_stage_s;  // where draw_stage last put the picture (for the mouse wheel)
void draw_stage(float x, float y, float W) {
    const float H = W * 9 / 16, s = W / 1280;
    g_stage_x = x;
    g_stage_y = y;
    g_stage_s = s;
    if (g_stage) {
        g_g->SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
        g_g->DrawImage(g_stage, gp::RectF(x * g_s, y * g_s, W * g_s, H * g_s));
    } else {
        fill(x, y, W, H, rgb(20, 26, 32));
    }
    rrect_line(x, y, W, H, 4, rgb(44, 56, 67));
    const bool real = live::update();
    if (real) {  // the game's own drawing of the HUD
        g_g->SetInterpolationMode(gp::InterpolationModeHighQualityBicubic);
        g_g->DrawImage(live::g_pic, gp::RectF(x * g_s, y * g_s, W * g_s, H * g_s));
    }
    for (int i = 0; i < 11; i++) {
        if (!on(kPieces[i].on) || (i == 2 && get(L"hud_radar_show") == L"off")) continue;
        if (on(L"hud2") && (two::pieces() >> i & 1)) continue;  // (on the second display)
        if (real && !live::g_have[i]) continue;
        const R r = real ? live::g_at[i] : piece_rect(i);
        const float bx = x + r.x * s, by = y + r.y * s, bw = r.w * s, bh = r.h * s;
        if (!real) draw_piece(i, bx, by, bw, bh, s);
        const bool sel = g_sel == i, ho = hot(bx, by, bw, bh);
        if (sel || ho) {
            rrect_line(bx - 1, by - 1, bw + 2, bh + 2, 4, C_TEAL, 2);
            const float tw = 9 + 7 * wcslen(kPieces[i].name);
            rrect(bx, std::max(y, by - 17), tw, 15, 3, C_TEAL);
            text(kPieces[i].name, bx + 4, std::max(y, by - 17), tw - 6, 15, F_SMALL, rgb(5, 33, 30));
        }
        if (pos(i, false) < 0 && pos(i, true) < 0 && (sel || ho)) text(L"auto", bx + bw - 34, by + 2, 32, 14, F_SMALL, C_TEAL, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        if (g_layer >= g_top_layer) {
            Hit hh{bx, by, bw, bh, nullptr, nullptr};
            // the press picks it; moving the mouse moves it, by where it was grabbed
            hh.drag = [i, x, y, s, r, first = true, gx = 0.0f, gy = 0.0f](float mx) mutable {
                const float px_ = (mx - x) / s, py_ = (g_my - y) / s;
                if (first) {
                    first = false;
                    gx = px_ - r.x;
                    gy = py_ - r.y;
                    g_sel = i;
                    InvalidateRect(g_main, nullptr, FALSE);
                    return;
                }
                set_pos(i, px_ - gx, py_ - gy);
                InvalidateRect(g_main, nullptr, FALSE);
            };
            g_hits.push_back(std::move(hh));
        }
    }
}

float draw_selected(float x, float y, float w) {
    const int i = g_sel;
    text(kPieces[i].name, x, y, w, 26, F_VALUE, C_TEAL);
    y += 30;
    const R r = piece_rect(i);
    wchar_t b[96];
    if (pos(i, false) < 0 && pos(i, true) < 0) swprintf(b, 96, L"In its own place. Drag it, or pick it and use the arrow keys.");
    else swprintf(b, 96, L"Across %d%%, down %d%% of the picture.", (int)(r.x * 100 / 1280 + 0.5f), (int)(r.y * 100 / 720 + 0.5f));
    text(b, x, y, w, 20, F_SMALL, C_MUTED);
    y += 24;
    if (pos(i, false) >= 0 || pos(i, true) >= 0) {
        button(L"Back to its own place", x, y, 190, 32, [i] {
            back_to_default(i);
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
        y += 42;
    }
    // its look and its background's opacity (hud_<id>_style, hud_<id>_opacity)
    {
        const wstring id = kPieces[i].id, sk = L"hud_" + id + L"_style", ok = L"hud_" + id + L"_opacity";
        text(L"Style", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, sk, {{L"Modern", L"modern"}, {L"GT4", L"gt4"}, {L"Game", L"game"}}, piece_style(i));
        y += 42;
        text(L"Opacity", x, y, 80, 34, F_BODY, C_MUTED);
        range(x + 80, y, w - 180, ok, 0, 100, 5, piece_opacity(i), L"%");
        y += 42;
        if (i != 2) {  // (the radar: its own Size below)
            text(L"Size", x, y, 80, 34, F_BODY, C_MUTED);
            range(x + 80, y, w - 180, L"hud_" + id + L"_size", 25, 250, 5, 100, L"%");
            y += 42;
        }
    }
    if (i == 2) {
        text(L"Size", x, y, 80, 34, F_BODY, C_MUTED);
        range(x + 80, y, w - 180, L"hud_radar_size", 25, 300, 5, 100, L"%");
        y += 40;
        text(L"Colours and range: Radar tab.", x, y, w, 36, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        y += 40;
    } else if (i == 4) {
        text(L"Names", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_tower_name", {{L"Driver", L"driver"}, {L"Short", L"short"}, {L"Car", L"car"}}, L"driver");
        y += 42;
        text(L"Columns", x, y, 80, 34, F_BODY, C_MUTED);
        const wstring cols = get(L"hud_tower_cols").empty() ? L"gap" : get(L"hud_tower_cols");
        static const std::pair<const wchar_t*, const wchar_t*> kc[4] = {{L"gap", L"Gap"}, {L"int", L"Interval"}, {L"best", L"Best"}, {L"last", L"Last"}};
        const float cw = (w - 80) / 4;
        for (int k = 0; k < 4; k++) {
            const bool is = cols.find(kc[k].first) != wstring::npos;
            const float cx = x + 80 + cw * k;
            rrect(cx + 2, y + 2, cw - 4, 30, 15, is ? C_TEAL_D : rgb(14, 20, 26));
            rrect_line(cx + 2, y + 2, cw - 4, 30, 15, is ? C_TEAL : rgb(44, 56, 67));
            text(kc[k].second, cx + 2, y + 2, cw - 4, 30, F_BODY, is ? rgb(201, 246, 238) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            hit(cx, y, cw, 34, [k, cols] {
                wstring out;
                for (int j = 0; j < 4; j++) {
                    bool want = cols.find(kc[j].first) != wstring::npos;
                    if (j == k) want = !want;
                    if (want) out += (out.empty() ? L"" : L",") + wstring(kc[j].first);
                }
                set_value(L"hud_tower_cols", out.empty() ? L"gap" : out);
            });
        }
        y += 42;
        text(L"Rows", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_tower_rows", {{L"All", L"0"}, {L"4", L"4"}, {L"6", L"6"}, {L"8", L"8"}, {L"10", L"10"}, {L"12", L"12"}}, L"0");
        y += 42;
        text(L"Flags", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_tower_flags", {{L"On", L"1"}, {L"Off", L"0"}}, L"1");
        y += 42;
        text(L"Fewer rows keep the leader at the top and you in view.", x, y, w, 20, F_SMALL, C_DIM);
        y += 24;
    } else if (i == 6) {
        text(L"Shows", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_clock_pc", {{L"Track's time", L"0"}, {L"PC's time", L"1"}}, L"0");
        y += 42;
        text(L"Hours", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_clock_24h", {{L"24 hour", L"24"}, {L"12 hour", L"12"}}, L"24");
        y += 42;
    } else if (i == 3) {
        text(L"Map", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_map_mode", {{L"Fixed", L"fixed"}, {L"Rotating", L"rotating"}, {L"Zoomed", L"zoomed"}}, L"fixed");
        y += 42;
        if (get(L"hud_map_mode") == L"zoomed" || get(L"hud_map_mode") == L"2") {
            text(L"Across", x, y, 80, 34, F_BODY, C_MUTED);
            range(x + 80, y, w - 180, L"hud_map_zoom", 200, 1500, 50, 400, L" m");
            y += 42;
        }
        text(L"Fixed keeps north up. Rotating turns the whole track so your way is up. Zoomed follows your car close up. A track's map is saved after your first lap on it and is there from the start next time.",
             x, y, w, 52, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        y += 56;
    } else if (i == 10) {
        text(L"Units", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_dash_units", {{L"km/h", L"kmh"}, {L"mph", L"mph"}}, L"kmh");
        y += 42;
        text(L"Shift lights, gear, speed and revs, with lamps for headlights, TCS, ABS, ASM, low fuel and the rev limiter. With it on you can hide GT6's own dials (\"Dials and warning lamps\" under GT6's own).",
             x, y, w, 52, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        y += 56;
    } else if (i == 8) {
        text(L"Layout", x, y, 80, 34, F_BODY, C_MUTED);
        seg(x + 80, y, w - 80, L"hud_tyres_layout", {{L"Cards", L"cards"}, {L"Compact", L"compact"}}, L"cards");
        y += 42;
        text(L"Shows", x, y, 80, 34, F_BODY, C_MUTED);
        const wstring cur = get(L"hud_tyres_show").empty() ? L"temp,wear" : get(L"hud_tyres_show");
        static const std::pair<const wchar_t*, const wchar_t*> kt[4] = {{L"temp", L"Temp"}, {L"wear", L"Tread"}, {L"load", L"Load"}, {L"slip", L"Slip"}};
        const float cw = (w - 80) / 4;
        for (int k = 0; k < 4; k++) {
            const bool is = cur.find(kt[k].first) != wstring::npos;
            const float cx = x + 80 + cw * k;
            rrect(cx + 2, y + 2, cw - 4, 30, 15, is ? C_TEAL_D : rgb(14, 20, 26));
            rrect_line(cx + 2, y + 2, cw - 4, 30, 15, is ? C_TEAL : rgb(44, 56, 67));
            text(kt[k].second, cx + 2, y + 2, cw - 4, 30, F_BODY, is ? rgb(201, 246, 238) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            hit(cx, y, cw, 34, [k, cur] {
                wstring out;
                for (int j = 0; j < 4; j++) {
                    bool want = cur.find(kt[j].first) != wstring::npos;
                    if (j == k) want = !want;
                    if (want) out += (out.empty() ? L"" : L",") + wstring(kt[j].first);
                }
                set_value(L"hud_tyres_show", out.empty() ? L"none" : out);
            });
        }
        y += 42;
        text(L"Temperature colours each tyre, tread fills it. Load is against the four's average (100 is even); slip turns red as the tyre slides.", x, y, w, 52, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        y += 56;    } else {
        static const wchar_t* const note[11] = {L"D-pad left/right changes page, up/down the value. It sits above the fuel readout unless moved.",
                                                L"Litres, %, fuel per lap and laps left.", L"", L"Numbered cars in their colours. The track fills in as the cars drive it.", L"",
                                                L"Race time and lap time.", L"", L"The track's water, as the game's own piece shows it.",
                                                L"Each tyre's temperature and tread left.", L"Headlights off, low or high.", L""};
        text(note[i], x, y, w, 36, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
        y += 40;
    }
    return y;
}

float draw_layout(float x, float y) {
    draw_stage(x, y, kCW);
    y += kCW * 9 / 16 + 8;
    text(L"Drag a box to move it; the mouse wheel over a box resizes it. Pick one and use the arrow keys to nudge it (Shift: bigger steps), + and - to resize. In a race, F6 does the same with the mouse in the game. Off pieces aren't shown.",
         x, y, kCW, 40, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
    y += 48;
    const float cw = (kCW - 16) / 2, top = y;
    // left: our pieces and the look
    rrect(x, y, cw, 30 * 10 + 56, 12, C_CARD);
    draw_section(L"Yours", x + 14, y + 10);
    float ly = y + 34;
    for (int i = 0; i < 11; i++) {
        const wstring k = kPieces[i].on;
        tick(x + 6, ly, cw - 12, on(kPieces[i].on), kPieces[i].name, g_sel == i, [k, i] {
            set_value(k, on(k.c_str()) ? L"0" : L"1");
            g_sel = i;
        }, [i] {
            g_sel = i;
            InvalidateRect(g_main, nullptr, FALSE);
        });
        ly += 30;
    }
    y = top + 30 * 10 + 56 + 10;
    rrect(x, y, cw, 92, 12, C_CARD);
    draw_section(L"Look of every piece (each can change its own)", x + 14, y + 10);
    seg(x + 14, y + 36, cw - 28, L"hud_style", {{L"Modern", L"0"}, {L"GT4", L"2"}, {L"Game", L"1"}}, L"0");
    const float left_end = y + 92;
    // right: the game's own pieces, the picked one, and the buttons
    const float rx = x + cw + 16;
    y = top;
    rrect(rx, y, cw, 30 * 13 + 46, 12, C_CARD);
    draw_section(L"GT6's own", rx + 14, y + 10);
    ly = y + 34;
    for (auto& o : kOwn) {
        const wstring k = o.hide;
        tick(rx + 6, ly, cw - 12, !on(o.hide), o.name, false, [k] { set_value(k, on(k.c_str()) ? L"0" : L"1"); }, [k] { set_value(k, on(k.c_str()) ? L"0" : L"1"); });
        ly += 30;
    }
    y += 30 * 13 + 46 + 10;
    bool all_hidden = true;
    for (auto& o : kOwn) all_hidden = all_hidden && on(o.hide);
    button(all_hidden ? L"Show GT6's own HUD" : L"Hide GT6's own HUD", rx, y, cw, 36, [all_hidden] {
        for (auto& o : kOwn) g_cfg[o.hide] = all_hidden ? L"0" : L"1";
        save_now();
        InvalidateRect(g_main, nullptr, FALSE);
    });
    y += 44;
    button(L"Reset layout", rx, y, cw, 36, [] {
        ask(L"Reset the HUD layout?", L"Every box goes back to its own place and GT6's own pieces show again. Which pieces are on stays as it is.", L"Reset", L"Cancel", [] {
            for (int i = 0; i < 11; i++) back_to_default(i);
            for (auto& o : kOwn) g_cfg[o.hide] = L"0";
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
    });
    y += 48;
    rrect(rx, y, cw, 10, 12, C_CARD);  // (sized below)
    const float sy = y;
    y = draw_selected(rx + 14, y + 12, cw - 28) + 6;
    rrect(rx, sy, cw, y - sy, 12, C_CARD);
    draw_selected(rx + 14, sy + 12, cw - 28);  // (drawn again over its card: the card's height comes from the first pass)
    text(L"The game's own track map can't be hidden yet. Hiding the lamps also hides the ASM and oil lamps.", x, std::max(left_end, y) + 10, kCW, 34, F_SMALL, C_DIM,
         DT_LEFT | DT_WORDBREAK);
    return std::max(left_end, y) + 48;
}

// ---- Radar ------------------------------------------------------------------------------------------------------
float draw_radar_page(float x, float y) {
    const float lx = x, cx = x + 150, cw = 300, top = y, W = 380;  // W: the controls column, up to the preview
    label(lx, y, L"Show");
    seg(cx, y, W, L"hud_radar_show", {{L"Off", L"off"}, {L"Near cars", L"near"}, {L"Always", L"always"}}, L"always");
    y += 38;
    text(L"Near cars: it fades in when a car is inside the range, and out 2 s after the last one leaves. The radar also has to be ticked on HUD layout.", cx, y, W, 52, F_SMALL, C_DIM,
         DT_LEFT | DT_WORDBREAK);
    y += 58;
    // position presets, from hud.cpp's sizes; Automatic is the game's own place
    label(lx, y, L"Position");
    {
        const R d = default_rect(2);
        const float m = 24 * unit();
        struct P {
            const wchar_t* n;
            float px, py;
        };
        const P ps[5] = {{L"Bottom right", 1280 - m - d.w, 720 - m - d.h}, {L"Bottom left", m, 720 - m - d.h}, {L"Top right", 1280 - m - d.w, 720 * 0.08f},
                         {L"Top left", m, 720 * 0.30f}, {L"Bottom centre", 640 - d.w / 2, 720 - m - d.h}};
        const bool autop = pos(2, false) < 0 && pos(2, true) < 0;
        const float y0 = y;
        const float bw = W / 3;  // two rows of three
        rrect(cx, y, W, 68, 8, C_CTRL);
        for (int k = -1; k < 5; k++) {
            const float bx = cx + bw * ((k + 1) % 3), y = y0 + 34 * ((k + 1) / 3);
            const wchar_t* n = k < 0 ? L"Automatic" : ps[k].n;
            bool is = k < 0 ? autop : false;
            if (k >= 0 && !autop) {
                const R r = piece_rect(2);
                is = fabsf(r.x - std::max(0.0f, std::min(ps[k].px, 1280 - d.w))) < 13 && fabsf(r.y - std::max(0.0f, std::min(ps[k].py, 720 - d.h))) < 8;
            }
            if (is) rrect(bx + 2, y + 2, bw - 4, 30, 6, C_TEAL_D);
            else if (hot(bx, y, bw, 34)) rrect(bx + 2, y + 2, bw - 4, 30, 6, C_CTRL_HI);
            text(n, bx + 2, y, bw - 4, 34, F_SMALL, is ? rgb(201, 246, 238) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            const float px_ = k < 0 ? 0 : ps[k].px, py_ = k < 0 ? 0 : ps[k].py;
            hit(bx, y, bw, 34, [k, px_, py_] {
                if (k < 0) back_to_default(2);
                else set_pos(2, px_, py_);
                save_now();
                InvalidateRect(g_main, nullptr, FALSE);
            });
        }
    }
    y += 74;
    text(L"Automatic: on the right, a third of the way down. Dragging it on HUD layout sets Across and Down.", cx, y, W, 36, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    y += 42;
    {
        const R r = piece_rect(2);
        // Across and Down: written as soon as either is moved, the other from where the radar is now
        for (int k = 0; k < 2; k++) {
            label(lx, y, k ? L"Down" : L"Across");
            const int v = (int)((k ? r.y / 720 : r.x / 1280) * 100 + 0.5f);
            const float fx = cx + cw * v / 100.0f, cy = y + 17;
            rrect(cx, cy - 3, cw, 6, 3, C_CTRL_HI);
            rrect(cx, cy - 3, std::max(fx - cx, 6.0f), 6, 3, C_TEAL);
            circle(fx, cy, 8, C_TEXT);
            text(std::to_wstring(v) + L"%", cx + cw + 10, y, 90, 34, F_BODY, C_MUTED);
            if (g_layer >= g_top_layer) {
                Hit hh{cx - 8, y, cw + 16, 34, nullptr, nullptr};
                hh.drag = [cx, cw, k](float mx) {
                    const R now = piece_rect(2);
                    const float f = std::clamp((mx - cx) / cw, 0.f, 1.f);
                    set_pos(2, k ? now.x : f * 1280, k ? f * 720 : now.y);
                    InvalidateRect(g_main, nullptr, FALSE);
                };
                g_hits.push_back(std::move(hh));
            }
            y += 40;
        }
    }
    label(lx, y, L"Size");
    range(cx, y, cw, L"hud_radar_size", 25, 300, 5, 100, L"%");
    y += 40;
    label(lx, y, L"Range", L"at the start of a race");
    range(cx, y, cw, L"hud_radar_range", 5, 100, 5, 30, L" m");
    y += 40;
    label(lx, y, L"Zoom", L"in races");
    {
        static const int kZ[9] = {10, 15, 20, 30, 40, 50, 60, 80, 100};
        std::set<int> zs;
        const wstring v = get(L"hud_radar_zoom");
        for (size_t a = 0; a < v.size();) {
            const int n = _wtoi(v.c_str() + a);
            if (n >= 5) zs.insert(n);
            const size_t b = v.find(L',', a);
            if (b == wstring::npos) break;
            a = b + 1;
        }
        float zx = cx;
        for (int z : kZ) {
            const bool is = zs.count(z) != 0;
            const wstring t = std::to_wstring(z) + L" m";
            const float zw = 52;
            rrect(zx, y + 2, zw, 30, 15, is ? C_TEAL_D : rgb(14, 20, 26));
            rrect_line(zx, y + 2, zw, 30, 15, is ? C_TEAL : rgb(44, 56, 67));
            text(t, zx, y + 2, zw, 30, F_SMALL, is ? rgb(201, 246, 238) : C_MUTED, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            hit(zx, y, zw, 34, [z, zs]() mutable {
                if (zs.count(z)) zs.erase(z);
                else zs.insert(z);
                wstring out;
                for (int q : zs) out += (out.empty() ? L"" : L",") + std::to_wstring(q);
                set_value(L"hud_radar_zoom", out.empty() ? L"off" : out);
            });
            zx += zw + 6;
        }
    }
    y += 40;
    text(L"The zoom button steps through the ranges picked here, then back to the range. None picked: no zoom. R on the keyboard zooms.", cx, y, W, 52, F_SMALL, C_DIM,
         DT_LEFT | DT_WORDBREAK);
    y += 58;
    label(lx, y, L"Zoom button", L"on a wheel");
    capture_control(cx, y, 250, L"mfd_zoom");
    y += 44;
    label(lx, y, L"Distances");
    seg(cx, y, W, L"hud_radar_labels", {{L"Off", L"0"}, {L"Metres on the rings", L"1"}}, L"0");
    y += 42;
    label(lx, y, L"Shape");
    seg(cx, y, 220, L"hud_radar_square", {{L"Round", L"0"}, {L"Square", L"1"}}, L"0");
    y += 42;
    label(lx, y, L"Car opacity");
    range(cx, y, cw, L"hud_radar_cars", 20, 100, 5, 100, L"%");
    y += 40;
    label(lx, y, L"Background", L"opacity");
    range(cx, y, cw, L"hud_radar_bg", 0, 100, 5, 80, L"%");
    y += 44;
    // colour swatches, the mock-up's palette with the default gold
    static const wchar_t* const kPal[12] = {L"ffffff", L"f2b33d", L"f7d64a", L"f08a3c", L"e5484d", L"f25bd0", L"a77bf3", L"4a8df5", L"6fd6f5", L"3ecf8e", L"9aa5af", L"000000"};
    static const wchar_t* const kColLabel[5] = {L"Your car", L"Other cars", L"Close", L"Alongside", L"Background"};
    static const wchar_t* const kColSub[5] = {L"", L"", L"under 12 m", L"next to you", L""};
    const auto cols = radar_cols();
    for (int c = 0; c < 5; c++) {
        label(lx, y, kColLabel[c], kColSub[c]);
        float sx = cx;
        if (c == 1) {  // auto: each car its own colour, as on the map and tower
            const bool is = cols[1] == L"auto";
            rrect(sx, y + 2, 46, 30, 6, is ? C_TEAL_D : rgb(14, 20, 26));
            rrect_line(sx, y + 2, 46, 30, 6, is ? rgb(255, 255, 255) : rgb(44, 56, 67), is ? 2.0f : 1.0f);
            text(L"Auto", sx, y + 2, 46, 30, F_SMALL, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            hit(sx, y, 46, 34, [] { set_radar_col(1, L"auto"); });
            sx += 52;
        }
        for (const wchar_t* p : kPal) {
            if (c == 1 && !wcscmp(p, L"000000")) continue;  // the game reads 0 for other cars as "auto"
            const bool is = _wcsicmp(cols[c].c_str(), p) == 0;
            rrect(sx, y + 2, 28, 28, 6, cref((unsigned)wcstoul(p, nullptr, 16)));
            rrect_line(sx, y + 2, 28, 28, 6, is ? rgb(255, 255, 255) : rgb(60, 66, 72), is ? 2.5f : 1.0f);
            const wstring v = p;
            hit(sx, y, 28, 34, [c, v] { set_radar_col(c, v); });
            sx += 32;
        }
        y += 40;
    }
    y += 6;
    // preview on the right, with the reset button
    const float px_ = x + 545, pw = kCW - 545;
    text(L"Preview", px_, top, pw, 20, F_SMALL, C_MUTED);
    rrect(px_, top + 24, pw, pw, 12, C_CARD);
    if (get(L"hud_radar_show") != L"off") draw_radar(px_ + 12, top + 36, pw - 24);
    else text(L"Off", px_, top + 24, pw, pw, F_BODY, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    text(L"Two cars ahead, one alongside on your left and one behind.", px_, top + pw + 30, pw, 70, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    button(L"Reset radar to defaults", px_, top + pw + 104, pw, 36, [] {
        for (const wchar_t* k : {L"hud_radar_show", L"hud_radar_range", L"hud_radar_zoom", L"hud_radar_labels", L"hud_radar_square", L"hud_radar_size", L"hud_radar_cars",
                                 L"hud_radar_bg", L"hud_radar_colours", L"hud_radar_x", L"hud_radar_y"})
            g_cfg.erase(k);
        save_now();
        InvalidateRect(g_main, nullptr, FALSE);
    });
    return y;
}

// ---- Second display ---------------------------------------------------------------------------------------------
// hud2 on, the monitor (hud2_monitor: its Windows name), which pieces go there (hud2_pieces) and where (hud2_<id>_x/_y
// in % of that monitor, hud2_<id>_size %). The game draws them there in a borderless black window that never takes the
// focus (runtime/core/hud.cpp, namespace d2), at its own size unit: the monitor's height / 720 x 1.25.
namespace two {
int g_sel = 0;
float g_x, g_y, g_ms = 1, g_W = 1280;  // where draw() last put the monitor's picture, and its width in HUD units
struct Mon {
    RECT r;
    bool primary;
    wstring name;
};
std::vector<Mon> monitors() {
    std::vector<Mon> v;
    EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(m, &mi)) ((std::vector<Mon>*)p)->push_back({mi.rcMonitor, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0, mi.szDevice});
        return TRUE;
    }, (LPARAM)&v);
    return v;
}
// the monitor the game will use, as d2::pick() chooses it (-1 none)
int chosen(const std::vector<Mon>& mons) {
    const wstring want = get(L"hud2_monitor");
    for (size_t i = 0; i < mons.size(); i++)
        if (!want.empty() && _wcsicmp(mons[i].name.c_str(), want.c_str()) == 0) return (int)i;
    const int k = _wtoi(want.c_str());
    if (k >= 1 && k <= (int)mons.size()) return k - 1;
    if (want.empty())
        for (size_t i = 0; i < mons.size(); i++)
            if (!mons[i].primary) return (int)i;
    return -1;
}
unsigned pieces() {
    unsigned b = 0;
    const wstring v = get(L"hud2_pieces");
    size_t a = 0;
    while (a <= v.size()) {
        size_t e = v.find(L',', a);
        if (e == wstring::npos) e = v.size();
        const wstring w = v.substr(a, e - a);
        for (int i = 0; i < 11; i++)
            if (w == kPieces[i].id) b |= 1u << i;
        a = e + 1;
    }
    return b;
}
void set_pieces(unsigned b) {
    wstring v;
    for (int i = 0; i < 11; i++)
        if (b >> i & 1) v += (v.empty() ? L"" : L",") + wstring(kPieces[i].id);
    if (v.empty()) g_cfg.erase(L"hud2_pieces");
    else g_cfg[L"hud2_pieces"] = v;
}
wstring key(int i, const wchar_t* what) { return wstring(L"hud2_") + kPieces[i].id + L"_" + what; }
// A piece's box on that monitor, in its units (720 high, W wide): the main screen's size times hud2_<id>_size.
R box(int i, float W) {
    const R d = default_rect(i);
    const int s2 = num(L"hud2_scale", 0);
    const float k = num(key(i, L"size").c_str(), 100) / 100.0f * (1.25f * (s2 > 0 ? s2 / 2.0f : 1.0f)) / unit();
    R r{0, 0, d.w * k, d.h * k};
    const float px = numf(key(i, L"x"), -1), py = numf(key(i, L"y"), -1);
    r.x = px >= 0 ? px * W / 100 : d.x * W / 1280;
    r.y = py >= 0 ? py * 720 / 100 : d.y;
    r.x = std::max(0.0f, std::min(r.x, W - r.w));
    r.y = std::max(0.0f, std::min(r.y, 720 - r.h));
    return r;
}
void set_box_pos(int i, float x, float y, float W) {
    const R r = box(i, W);
    x = std::max(0.0f, std::min(x, W - r.w));
    y = std::max(0.0f, std::min(y, 720 - r.h));
    g_cfg[key(i, L"x")] = pct(x * 100 / W);
    g_cfg[key(i, L"y")] = pct(y * 100 / 720);
}
// a piece just moved there: the first free place, left to right, top to bottom
void first_place(int i, float W) {
    if (numf(key(i, L"x"), -1) >= 0 && numf(key(i, L"y"), -1) >= 0) return;
    const unsigned b = pieces();
    const R me = box(i, W);
    for (float y = 720 * 0.03f; y + me.h <= 720; y += 720 * 0.04f)
        for (float x = W * 0.02f; x + me.w <= W; x += W * 0.02f) {
            bool free = true;
            for (int j = 0; j < 11 && free; j++) {
                if (j == i || !(b >> j & 1)) continue;
                const R o = box(j, W);
                free = x + me.w + 12 <= o.x || o.x + o.w + 12 <= x || y + me.h + 12 <= o.y || o.y + o.h + 12 <= y;
            }
            if (free) return set_box_pos(i, x, y, W);
        }
    set_box_pos(i, W * 0.02f, 720 * 0.03f, W);
}

float draw(float x, float y) {
    if (!has_cap("hud2_pieces")) {
        text(L"This GT6.exe can't show the HUD on a second display. Update the game build to use this tab.", x, y, kCW, 34, F_BODY, C_MUTED);
        return y + 44;
    }
    const std::vector<Mon> mons = monitors();
    const int ch = chosen(mons);
    const float mw = ch >= 0 ? (float)(mons[ch].r.right - mons[ch].r.left) : 1920, mh = ch >= 0 ? (float)(mons[ch].r.bottom - mons[ch].r.top) : 1080;
    const float W = 720 * mw / mh;  // the monitor in its HUD units
    const bool use = on(L"hud2");
    const unsigned b = pieces();

    // on / off, and the monitor
    const float top = y, card_h = 34 + 40 + 30 * (mons.size() + 1) + 12;
    rrect(x, y, kCW, card_h, 12, C_CARD);
    draw_section(L"Second display", x + 14, y + 10);
    tick(x + 6, y + 34, kCW - 12, use, L"Show HUD pieces on another monitor (a black window there that never takes the focus)", false,
         [use] { set_value(L"hud2", use ? L"0" : L"1"); }, [use] { set_value(L"hud2", use ? L"0" : L"1"); });
    float ly = y + 74;
    {
        const bool cur = get(L"hud2_monitor").empty();
        tick(x + 6, ly, kCW - 12, cur, L"Automatic: the first monitor that isn't the main one", false, [] {
            g_cfg.erase(L"hud2_monitor");
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        }, [] {
            g_cfg.erase(L"hud2_monitor");
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
        ly += 30;
    }
    for (size_t i = 0; i < mons.size(); i++) {
        const Mon& m = mons[i];
        wchar_t s[160];
        swprintf(s, 160, L"%d   %ld x %ld   at %ld, %ld   %ls%ls%ls", (int)i + 1, m.r.right - m.r.left, m.r.bottom - m.r.top, m.r.left, m.r.top, m.name.c_str(),
                 m.primary ? L"   (main display)" : L"", (int)i == ch && get(L"hud2_monitor").empty() ? L"   <- automatic picks this" : L"");
        const wstring name = m.name;
        const bool cur = _wcsicmp(get(L"hud2_monitor").c_str(), name.c_str()) == 0 || _wtoi(get(L"hud2_monitor").c_str()) == (int)i + 1;
        tick(x + 6, ly, kCW - 12, cur, s, false, [name] { set_value(L"hud2_monitor", name); }, [name] { set_value(L"hud2_monitor", name); });
        ly += 30;
    }
    y = top + card_h + 10;
    if (ch < 0) {
        text(mons.size() < 2 ? L"Windows sees only one monitor now. With no second monitor the pieces stay on the main screen."
                             : L"The chosen monitor isn't connected now. The pieces stay on the main screen until it is.",
             x, y, kCW, 34, F_SMALL, C_AMBER, DT_LEFT | DT_WORDBREAK);
        y += 40;
    } else if (mons[ch].primary) {
        text(L"That's the main display: the window would cover the game.", x, y, kCW, 34, F_SMALL, C_AMBER, DT_LEFT | DT_WORDBREAK);
        y += 40;
    }

    // which pieces go there
    const float pt = y;
    rrect(x, y, kCW, 34 + 30 * 5 + 30, 12, C_CARD);
    draw_section(L"On the second display (ticked pieces move off the main screen)", x + 14, y + 10);
    const float cw = (kCW - 24) / 2;
    for (int i = 0; i < 11; i++) {
        const float tx = x + 6 + (i % 2) * (cw + 12), ty = y + 34 + (i / 2) * 30;
        const bool in = b >> i & 1;
        wstring label = kPieces[i].name;
        if (in && !on(kPieces[i].on)) label += L"  (off: tick it on HUD layout)";
        tick(tx, ty, cw, in, label, g_sel == i && in, [i, in, b, W] {
            set_pieces(in ? b & ~(1u << i) : b | 1u << i);
            if (!in) {
                g_cfg[kPieces[i].on] = L"1";  // (moving a piece there also turns it on)
                first_place(i, W);
                g_sel = i;
            }
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        }, [i] {
            g_sel = i;
            InvalidateRect(g_main, nullptr, FALSE);
        });
    }
    y = pt + 34 + 30 * 5 + 30 + 10;

    // the monitor, with its pieces to drag
    float sw = kCW, sh = kCW * mh / mw;
    if (sh > 440) sh = 440, sw = sh * mw / mh;
    const float sx = x, sy = y, s = sh / 720;
    g_x = sx, g_y = sy, g_ms = s, g_W = W;  // (for the mouse wheel)
    fill(sx, sy, sw, sh, rgb(0, 0, 0));
    rrect_line(sx, sy, sw, sh, 4, rgb(44, 56, 67));
    if (!b) text(L"Tick pieces above to put them here.", sx, sy, sw, sh, F_BODY, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    for (int i = 0; i < 11; i++) {
        if (!(b >> i & 1)) continue;
        const R r = box(i, W);
        const float bx = sx + r.x * s, by = sy + r.y * s, bw = r.w * s, bh = r.h * s;
        draw_piece(i, bx, by, bw, bh, s * 720 / 720.0f);
        const bool sel = g_sel == i, ho = hot(bx, by, bw, bh);
        if (sel || ho) {
            rrect_line(bx - 1, by - 1, bw + 2, bh + 2, 4, C_TEAL, 2);
            const float tw = 9 + 7 * wcslen(kPieces[i].name);
            rrect(bx, std::max(sy, by - 17), tw, 15, 3, C_TEAL);
            text(kPieces[i].name, bx + 4, std::max(sy, by - 17), tw - 6, 15, F_SMALL, rgb(5, 33, 30));
        }
        if (g_layer >= g_top_layer) {
            Hit hh{bx, by, bw, bh, nullptr, nullptr};
            hh.drag = [i, sx, sy, s, r, W, first = true, gx = 0.0f, gy = 0.0f](float mx) mutable {
                const float px_ = (mx - sx) / s, py_ = (g_my - sy) / s;
                if (first) {
                    first = false;
                    gx = px_ - r.x;
                    gy = py_ - r.y;
                    g_sel = i;
                    InvalidateRect(g_main, nullptr, FALSE);
                    return;
                }
                set_box_pos(i, px_ - gx, py_ - gy, W);
                InvalidateRect(g_main, nullptr, FALSE);
            };
            g_hits.push_back(std::move(hh));
        }
    }
    y = sy + sh + 8;
    text(L"Drag a box to move it; the mouse wheel over a box resizes it. The boxes are drawn at the size the game will use on that monitor.", x, y, kCW, 20, F_SMALL, C_MUTED);
    y += 28;
    if (b >> g_sel & 1) {
        const R r = box(g_sel, W);
        text(kPieces[g_sel].name, x, y, kCW, 26, F_VALUE, C_TEAL);
        y += 30;
        wchar_t t[96];
        swprintf(t, 96, L"Across %d%%, down %d%% of that monitor.", (int)(r.x * 100 / W + 0.5f), (int)(r.y * 100 / 720 + 0.5f));
        text(t, x, y, kCW, 20, F_SMALL, C_MUTED);
        y += 26;
        text(L"Size", x, y, 80, 34, F_BODY, C_MUTED);
        range(x + 80, y, 300, key(g_sel, L"size"), 25, 400, 5, 100, L"%");
        y += 42;
        text(L"The look, opacity and what each piece shows are set on HUD layout and apply on both screens.", x, y, kCW, 20, F_SMALL, C_DIM);
        y += 26;
    }
    return y + 10;
}
}  // namespace two

// ---- Phone tab: the phone dashboard's settings and QR code, and the phone screen's layout editor ---------------------
// The editor (launcher/phone_studio.inc) is a page from the launcher's small web server (editor_host.inc, this PC only)
// in a WebView2 view of its own: the phone's real page with sample data in a phone-shaped frame, and a panel to tick
// gauges on and off, manage pages and pick the background. It edits phone-layout.json next to GT6.exe, the file the
// game's phone server reads, so a phone with the dashboard open picks a change up within seconds.
namespace phone {
bool g_failed, g_reload;        // WebView2 or the server isn't there; load the page again
float g_vx, g_vy, g_vw, g_vh;   // the editor's place this paint, in layout units (g_vw 0: not on screen)
std::mutex g_file_mtx;
wstring g_file;
const wchar_t* const kUrl = L"http://127.0.0.1:8088/phone/studio";
void view_failed() {
    g_failed = true;
    InvalidateRect(g_main, nullptr, FALSE);
}
bool host() {
    static bool set;
    if (!set) {
        set = true;
        edhost::g_phone_layout = [] {
            std::lock_guard<std::mutex> lk(g_file_mtx);
            return g_file;
        };
    }
    return edhost::start(editor_dir(), server_dir(), server_port());
}
// After each paint: puts the editor where the tab left room for it, or hides it.
void place() {
    {
        std::lock_guard<std::mutex> lk(g_file_mtx);
        g_file = folder_of(g_cfg[L"gt6_exe"]) + L"\\phone-layout.json";
    }
    const bool want = g_page == P_HUD && g_tab == 4 && g_vw > 0 && !g_confirm.open && !g_dd.open && !g_failed;
    const RECT r = {(LONG)(g_ox + g_vx * g_s), (LONG)(g_oy + g_vy * g_s), (LONG)(g_ox + (g_vx + g_vw) * g_s), (LONG)(g_oy + (g_vy + g_vh) * g_s)};
    if (want) {
        const bool had = wv::g_phone.ctl != nullptr;
        if (!host() || !wv::open(wv::g_phone, g_main, r, kUrl, view_failed)) {
            g_failed = true;
            InvalidateRect(g_main, nullptr, FALSE);
        } else if (had && g_reload) {
            wv::reload(wv::g_phone);
        }
        g_reload = false;
        wv::move(wv::g_phone, r);
    }
    wv::show(wv::g_phone, want);
}
void open_in_browser() {
    if (host()) ShellExecuteW(g_main, L"open", kUrl, nullptr, nullptr, SW_SHOWNORMAL);
}
float draw(float x, float y) {
    y = draw_options(P_HUD_PHONE, x, y);
    y += 12;
    draw_section(L"Phone screen layout", x, y);
    button(L"Open in browser", x + kCW - 150, y - 8, 150, 30, [] { open_in_browser(); });
    y += 30;
    const float h = std::clamp(kH - 70, 420.f, 780.f);  // (scrolled down, the whole editor fits the window)
    if (g_failed) {
        rrect(x, y, kCW, 120, 10, C_CARD);
        text(L"The layout editor needs Microsoft Edge WebView2, which comes with Windows 10 and 11. Open in browser shows the same editor.",
             x + 16, y, kCW - 32, 120, F_BODY, C_MUTED, DT_CENTER | DT_VCENTER | DT_WORDBREAK);
        return y + 120;
    }
    rrect(x, y, kCW, h, 10, C_BG);
    g_vx = x, g_vy = y, g_vw = kCW, g_vh = h;
    return y + h;
}
}  // namespace phone

// ---- the page -----------------------------------------------------------------------------------------------------
void draw(float x, float y) {
    phone::g_vw = 0;
    y = draw_page_title(P_HUD, x, y);
    static const wchar_t* const names[5] = {L"Displays", L"HUD layout", L"Radar", L"Second display", L"Phone"};
    const float sw = 720, sh = 34, bw = sw / 5;
    rrect(x, y, sw, sh, 8, C_CTRL);
    for (int i = 0; i < 5; i++) {
        const float bx = x + bw * i;
        const bool cur = g_tab == i;
        if (cur) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_ACCENT);
        else if (hot(bx, y, bw, sh)) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_CTRL_HI);
        text(names[i], bx, y, bw, sh, cur ? F_BTN : F_BODY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (!cur)
            hit(bx, y, bw, sh, [i] {
                g_tab = i;
                if (i == 4) phone::g_reload = true;  // (it may have been changed on the phone meanwhile)
                g_scroll[P_HUD] = 0;
                g_dd.open = false;
                InvalidateRect(g_main, nullptr, FALSE);
            });
    }
    y += sh + 18;
    float end;
    if (g_tab == 4) {
        end = phone::draw(x, y);
    } else if (g_tab == 0 || !has_cap("hud_radar_show")) {
        if (g_tab != 0) {
            text(L"This GT6.exe has no race HUD overlay. Update the game build to use these tabs.", x, y, kCW, 34, F_BODY, C_MUTED);
            y += 44;
        }
        end = draw_options(P_HUD, x, y);
    } else if (g_tab == 1) {
        end = draw_layout(x, y);
    } else if (g_tab == 3) {
        end = two::draw(x, y);
    } else {
        end = draw_radar_page(x, y);
    }
    g_page_h[P_HUD] = end + 24 + g_scroll[P_HUD];
}

int size_step(const wstring& key, int delta, int lo, int hi);
// Arrow keys move the picked box a pixel (Shift: 10), + and - resize it. True when the key was used.
bool key(WPARAM k) {
    if (g_page != P_HUD || g_tab != 1 || g_dd.open || g_confirm.open || !has_cap("hud_radar_show") || !on(kPieces[g_sel].on) ||
        (g_sel == 2 && get(L"hud_radar_show") == L"off"))
        return false;
    const R r = piece_rect(g_sel);
    const float step = GetKeyState(VK_SHIFT) < 0 ? 10 : 1;  // pixels of a 1280x720 picture
    float dx = 0, dy = 0;
    if (k == VK_LEFT) dx = -step;
    else if (k == VK_RIGHT) dx = step;
    else if (k == VK_UP) dy = -step;
    else if (k == VK_DOWN) dy = step;
    else if (k == VK_OEM_PLUS || k == VK_ADD || k == VK_OEM_MINUS || k == VK_SUBTRACT) {
        const int d = (k == VK_OEM_PLUS || k == VK_ADD) ? 120 : -120;
        size_step(g_sel == 2 ? wstring(L"hud_radar_size") : L"hud_" + wstring(kPieces[g_sel].id) + L"_size", d, 25, 300);
        save_now();
        InvalidateRect(g_main, nullptr, FALSE);
        return true;
    } else return false;
    set_pos(g_sel, r.x + dx, r.y + dy);
    save_now();
    InvalidateRect(g_main, nullptr, FALSE);
    return true;
}
// The mouse wheel over a piece's box makes it bigger or smaller, 5% a notch: hud_<piece>_size (the radar's
// hud_radar_size), or on Second display hud2_<piece>_size. The top left stays where it is. True when it was used.
int size_step(const wstring& key, int delta, int lo, int hi) {
    const int notches = delta / 120 ? delta / 120 : (delta > 0 ? 1 : -1);  // (fine-scrolling mice send less than 120)
    const int v = std::clamp(num(key.c_str(), 100) + 5 * notches, lo, hi);
    g_cfg[key] = std::to_wstring(v);
    return v;
}
bool wheel(int delta, float mx, float my) {
    if (g_page != P_HUD || g_dd.open || g_confirm.open || !has_cap("hud_radar_show")) return false;
    auto inside = [&](float bx, float by, float bw, float bh) { return mx >= bx && mx <= bx + bw && my >= by && my <= by + bh; };
    if (g_tab == 1) {
        const float x = g_stage_x, y = g_stage_y, s = g_stage_s;
        const bool real = live::g_pic != nullptr;
        for (int i = 10; i >= 0; i--) {  // (the last drawn is on top)
            if (!on(kPieces[i].on) || (i == 2 && get(L"hud_radar_show") == L"off")) continue;
            if (on(L"hud2") && (two::pieces() >> i & 1)) continue;
            if (real && !live::g_have[i]) continue;
            const R r = real ? live::g_at[i] : piece_rect(i);
            if (!inside(x + r.x * s, y + r.y * s, r.w * s, r.h * s)) continue;
            g_sel = i;
            if (i == 2) size_step(L"hud_radar_size", delta, 25, 300);
            else size_step(L"hud_" + wstring(kPieces[i].id) + L"_size", delta, 25, 300);
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
            return true;
        }
        return false;
    }
    if (g_tab == 3 && on(L"hud2")) {
        const unsigned b = two::pieces();
        for (int i = 10; i >= 0; i--) {
            if (!(b >> i & 1)) continue;
            const R r = two::box(i, two::g_W);
            const float s = two::g_ms;
            if (!inside(two::g_x + r.x * s, two::g_y + r.y * s, r.w * s, r.h * s)) continue;
            two::g_sel = i;
            size_step(two::key(i, L"size"), delta, 25, 400);
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
            return true;
        }
    }
    return false;
}
}  // namespace hudp
