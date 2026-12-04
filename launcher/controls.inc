// The launcher's Controls page, with two sub-tabs.
// Gamepad: what runtime/hle/cellPad.cpp reads (XInput controller 0), and the pad options from the option table.
// Wheel, pedals and shifters: wheel, pedals, shifters and force feedback, stored as the wheel_* ini keys that
// runtime/input/wheel_input.cpp reads. A binding is VID:PID:thing, with thing an axis (x y z rx ry rz s0 s1, optional :i),
// a button (b<n>) or a hat direction (h<n>u|r|d|l).
//
// Devices are open only while this page shows and the game isn't running: force feedback needs the wheelbase in exclusive mode.

namespace ctl {

int g_section;  // 0 Gamepad, 1 Wheel, pedals and shifters

struct Dev {
    unsigned short vid = 0, pid = 0;
    DWORD buttons = 0;
    IDirectInputDevice8W* di = nullptr;
    wstring name;
    DIJOYSTATE2 s{}, prev{};
    bool have = false;
    // what "press to bind" and Calibrate have seen of each axis
    LONG mn[8]{}, mx[8]{};
    int changes[8]{};
    // DirectInput shows a made-up value for an axis until the device first reports, such as pedals at 50%
    LONG first[8]{};
    bool moved[8]{};
};
std::vector<Dev> g_devs;
IDirectInput8W* g_di;
bool g_open;
wstring g_bind_key;
bool g_bind_axis;
DWORD g_bind_start;
wstring g_cal_key;
LONG g_cal_min, g_cal_max;

const wchar_t* const kAxes[8] = {L"x", L"y", L"z", L"rx", L"ry", L"rz", L"s0", L"s1"};
LONG axis_value(const DIJOYSTATE2& s, int i) {
    const LONG v[8] = {s.lX, s.lY, s.lZ, s.lRx, s.lRy, s.lRz, s.rglSlider[0], s.rglSlider[1]};
    return v[i];
}

BOOL CALLBACK enum_cb(const DIDEVICEINSTANCEW* inst, void*) {
    IDirectInputDevice8W* di = nullptr;
    if (FAILED(g_di->CreateDevice(inst->guidInstance, &di, nullptr))) return DIENUM_CONTINUE;
    di->SetDataFormat(&c_dfDIJoystick2);
    di->SetCooperativeLevel(g_main, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    DIPROPRANGE range{};
    range.diph.dwSize = sizeof(range);
    range.diph.dwHeaderSize = sizeof(DIPROPHEADER);
    range.diph.dwHow = DIPH_DEVICE;
    range.lMin = 0;
    range.lMax = 65535;
    di->SetProperty(DIPROP_RANGE, &range.diph);
    DIDEVCAPS caps{};
    caps.dwSize = sizeof(caps);
    di->GetCapabilities(&caps);
    Dev d;
    d.vid = LOWORD(inst->guidProduct.Data1);
    d.pid = HIWORD(inst->guidProduct.Data1);
    d.buttons = caps.dwButtons;
    d.di = di;
    d.name = inst->tszProductName;
    // the same VID:PID can be listed twice: use the one with the most buttons, as the runtime does
    for (Dev& o : g_devs)
        if (o.vid == d.vid && o.pid == d.pid) {
            if (o.buttons >= d.buttons) {
                di->Release();
            } else {
                o.di->Release();
                o = d;
            }
            return DIENUM_CONTINUE;
        }
    g_devs.push_back(d);
    return DIENUM_CONTINUE;
}
void close() {
    if (!g_open) return;
    KillTimer(g_main, TIMER_CONTROLS);
    for (Dev& d : g_devs) {
        d.di->Unacquire();
        d.di->Release();
    }
    g_devs.clear();
    if (g_di) g_di->Release();
    g_di = nullptr;
    g_open = false;
    g_bind_key.clear();
    g_cal_key.clear();
}
void open() {
    if (g_open || g_game) return;
    if (FAILED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr))) return;
    g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, enum_cb, nullptr, DIEDFL_ATTACHEDONLY);
    g_open = true;
    SetTimer(g_main, TIMER_CONTROLS, 50, nullptr);
}

struct Binding {
    unsigned vid = 0, pid = 0;
    int axis = -1, button = -1, hat = -1;
    wchar_t hat_dir = 0;
    bool invert = false, ok = false;
};
Binding parse(const wstring& v) {
    Binding b;
    wchar_t thing[16] = {}, tail[8] = {};
    const int n = swscanf(v.c_str(), L"%x:%x:%15[^:]:%7s", &b.vid, &b.pid, thing, tail);
    if (n < 3) return b;
    const wstring t = thing;
    b.invert = n == 4 && !wcscmp(tail, L"i");
    for (int i = 0; i < 8; i++)
        if (t == kAxes[i]) b.axis = i, b.ok = true;
    if (b.ok) return b;
    if (t[0] == L'b') {
        b.button = _wtoi(t.c_str() + 1);
        b.ok = b.button >= 0 && b.button < 128;
    } else if (t[0] == L'h' && t.size() >= 3) {
        b.hat = _wtoi(t.c_str() + 1) & 3;
        b.hat_dir = t.back();
        b.ok = true;
    }
    return b;
}
Dev* find(const Binding& b) {
    for (Dev& d : g_devs)
        if (d.vid == b.vid && d.pid == b.pid) return &d;
    return nullptr;
}
wstring device_name(unsigned vid, unsigned pid) {
    if (vid == 0x0EB7) return pid == 0x0006 ? L"Wheelbase" : pid == 0x183B ? L"Pedals" : L"Fanatec";
    if (vid == 0x0483 && pid == 0x0526) return L"Simagic";
    wchar_t b[16];
    swprintf(b, 16, L"%04X:%04X", vid, pid);
    return b;
}
wstring label(const wstring& v) {
    if (v.empty()) return L"Not set";
    const Binding b = parse(v);
    if (!b.ok) return v;
    wstring s = device_name(b.vid, b.pid);
    if (b.axis >= 0) return s + L" axis " + kAxes[b.axis] + (b.invert ? L" (inverted)" : L"");
    if (b.button >= 0) return s + L" button " + std::to_wstring(b.button);
    const wchar_t* dir = b.hat_dir == L'u' ? L"up" : b.hat_dir == L'r' ? L"right" : b.hat_dir == L'd' ? L"down" : L"left";
    return s + L" hat " + dir;
}
// 0..65535 after inverting, or -1 when it can't be read now
LONG read_axis(const Binding& b) {
    Dev* d = b.ok && b.axis >= 0 ? find(b) : nullptr;
    if (!d || !d->have) return -1;
    const LONG v = axis_value(d->s, b.axis);
    return b.invert ? 65535 - v : v;
}
bool pressed(const Binding& b) {
    Dev* d = b.ok ? find(b) : nullptr;
    if (!d || !d->have) return false;
    if (b.button >= 0) return d->s.rgbButtons[b.button] & 0x80;
    if (b.hat < 0) return false;
    const DWORD p = d->s.rgdwPOV[b.hat];
    if (LOWORD(p) == 0xFFFF) return false;
    switch (b.hat_dir) {
    case L'u': return p >= 31500 || p <= 4500;
    case L'r': return p >= 4500 && p <= 13500;
    case L'd': return p >= 13500 && p <= 22500;
    default: return p >= 22500 && p <= 31500;
    }
}

void bind_finish(const wstring& thing, const Dev& d) {
    wchar_t v[48];
    swprintf(v, 48, L"%04X:%04X:%ls", d.vid, d.pid, thing.c_str());
    const wstring key = g_bind_key;
    g_bind_key.clear();
    set_value(key, v);
    save_now();
}
void bind_begin(const wstring& key, bool axis) {
    g_cal_key.clear();
    g_bind_key = key;
    g_bind_axis = axis;
    g_bind_start = GetTickCount();
    for (Dev& d : g_devs)
        for (int i = 0; i < 8; i++) d.mn[i] = d.mx[i] = axis_value(d.s, i), d.changes[i] = 0;
}
void poll_bind(Dev& d) {
    if (g_bind_axis) {
        // A real move changes many times: one big jump is only DirectInput's made-up value until a device first reports.
        for (int i = 0; i < 8; i++) {
            const LONG v = axis_value(d.s, i);
            if (v != axis_value(d.prev, i)) d.changes[i]++;
            d.mn[i] = std::min(d.mn[i], v);
            d.mx[i] = std::max(d.mx[i], v);
            if (d.changes[i] >= 4 && d.mx[i] - d.mn[i] > 16000) return bind_finish(kAxes[i], d);
        }
        return;
    }
    for (DWORD i = 0; i < 128; i++)
        if ((d.s.rgbButtons[i] & 0x80) && !(d.prev.rgbButtons[i] & 0x80)) return bind_finish(L"b" + std::to_wstring(i), d);
    for (int h = 0; h < 4; h++) {
        const DWORD now = d.s.rgdwPOV[h], was = d.prev.rgdwPOV[h];
        if (LOWORD(now) == 0xFFFF || LOWORD(was) != 0xFFFF || now % 9000) continue;
        static const wchar_t dirs[] = L"urdl";
        return bind_finish(L"h" + std::to_wstring(h) + dirs[now / 9000 & 3], d);
    }
}
void poll() {
    if (g_page != P_CONTROLS || g_game) return close();
    if (g_cal_key.empty() && !g_bind_key.empty() && GetTickCount() - g_bind_start > 15000) g_bind_key.clear();  // nothing happened
    for (Dev& d : g_devs) {
        d.di->Acquire();
        d.di->Poll();
        DIJOYSTATE2 now{};
        if (FAILED(d.di->GetDeviceState(sizeof(now), &now))) {
            d.have = false;
            continue;
        }
        for (int i = 0; i < 8; i++) {
            if (!d.have) d.first[i] = axis_value(now, i);
            else if (labs(axis_value(now, i) - d.first[i]) > 1000) d.moved[i] = true;
        }
        d.prev = d.have ? d.s : now;
        d.s = now;
        d.have = true;
        if (!g_bind_key.empty()) poll_bind(d);
    }
    if (!g_cal_key.empty()) {
        const LONG v = read_axis(parse(g_cfg[g_cal_key]));
        if (v >= 0) {
            if (g_cal_min < 0 || v < g_cal_min) g_cal_min = v;
            if (v > g_cal_max) g_cal_max = v;
        }
    }
    InvalidateRect(g_main, nullptr, FALSE);
}

// ---- drawing -------------------------------------------------------------------------------------
const float kTitleW = 170;
std::vector<Choice> number_choices(std::initializer_list<int> values, const wchar_t* unit) {
    std::vector<Choice> c;
    for (int v : values) c.push_back({std::to_wstring(v) + unit, std::to_wstring(v)});
    return c;
}
void defaults(const wchar_t* key, const wchar_t* v) {
    if (!g_cfg.count(key)) g_cfg[key] = v;
}
// A binding: value, live light or bar, and Set or Clear.
void slot(float x, float y, float w, const wstring& key, bool axis) {
    const wstring v = g_cfg[key];
    const bool waiting = g_bind_key == key;
    const Binding b = parse(v);
    const bool missing = g_open && b.ok && !find(b);
    rrect(x, y, w, 34, 8, C_CTRL);
    if (axis) {
        const LONG raw = read_axis(b);
        if (raw >= 0) rrect(x + 6, y + 28, std::max(2.f, (w - 12) * raw / 65535.f), 3, 1.5f, C_ACCENT);
    } else if (!v.empty()) {
        circle(x + 13, y + 17, 4, pressed(b) ? C_GREEN : C_DIM);
    }
    const float tx = x + (axis ? 10 : 24);
    text(waiting ? (axis ? L"Move it..." : L"Press it...") : label(v) + (missing ? L" (not found)" : L""), tx, y, w - (tx - x) - 72, 30, F_SMALL, waiting ? C_TEXT : missing ? C_AMBER : v.empty() ? C_DIM : C_TEXT);
    if (waiting) button(L"Cancel", x + w - 68, y + 3, 64, 28, [] { g_bind_key.clear(); });
    else if (v.empty()) button(L"Set", x + w - 68, y + 3, 64, 28, [key, axis] { bind_begin(key, axis); });
    else button(L"Clear", x + w - 68, y + 3, 64, 28, [key] { set_value(key, L""); save_now(); });
}
float bind_row(float x, float y, const wchar_t* title, const wstring& key) {
    rrect(x, y, kCW, 46, 10, C_CARD);
    text(title, x + 14, y, kTitleW - 14, 46, F_BODY, C_TEXT);
    slot(x + kTitleW, y + 6, kCW - kTitleW - 8, key, false);
    return y + 52;
}
float bind_row2(float x, float y, const wchar_t* title, const wstring& a, const wstring& b) {
    rrect(x, y, kCW, 46, 10, C_CARD);
    text(title, x + 14, y, kTitleW - 14, 46, F_BODY, C_TEXT);
    const float w = (kCW - kTitleW - 14) / 2;
    slot(x + kTitleW, y + 6, w, a, false);
    slot(x + kTitleW + w + 6, y + 6, w, b, false);
    return y + 52;
}
float toggle_row(float x, float y, const wchar_t* title, const wchar_t* desc, const wchar_t* key) {
    rrect(x, y, kCW, 56, 10, C_CARD);
    text(title, x + 14, y + 8, kCW - 100, 22, F_BODY, C_TEXT);
    text(desc, x + 14, y + 30, kCW - 100, 20, F_SMALL, C_MUTED);
    const wstring k = key;
    const bool on = cfg_int(key) != 0;
    toggle(x + kCW - 60, y + 16, on, true);
    hit(x + kCW - 66, y + 10, 58, 36, [k, on] { set_value(k, on ? L"0" : L"1"); save_now(); });
    return y + 62;
}
float select_row(float x, float y, const wchar_t* title, const wchar_t* key, const std::vector<Choice>& items) {
    rrect(x, y, kCW, 46, 10, C_CARD);
    text(title, x + 14, y, kCW * 0.6f, 46, F_BODY, C_TEXT);
    select_box(x + kCW - 188, y + 6, 180, key, items, true);
    return y + 52;
}
float slider_row(float x, float y, const wchar_t* title, const wchar_t* key) {
    rrect(x, y, kCW, 46, 10, C_CARD);
    text(title, x + 14, y, kTitleW - 14, 46, F_BODY, C_TEXT);
    slider(x + kTitleW, y + 6, kCW - kTitleW - 60, key);
    return y + 52;
}
// An axis: binding, then Invert and Calibrate, then its deadzone.
float axis_row(float x, float y, const wchar_t* title, const wstring& key) {
    static const std::vector<Choice> dz = number_choices({0, 1, 2, 3, 5, 8, 10, 15}, L"%");
    rrect(x, y, kCW, 90, 10, C_CARD);
    text(title, x + 14, y, kTitleW - 14, 46, F_BODY, C_TEXT);
    slot(x + kTitleW, y + 6, kCW - kTitleW - 8, key, true);
    const float by = y + 48;
    const wstring v = g_cfg[key];
    const wstring lo = key + L"_min", hi = key + L"_max";
    const bool cal = g_cal_key == key;
    if (!v.empty()) {
        button(!v.empty() && parse(v).invert ? L"Inverted" : L"Invert", x + kTitleW, by, 84, 34, [key, v] {
            const bool inv = v.size() > 2 && v.compare(v.size() - 2, 2, L":i") == 0;
            set_value(key, inv ? v.substr(0, v.size() - 2) : v + L":i");
            save_now();
        });
        if (cal) {
            button(L"Done", x + kTitleW + 90, by, 84, 34, [key, lo, hi] {
                if (g_cal_min >= 0 && g_cal_max - g_cal_min > 1000) {
                    g_cfg[lo] = std::to_wstring(g_cal_min);
                    g_cfg[hi] = std::to_wstring(g_cal_max);
                    save_now();
                }
                g_cal_key.clear();
            }, true);
            text(L"Move it through its full range", x + kTitleW + 180, by, 220, 34, F_SMALL, C_TEXT);
        } else {
            button(L"Calibrate", x + kTitleW + 90, by, 84, 34, [key] {
                g_bind_key.clear();
                g_cal_key = key;
                g_cal_min = -1;
                g_cal_max = -1;
            });
            text(g_cfg[lo] + L" to " + g_cfg[hi], x + kTitleW + 180, by, 120, 34, F_SMALL, C_MUTED);
        }
    }
    text(L"Deadzone", x + 14, by, 80, 34, F_SMALL, C_MUTED);
    select_box(x + kCW - 108, by, 100, key + L"_deadzone", dz, true);
    return y + 96;
}

void set_defaults_once() {
    static bool done;
    if (done) return;
    done = true;
    defaults(L"controller_art", L"1");
    defaults(L"wheel_enabled", L"0");
    defaults(L"wheel_device_range", L"1080");
    defaults(L"wheel_rotation", L"900");
    defaults(L"wheel_h_shifter", L"0");
    defaults(L"wheel_ffb", L"0");
    defaults(L"wheel_ffb_gain", L"15");
    defaults(L"wheel_ffb_cap", L"30");
    defaults(L"wheel_ffb_smooth", L"15");
    defaults(L"wheel_ffb_damper", L"10");
    defaults(L"wheel_ffb_invert", L"0");
    for (const wchar_t* a : {L"wheel_steer", L"wheel_accel", L"wheel_brake", L"wheel_clutch"}) {
        const wstring k = a;
        defaults((k + L"_min").c_str(), L"0");
        defaults((k + L"_max").c_str(), L"65535");
        defaults((k + L"_deadzone").c_str(), L"0");
    }
    g_section = cfg_int(L"wheel_enabled") ? 1 : 0;  // start on the tab this player uses
}

// ---- gamepad -------------------------------------------------------------------------------------
struct XState {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD, XState*);
PFN_XInputGetState xinput() {
    static const PFN_XInputGetState fn = []() -> PFN_XInputGetState {
        for (const wchar_t* d : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
            if (HMODULE h = LoadLibraryW(d))
                if (FARPROC p = GetProcAddress(h, "XInputGetState")) return (PFN_XInputGetState)(void*)p;
        return nullptr;
    }();
    return fn;
}
#include "controller_art.inc"
// Top right of a picture's card. True when the photo style is chosen; offered only when this PC has the photos.
bool picture_style_choice(float x, float y) {
    static const std::vector<Choice> styles = {{L"Realistic", L"1"}, {L"Grey", L"0"}};
    if (!art::photo(L"wheel") && !art::photo(L"wheel_photo")) return false;
    segment(x + kCW - 214, y + 8, 200, L"controller_art", styles, true);
    return cfg_int(L"controller_art") != 0;
}
// Kyle's picture of something in the chosen style: <name>_photo or <name>_line, or null when there isn't one
wstring picture_name(const wchar_t* name, bool show_photo) { return wstring(name) + (show_photo ? L"_photo" : L"_line"); }
gp::Bitmap* picture(const wchar_t* name, bool show_photo) { return art::photo(picture_name(name, show_photo).c_str()); }
float draw_gamepad(float x, float y) {
    XState xs{};
    int found = -1;  // the first controller connected: the game only reads the first slot
    if (auto fn = xinput())
        for (DWORD i = 0; i < 4 && found < 0; i++)
            if (fn(i, &xs) == 0) found = i;
    if (found == 0) {
        rrect(x, y, kCW, 44, 10, C_CARD);
        circle(x + 23, y + 22, 5, C_GREEN);
        text(L"Controller connected", x + 38, y, kCW - 56, 44, F_BODY, C_TEXT);
        y += 52;
    } else if (found > 0) {
        rrect(x, y, kCW, 44, 10, C_CARD);
        circle(x + 23, y + 22, 5, C_AMBER);
        text(L"A controller is connected as player " + std::to_wstring(found + 1) + L", but the game only reads player 1.", x + 38, y, kCW - 56, 44, F_BODY, C_TEXT);
        y += 52;
    } else {
        rrect(x, y, kCW, 74, 10, C_CARD);
        circle(x + 23, y + 20, 5, C_DIM);
        text(L"No controller found", x + 38, y + 8, kCW - 56, 24, F_BODY, C_TEXT);
        text(L"The game reads Xbox-type (XInput) controllers. Without one it uses the keyboard: arrows, Enter for Start, Backspace for Select, Z X C V for Cross, Circle, Square, Triangle, Q E for L1, R1, and A S for L2, R2.",
             x + 38, y + 30, kCW - 56, 38, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK);
        y += 82;
    }
    // The controller choice goes above its picture, the other pad options below it
    draw_section(L"Your controller", x, y);
    y += 26;
    for (auto& o : g_opts)
        if (o.page == P_CONTROLS && o.key && !wcscmp(o.key, L"button_style")) y += option_row(o, x, y) + 8;
    const int style = cfg_int(L"button_style");
    const float card_h = 380;
    rrect(x, y, kCW, card_h, 10, C_CARD);
    const wchar_t* pad_name = art::pad_photo_name(style);
    if (style == 4 && !picture(pad_name, true) && !picture(pad_name, false)) pad_name = L"xbox_series";  // Xbox One: the Series pictures, near enough
    const bool show_photo = picture_style_choice(x, y) && (picture(pad_name, true) || art::photo(pad_name));
    art::PadInput in;
    if (found >= 0 && !g_game) in = {xs.buttons, xs.lt, xs.rt, xs.lx, xs.ly, xs.rx, xs.ry};
    if (picture(pad_name, show_photo)) {
        art::picture_view(picture_name(pad_name, show_photo), x + kCW / 2, y + card_h / 2, kCW - 180, card_h - 16, art::pad_lit(in));
    } else if (show_photo) {
        art::pad_photo_view(x + 90, y + 66, kCW - 180, card_h - 74, style, in);  // a photo already has its letters on it
    } else {
        const float k = 0.8f;
        art::pad_view(x + (kCW - 480 * k) / 2, y + 48, k, style, style >= 5 && style <= 7 && cfg_int(L"button_layout") == 1, in);
    }
    y += card_h + 8;
    if (g_game) {
        text(L"Close the game to see the buttons light up here.", x + 14, y, kCW - 28, 24, F_SMALL, C_MUTED);
        y += 28;
    } else if (found < 0) {
        text(L"Connect a controller to see its buttons light up here.", x + 14, y, kCW - 28, 24, F_SMALL, C_MUTED);
        y += 28;
    }
    return draw_options(P_CONTROLS, x, y + 8, L"button_style");
}
// The Fanatec wheelbase, if there is one to show: connected, or steering is bound to it
float draw_wheel_picture(float x, float y) {
    const Dev* base = nullptr;
    for (const Dev& d : g_devs)
        if (d.vid == 0x0EB7 && d.pid != 0x183B) base = &d;
    const Binding steer = parse(g_cfg[L"wheel_steer"]);
    if (!base && !(steer.ok && steer.vid == 0x0EB7)) return y;
    float angle = 0;
    const LONG raw = read_axis(steer), lo = cfg_int(L"wheel_steer_min"), hi = cfg_int(L"wheel_steer_max");
    if (raw >= 0 && hi > lo) angle = (std::clamp((float)(raw - lo) / (hi - lo), 0.f, 1.f) - 0.5f) * cfg_int(L"wheel_device_range");
    draw_section(L"Your wheel", x, y);
    y += 26;
    const float card_h = 350;
    rrect(x, y, kCW, card_h, 10, C_CARD);
    const DIJOYSTATE2* live = base && base->have ? &base->s : nullptr;
    const bool show_photo = picture_style_choice(x, y);
#ifdef CTL_ART_TEST
    angle = 35;
#endif
    if (picture(L"wheel", show_photo)) art::picture_view(picture_name(L"wheel", show_photo), x + kCW / 2, y + card_h / 2 + 8, kCW - 28, card_h - 40, art::hub_lit(live), angle);
    else if (show_photo && art::photo(L"wheel")) art::wheel_photo_view(x + kCW / 2, y + card_h / 2 + 8, card_h - 50, live, angle);
    else art::wheel_view(x + kCW / 2, y + card_h / 2 + 6, 1.0f, live, angle);
    text(L"Fanatec ClubSport wheel", x + 14, y + 8, 240, 24, F_SMALL, C_MUTED);
    y += card_h + 8;
    if (picture(L"hub", show_photo)) {
        rrect(x, y, kCW, card_h, 10, C_CARD);
        art::picture_view(picture_name(L"hub", show_photo), x + kCW / 2, y + card_h / 2, kCW - 28, card_h - 16, art::hub_lit(live));
        text(L"ClubSport Universal Hub V2", x + 14, y + 8, 240, 24, F_SMALL, C_MUTED);
        // the raw numbers, for checking which button is which
        wstring held;
        if (live)
            for (int i = 0; i < 128; i++)
                if (live->rgbButtons[i] & 0x80) held += (held.empty() ? L"Pressed: " : L", ") + std::to_wstring(i);
        if (!held.empty()) text(held, x + 14, y + card_h - 30, kCW - 28, 24, F_SMALL, C_TEXT);
        y += card_h + 8;
    }
    return y + 12;
}
// How far a pedal is pressed, 0..1, using its calibration
float pedal_amount(const wchar_t* key) {
    const wstring k = key;
    const Binding b = parse(g_cfg[k]);
    const Dev* d = find(b);
    if (!d || b.axis < 0 || !d->moved[b.axis]) return 0;  // released, until it has really moved
    const LONG raw = read_axis(b), lo = cfg_int((k + L"_min").c_str()), hi = cfg_int((k + L"_max").c_str());
    return raw >= 0 && hi > lo ? std::clamp((float)(raw - lo) / (hi - lo), 0.f, 1.f) : 0;
}
// Pedals and shifter side by side, each when it's connected or bound
float draw_pedals_shifter_pictures(float x, float y) {
    const bool show_photo = cfg_int(L"controller_art") != 0 && (art::photo(L"wheel") || art::photo(L"wheel_photo"));
    auto present = [](unsigned vid, unsigned pid) {
        for (const Dev& d : g_devs)
            if (d.vid == vid && d.pid == pid) return &d;
        return (const Dev*)nullptr;
    };
    auto bound = [](const wchar_t* key, unsigned vid, unsigned pid) {
        const Binding b = parse(g_cfg[key]);
        return b.ok && b.vid == vid && b.pid == pid;
    };
    const Dev* q1 = present(0x0483, 0x0526);
    gp::Bitmap* ped = present(0x0EB7, 0x183B) || bound(L"wheel_accel", 0x0EB7, 0x183B) ? picture(L"pedals", show_photo) : nullptr;
    gp::Bitmap* shift = q1 || bound(L"wheel_shift_up_2", 0x0483, 0x0526) ? picture(L"q1", show_photo) : nullptr;
    if (!ped && !shift) return y;
    draw_section(L"Your pedals and shifter", x, y);
    y += 26;
    const float card_h = 300, q_w = 236, gap = 8, p_w = shift ? kCW - q_w - gap : kCW;
    if (ped) {
        rrect(x, y, p_w, card_h, 10, C_CARD);
        art::picture_view(picture_name(L"pedals", show_photo), x + p_w / 2, y + card_h / 2 + 14, p_w - 16, card_h - 36, art::pedals_lit(pedal_amount(L"wheel_clutch"), pedal_amount(L"wheel_brake"), pedal_amount(L"wheel_accel")));
        text(L"ClubSport V3 pedals", x + 14, y + 6, 240, 24, F_SMALL, C_MUTED);
    }
    if (shift) {
        const float sx = ped ? x + p_w + gap : x, sw = ped ? q_w : kCW;
        rrect(sx, y, sw, card_h, 10, C_CARD);
        const bool have = q1 && q1->have;
        art::picture_view(picture_name(L"q1", show_photo), sx + sw / 2, y + card_h / 2 + 14, sw - 16, card_h - 36, art::q1_lit(have && (q1->s.rgbButtons[5] & 0x80), have && (q1->s.rgbButtons[4] & 0x80)));
        text(L"Simagic Q1", sx + 14, y + 6, sw - 28, 24, F_SMALL, C_MUTED);
        wstring held;
        if (have)
            for (int i = 0; i < 128; i++)
                if (q1->s.rgbButtons[i] & 0x80) held += (held.empty() ? L"Pressed: " : L", ") + std::to_wstring(i);
        if (!held.empty()) text(held, sx + 14, y + card_h - 28, sw - 28, 24, F_SMALL, C_TEXT);
    }
    return y + card_h + 20;
}

}  // namespace ctl

void draw_controls(float x, float y) {
    using namespace ctl;
    set_defaults_once();
    if (!g_open) open();
    y = draw_page_title(P_CONTROLS, x, y);
    static const wchar_t* const names[3] = {L"Gamepad", L"Wheel, pedals and shifters", L"Rig devices"};
    const float sw = 600, sh = 34, bw = sw / 3;
    rrect(x, y, sw, sh, 8, C_CTRL);
    for (int i = 0; i < 3; i++) {
        float bx = x + bw * i;
        bool cur = g_section == i;
        if (cur) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_ACCENT);
        else if (hot(bx, y, bw, sh)) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_CTRL_HI);
        text(names[i], bx, y, bw, sh, cur ? F_BTN : F_BODY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (!cur)
            hit(bx, y, bw, sh, [i] {
                g_section = i;
                g_scroll[P_CONTROLS] = 0;
                g_bind_key.clear();  // nothing keeps waiting for a press on a tab that isn't showing
                g_cal_key.clear();
                g_dd.open = false;
                InvalidateRect(g_main, nullptr, FALSE);
            });
    }
    y += sh + 18;
    rigui::g_tab_visible = g_section == 2;  // (the Rig devices tab lets go of the board when it isn't showing)
    if (g_section == 0) {
        y = draw_gamepad(x, y);
        g_page_h[P_CONTROLS] = y + 24 + g_scroll[P_CONTROLS];
        return;
    }
    if (g_section == 2) {
        y = rigui::draw(x, y);
        g_page_h[P_CONTROLS] = y + 24 + g_scroll[P_CONTROLS];
        return;
    }
    if (g_game) {
        rrect(x, y, kCW, 44, 10, C_CARD);
        text(L"The game is using the wheel. Close it to see live input and bind controls.", x + 14, y, kCW - 28, 44, F_BODY, C_MUTED);
        y += 56;
    }
    // bound devices that aren't connected
    if (g_open) {
        std::set<std::pair<unsigned, unsigned>> absent;
        for (auto& kv : g_cfg)
            if (kv.first.rfind(L"wheel_", 0) == 0) {
                const Binding b = parse(kv.second);
                if (b.ok && !find(b)) absent.insert({b.vid, b.pid});
            }
        for (auto& a : absent) {
            rrect(x, y, kCW, 40, 10, C_CARD);
            circle(x + 23, y + 20, 5, C_AMBER);
            text(device_name(a.first, a.second) + L" not found, is it switched on?", x + 38, y, kCW - 56, 40, F_BODY, C_TEXT);
            y += 46;
        }
        if (!absent.empty()) y += 6;
    }
    y = toggle_row(x, y, L"Use a wheel", L"Off means the game sees no wheel.", L"wheel_enabled") + 8;
    y = draw_wheel_picture(x, y);
    y = draw_pedals_shifter_pictures(x, y);

    draw_section(L"Steering", x, y);
    y += 26;
    y = axis_row(x, y, L"Steering axis", L"wheel_steer");
    static const std::vector<Choice> degrees = number_choices({180, 270, 360, 540, 720, 900, 1080, 1440, 1800, 2520}, L"°");
    y = select_row(x, y, L"Wheelbase range (lock to lock, as the base reports it)", L"wheel_device_range", degrees);
    y = select_row(x, y, L"Rotation (what the game treats as full steering)", L"wheel_rotation", degrees) + 8;

    draw_section(L"Pedals", x, y);
    y += 26;
    y = axis_row(x, y, L"Throttle", L"wheel_accel");
    y = axis_row(x, y, L"Brake", L"wheel_brake");
    y = axis_row(x, y, L"Clutch", L"wheel_clutch") + 8;

    draw_section(L"Shifting", x, y);
    y += 26;
    y = bind_row2(x, y, L"Set 1: up, down", L"wheel_shift_up_1", L"wheel_shift_down_1");
    y = bind_row2(x, y, L"Set 2: up, down", L"wheel_shift_up_2", L"wheel_shift_down_2");
    y = toggle_row(x, y, L"H-pattern shifter", L"Choose a button for each gear.", L"wheel_h_shifter");
    if (cfg_int(L"wheel_h_shifter")) {
        for (int g = 1; g <= 6; g++) y = bind_row(x, y, (L"Gear " + std::to_wstring(g)).c_str(), L"wheel_gear_" + std::to_wstring(g));
        y = bind_row(x, y, L"Reverse", L"wheel_gear_r");
    }
    y += 8;

    draw_section(L"Buttons", x, y);
    y += 26;
    static const struct { const wchar_t* title; const wchar_t* key; } kButtons[] = {
        {L"Cross", L"cross"}, {L"Square", L"square"}, {L"Circle", L"circle"}, {L"Triangle", L"triangle"}, {L"L2", L"l2"},
        {L"R2", L"r2"}, {L"L3", L"l3"}, {L"R3", L"r3"}, {L"Select", L"select"}, {L"Start", L"start"},
    };
    for (auto& b : kButtons) {
        const wstring k = wstring(L"wheel_btn_") + b.key;
        y = bind_row2(x, y, b.title, k + L"_1", k + L"_2");
    }
    y = bind_row(x, y, L"D-pad up", L"wheel_btn_up");
    y = bind_row(x, y, L"D-pad right", L"wheel_btn_right");
    y = bind_row(x, y, L"D-pad down", L"wheel_btn_down");
    y = bind_row(x, y, L"D-pad left", L"wheel_btn_left") + 8;

    draw_section(L"Force feedback", x, y);
    y += 26;
    y = toggle_row(x, y, L"Force feedback", L"A direct drive base is strong. Start low, and hold the wheel from the moment the game starts.", L"wheel_ffb");
    // Strength stays at or below the hard limit on screen
    if (cfg_int(L"wheel_ffb_gain") > cfg_int(L"wheel_ffb_cap")) g_cfg[L"wheel_ffb_gain"] = g_cfg[L"wheel_ffb_cap"];
    y = slider_row(x, y, L"Strength (%)", L"wheel_ffb_gain");
    y = slider_row(x, y, L"Hard limit (%)", L"wheel_ffb_cap");
    y = slider_row(x, y, L"Smoothing (ms)", L"wheel_ffb_smooth");
    y = slider_row(x, y, L"Damping (%)", L"wheel_ffb_damper");
    y = toggle_row(x, y, L"Flip direction", L"Only if the wheel pulls away from centre. Wrong, it fights you hard: test at low strength.", L"wheel_ffb_invert");
    g_page_h[P_CONTROLS] = y + 24 + g_scroll[P_CONTROLS];
}
