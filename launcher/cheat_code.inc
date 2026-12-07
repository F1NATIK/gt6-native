// Cheat code (6 Dec, Kyle): every cheat except "Any first car" (and, in main, the "Login bonus" switch, a feature rather than a cheat) starts locked. Entering the Konami code on the Cheats
// page unlocks them all: Up Up Down Down Left Right Left Right B A, on a controller (d-pad; B = the right face button,
// Circle / B; A = the bottom one, Cross / A) or on the keyboard (arrow keys, B, A). A wrong press starts again. The
// unlock is kept in the launcher's ini (cheats_unlocked=1); "Lock all again" locks them. A cheat that is already on
// stays on while locked (it can be turned off, not on again), so nobody's cheat is switched off behind their back.
// The lock is the launcher's only: GT6.exe reads the cheat_* keys as before. Included by cheats_cards.inc.

namespace cheatcode {

enum Btn { B_UP, B_DOWN, B_LEFT, B_RIGHT, B_B, B_A, B_OTHER };
const Btn kCode[] = {B_UP, B_UP, B_DOWN, B_DOWN, B_LEFT, B_RIGHT, B_LEFT, B_RIGHT, B_B, B_A};
const int kLen = 10;
const UINT_PTR TIMER_PAD = 11;  // (the launcher's other timers are 1..4 and 9; main's Daily Spin wheel uses 10)
const DWORD kAnimMs = 1900, kWrongMs = 700;

int g_n;             // presses right so far
int g_wrong_n = -1;  // while the red flash shows: how many were right before the wrong press
Btn g_wrong_btn = B_OTHER;
DWORD g_wrong_at, g_anim_at;
bool g_timer;
WORD g_pad_prev = 0xffff;  // buttons already down when polling starts don't count

bool unlocked() { return cfg_int(L"cheats_unlocked") != 0; }
bool always_open(const wchar_t* key) { return !wcscmp(key, L"cheat_any_first_car") || !wcscmp(key, L"login_bonus"); }
bool is_locked(const Opt& o) { return !unlocked() && !always_open(o.key) && !cheats_cards::is_on(o); }
bool animating() { return g_anim_at && GetTickCount() - g_anim_at < kAnimMs; }
float anim_t() { return animating() ? (GetTickCount() - g_anim_at) / (float)kAnimMs : 1.f; }
bool flashing() { return g_wrong_n >= 0 && GetTickCount() - g_wrong_at < kWrongMs; }

// ---- sound: made here, no files (notes in Hz and ms) ----
void play_notes(std::initializer_list<std::pair<float, int>> notes, float vol) {
    static std::vector<char> buf;  // PlaySound reads it while it plays
    PlaySoundW(nullptr, nullptr, 0);  // stop the one playing before buf changes
    const int rate = 22050;
    std::vector<short> s;
    for (auto [f, ms] : notes) {
        const int n = rate * ms / 1000;
        for (int i = 0; i < n; i++) {
            const float t = (float)i / rate, env = std::min(1.f, i / 80.f) * std::exp(-3.f * i / n);
            const float v = std::sin(6.2831853f * f * t) + 0.3f * std::sin(6.2831853f * 2 * f * t);
            s.push_back((short)(v / 1.3f * env * vol * 32767));
        }
    }
    const DWORD data = (DWORD)s.size() * 2;
    buf.assign(44 + data, 0);
    char* p = buf.data();
    auto u32 = [&](size_t o, DWORD v) { memcpy(p + o, &v, 4); };
    auto u16 = [&](size_t o, WORD v) { memcpy(p + o, &v, 2); };
    memcpy(p, "RIFF", 4), u32(4, 36 + data), memcpy(p + 8, "WAVEfmt ", 8), u32(16, 16), u16(20, 1), u16(22, 1);
    u32(24, rate), u32(28, rate * 2), u16(32, 2), u16(34, 16), memcpy(p + 36, "data", 4), u32(40, data);
    memcpy(p + 44, s.data(), data);
    PlaySoundW((LPCWSTR)buf.data(), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

void ensure_timer() {
    if (!g_timer) SetTimer(g_main, TIMER_PAD, 30, nullptr), g_timer = true;
}

void press(Btn b) {
    if (unlocked() || animating()) return;
    if (b == kCode[g_n]) {
        if (++g_n == kLen) {
            g_n = 0;
            g_wrong_n = -1;
            g_anim_at = GetTickCount();
            set_value(L"cheats_unlocked", L"1");
            play_notes({{523.25f, 90}, {659.25f, 90}, {783.99f, 90}, {1046.5f, 150}, {783.99f, 80}, {1046.5f, 480}}, 0.3f);
        } else {
            play_notes({{440.f * std::pow(2.f, g_n / 6.f), 60}}, 0.18f);  // a little higher each right press
        }
    } else {
        g_wrong_n = g_n, g_wrong_btn = b, g_wrong_at = GetTickCount();
        g_n = b == B_UP ? (g_n == 2 ? 2 : 1) : 0;  // an Up can already be the start of the code
        play_notes({{196.f, 90}, {147.f, 170}}, 0.25f);
    }
    ensure_timer();
    InvalidateRect(g_main, nullptr, FALSE);
}

// WM_KEYDOWN on the Cheats page: arrows, B and A while locked. True when the key was used.
bool key(WPARAM wp, LPARAM lp) {
    if (unlocked() || g_page != P_CHEATS) return false;
    const Btn b = wp == VK_UP ? B_UP : wp == VK_DOWN ? B_DOWN : wp == VK_LEFT ? B_LEFT : wp == VK_RIGHT ? B_RIGHT : wp == 'B' ? B_B : wp == 'A' ? B_A : B_OTHER;
    if (b == B_OTHER) return false;
    if (!(lp & (1 << 30))) press(b);  // (a held key's repeats don't count)
    return true;
}

// The first XInput controller (loaded here: controls.inc, which has the same, comes later in the build)
struct XS {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
WORD pad_buttons() {
    typedef DWORD(WINAPI * Fn)(DWORD, XS*);
    static const Fn fn = []() -> Fn {
        for (const wchar_t* d : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
            if (HMODULE h = LoadLibraryW(d))
                if (FARPROC p = GetProcAddress(h, "XInputGetState")) return (Fn)(void*)p;
        return nullptr;
    }();
    XS xs{};
    if (fn)
        for (DWORD i = 0; i < 4; i++)
            if (fn(i, &xs) == 0) return xs.buttons;
    return 0;
}

// TIMER_PAD: reads the controller while the locked Cheats page is in front, and drives the animations
void tick() {
    const bool on_page = g_page == P_CHEATS;
    if (on_page && !unlocked() && !animating() && GetForegroundWindow() == g_main && !g_dd.open && !g_confirm.open) {
        const WORD now = pad_buttons(), down = now & ~g_pad_prev;
        g_pad_prev = now;
        static const std::pair<WORD, Btn> map[] = {{0x0001, B_UP},    {0x0002, B_DOWN},  {0x0004, B_LEFT},  {0x0008, B_RIGHT},
                                                   {0x2000, B_B},     {0x1000, B_A},     {0x4000, B_OTHER}, {0x8000, B_OTHER},
                                                   {0x0100, B_OTHER}, {0x0200, B_OTHER}, {0x0010, B_OTHER}, {0x0020, B_OTHER}};
        for (auto& [bit, b] : map)
            if (down & bit) press(b);
    } else {
        g_pad_prev = 0xffff;
    }
    if (!on_page) g_n = 0;
    bool repaint = false;
    if (g_anim_at) repaint = true, g_anim_at = animating() ? g_anim_at : 0;
    if (g_wrong_n >= 0) repaint = true, g_wrong_n = flashing() ? g_wrong_n : -1;
    if (repaint) InvalidateRect(g_main, nullptr, FALSE);
    if (!on_page || (unlocked() && !g_anim_at)) KillTimer(g_main, TIMER_PAD), g_timer = false;
}

// ---- drawing ----
void padlock(float x, float y, float s, COLORREF c, bool open = false) {
    const float bw = s * 0.64f, bh = s * 0.46f, bx = x + (s - bw) / 2, by = y + s * 0.44f;
    const float sw = s * 0.4f, sx = x + (s - sw) / 2, lift = open ? s * 0.16f : 0;
    rrect_line(sx, y + s * 0.1f - lift, sw, s * 0.56f, sw / 2, c, std::max(1.5f, s * 0.08f));
    rrect(bx, by, bw, bh, s * 0.08f, c);
    rrect(x + s / 2 - s * 0.04f, by + bh * 0.28f, s * 0.08f, bh * 0.42f, s * 0.04f, C_BG);  // keyhole
}
void button_tile(float x, float y, float s, Btn b, COLORREF edge, bool lit) {
    const bool face = b == B_A || b == B_B;
    const float r = face ? s / 2 : 8;
    rrect(x, y, s, s, r, lit ? g4::C_TEAL_BG : C_CTRL);
    if (edge) rrect_line(x + 0.5f, y + 0.5f, s - 1, s - 1, r, edge, 1.5f);
    if (b == B_OTHER) return text(L"?", x, y, s, s, F_BODY_B, C_ACCENT_HI, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    if (face) return text(b == B_A ? L"A" : L"B", x, y, s, s, F_BODY_B, b == B_A ? rgb(84, 210, 128) : rgb(240, 90, 90), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    const float cx = x + s / 2, cy = y + s / 2, r2 = s * 0.27f, hh = s * 0.17f;
    const float dx = b == B_LEFT ? -1.f : b == B_RIGHT ? 1.f : 0.f, dy = b == B_UP ? -1.f : b == B_DOWN ? 1.f : 0.f;
    const COLORREF ac = lit ? g4::C_TEAL_HI : C_TEXT;
    const float tx = cx + dx * r2, ty = cy + dy * r2;
    line(cx - dx * r2, cy - dy * r2, tx, ty, ac, 2.2f);
    line(tx, ty, tx - dx * hh - dy * hh, ty - dy * hh + dx * hh, ac, 2.2f);
    line(tx, ty, tx - dx * hh + dy * hh, ty - dy * hh - dx * hh, ac, 2.2f);
}

// The card at the top of the Cheats page while locked (and during the unlock animation). Returns the height used.
float draw_banner(float x, float y, float w) {
    ensure_timer();
    const float h = 116, s = 30, gap = 6, tx = x + 82, ty = y + 76;
    if (animating()) {
        const float t = anim_t();
        rrect(x, y, w, h, 14, g4::C_TEAL_BG);
        const float pulse = 0.5f + 0.5f * std::cos(t * 6.2831853f * 3);
        rrect_line(x + 0.5f, y + 0.5f, w - 1, h - 1, 14, g4::C_TEAL_HI, 1.5f + 3.f * pulse * (1 - t));
        {  // a light sweeping across
            g4::Clip clip(x, y, w, h);
            const float sx = x - 140 + (w + 280) * std::min(1.f, t * 1.5f);
            for (int k = 0; k < 6; k++) fill(sx - 60 + k * 20, y, 20, h, rgb(255, 255, 255), (BYTE)((k == 2 || k == 3 ? 40 : 18) * (1 - t)));
        }
        const float pop = std::min(1.f, t * 4);
        padlock(x + 22, y + 18 - 6 * std::sin(pop * 3.14159f), 44, g4::C_TEAL_HI, true);
        text(L"CHEATS UNLOCKED", x + 82, y + 10, w - 100, 36, F_H1, g4::C_TEAL_HI);
        text(L"Every cheat can be turned on now. They stay unlocked.", x + 82, y + 44, w - 100, 22, F_BODY, C_TEXT);
        for (int i = 0; i < kLen; i++) {
            const float k = std::clamp(t * 2.2f - i * 0.07f, 0.f, 1.f), yo = -8 * std::sin(k * 3.14159f);
            button_tile(tx + i * (s + gap), ty + yo, s, kCode[i], g4::C_TEAL_HI, true);
        }
        return h + 12;
    }
    const float hl = h + 22;  // locked: room for the hint caption under the tiles
    rrect(x, y, w, hl, 14, C_CARD);
    padlock(x + 22, y + 18, 44, C_AMBER);
    text(L"Cheats are locked", x + 82, y + 10, w - 100, 28, F_VALUE, C_TEXT);
    text(L"Enter the cheat code here: on a controller with the d-pad and face buttons, or on the keyboard with the arrow keys and letters. "
         L"A wrong button starts again. Any first car and Login bonus are always open.",
         x + 82, y + 38, w - 100, 34, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
    const bool fl = flashing();
    const float shake = fl ? 4 * std::sin((GetTickCount() - g_wrong_at) / 18.f) * (1 - (GetTickCount() - g_wrong_at) / (float)kWrongMs) : 0;
    for (int i = 0; i < kLen; i++) {
        const float bx = tx + i * (s + gap) + shake;
        if (fl && i < g_wrong_n) button_tile(bx, ty, s, kCode[i], C_ACCENT, false);
        else if (fl && i == g_wrong_n) button_tile(bx, ty, s, g_wrong_btn, C_ACCENT, false);
        else if (!fl && i < g_n) button_tile(bx, ty, s, kCode[i], g4::C_TEAL, true);
        else rrect(bx, ty, s, s, 8, C_CTRL), rrect_line(bx + 0.5f, ty + 0.5f, s - 1, s - 1, 8, C_LINE);
    }
    // the hint (Kyle's pick, 6 Dec)
    text(L"Older than Gran Turismo itself. Thirty lives, ten presses.", tx, ty + s + 6, w - (tx - x) - 18, 18, F_SMALL, C_MUTED);
    const float ex = tx + kLen * (s + gap) + 6;
    if (ex + 120 < x + w)
        text(fl ? wstring(L"Wrong button") : std::to_wstring(g_n) + L" of " + std::to_wstring(kLen), ex, ty, 140, s, F_SMALL, fl ? C_ACCENT_HI : C_MUTED);
    return hl + 12;
}

}  // namespace cheatcode
