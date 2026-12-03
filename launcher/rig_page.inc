// The Controls page's "Rig devices" sub-tab: Kyle's dash board (SimHub's Arduino firmware) on a COM port, driven by
// the game itself (runtime/core/rig.cpp) with no SimHub running: the tachometer gauge and the 8x8 gear matrix.
// Keys rig, rig_port, rig_baud, rig_tach, rig_cylinders, rig_tach_max, rig_tach_stretch, rig_matrix, rig_bright,
// rig_rotate, rig_blink. The Test button talks to the board from here (the protocol is runtime/core/rig_proto.h).
#include "../runtime/core/rig_proto.h"  // (its system headers are already in: <mutex> etc. are at the top of gt6_launcher.cpp)

namespace rigui {

using hudp::get;
using hudp::num;
using hudp::on;

// COM ports Windows has now, with the device's name where the registry has it
struct ComPort {
    wstring name, desc;
};
std::vector<ComPort> ports() {
    std::vector<ComPort> v;
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &k) == ERROR_SUCCESS) {
        for (DWORD i = 0;; i++) {
            wchar_t name[256], data[64];
            DWORD nl = 256, dl = sizeof(data), type = 0;
            if (RegEnumValueW(k, i, name, &nl, nullptr, &type, (BYTE*)data, &dl) != ERROR_SUCCESS) break;
            if (type != REG_SZ) continue;
            const wstring dev = name;
            v.push_back({data, dev.find(L"VCP") != wstring::npos ? L"USB serial (FTDI)" : dev.find(L"USBSER") != wstring::npos ? L"USB serial" : L"serial port"});
        }
        RegCloseKey(k);
    }
    std::sort(v.begin(), v.end(), [](const ComPort& a, const ComPort& b) { return _wtoi(a.name.c_str() + 3) < _wtoi(b.name.c_str() + 3); });
    return v;
}

// ---- the Test button: about 6 s on its own thread ----
std::atomic<bool> g_testing{false};
std::mutex g_msg_mutex;
wstring g_msg;       // the last test's result (under g_msg_mutex)
bool g_msg_ok;
void say(const wstring& m, bool ok) {
    std::lock_guard<std::mutex> lk(g_msg_mutex);
    g_msg = m, g_msg_ok = ok;
    InvalidateRect(g_main, nullptr, FALSE);
}
std::string narrow(const wstring& w) {
    std::string s;
    for (wchar_t c : w) s += (char)c;
    return s;
}
rigp::TachCal tach_cal() {
    rigp::TachCal c;
    c.trim = num(L"rig_tach_cal", 100);
    for (int i = 0; i < rigp::TACH_POINTS; i++) c.offset[i] = num((L"rig_tach_cal_" + std::to_wstring(i)).c_str(), 0);
    return c;
}
// ---- Hold: a toggle that parks the needle on a row's rpm until pressed again ----
// One worker thread owns the port: it opens it at the first Hold (quickly, without restarting an awake board) and keeps
// it while the Rig devices tab is showing, so later Holds start at once. The page works out the tone to show from the
// current settings on every paint (g_want_hz), so moving a slider while holding moves the needle straight away; the
// worker sends it only when it changes, as SimHub does. Leaving the tab, or closing the launcher, sends 0 and lets go
// of the port for the game or SimHub.
std::atomic<int> g_hold_row{-1};      // 0..11 holding that row, -1 not holding
std::atomic<int> g_want_hz{0};        // the tone for the held row with the settings as they are now
std::atomic<bool> g_tab_visible{false};  // the Controls page shows this tab (set by draw_controls)
std::atomic<bool> g_session{false};   // the worker is running
std::mutex g_port_mutex;
rigp::Port g_port;                    // (under g_port_mutex)
void stop_port_locked() {
    if (!g_port.is_open()) return;
    uint8_t c[32];
    g_port.send(c, rigp::tach_cmd(0, c));
    Sleep(30);
    g_port.close();
}
void at_exit() {  // the launcher closing: the needle back to 0
    g_hold_row = -1;
    std::lock_guard<std::mutex> lk(g_port_mutex);
    stop_port_locked();
}
void hold_worker() {
    static bool registered = false;
    if (!registered) registered = true, atexit(at_exit);
    const std::string port = narrow(get(L"rig_port").empty() ? L"COM3" : get(L"rig_port"));
    const int baud = num(L"rig_baud", 115200) == 19200 ? 19200 : 115200;
    int sent = -1;
    for (;;) {
        Sleep(16);
        const int row = g_hold_row.load();
        // the tab not showing (another page or sub-tab) or the game started: let go of the port
        const bool away = !g_tab_visible.load() || g_page != P_CONTROLS || g_game;
        std::lock_guard<std::mutex> lk(g_port_mutex);
        if (away) {
            g_hold_row = -1;
            stop_port_locked();
            g_session = false;
            return;
        }
        if (row < 0) {
            if (g_port.is_open() && sent != 0) {
                uint8_t c[32];
                g_port.send(c, rigp::tach_cmd(0, c));
                sent = 0;
                say(L"Stopped. The needle is back at 0.", true);
            }
            if (g_port.is_open()) g_port.drain();
            continue;
        }
        if (!g_port.is_open()) {
            say(L"Connecting to " + wstring(port.begin(), port.end()) + L"...", true);
            if (!g_port.open_quick(port, baud)) {
                const std::string e = g_port.error;
                say(wstring(e.begin(), e.end()), false);
                g_hold_row = -1;
                g_session = false;
                return;
            }
            sent = -1;
        }
        const int hz = g_want_hz.load();
        if (hz != sent) {
            uint8_t c[32];
            if (!g_port.send(c, rigp::tach_cmd(hz, c))) {
                say(L"Writing to the board failed; press Hold again.", false);
                g_port.close();
                g_hold_row = -1;
                continue;
            }
            sent = hz;
            say(L"Holding " + std::to_wstring(row * 1000) + L" rpm (" + std::to_wstring(hz) + L" Hz). Move that row's slider to put the needle on the mark; "
                L"press Holding to stop.", true);
        }
        g_port.drain();
    }
}
void hold_toggle(int row) {
    if (g_testing.load() || g_game) return;
    g_hold_row = g_hold_row.load() == row ? -1 : row;
    g_tab_visible = true;
    if (!g_session.exchange(true)) std::thread(hold_worker).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}
void test() {
    if (g_testing.exchange(true)) return;
    const std::string port = narrow(get(L"rig_port").empty() ? L"COM3" : get(L"rig_port"));
    const int baud = num(L"rig_baud", 115200) == 19200 ? 19200 : 115200, cyl = num(L"rig_cylinders", 4), gauge = num(L"rig_tach_max", 11000);
    const int bright = num(L"rig_bright", 7), rot = num(L"rig_rotate", 0) & 3;
    const bool lr = num(L"rig_mirror_lr", 0) != 0, ud = num(L"rig_mirror_ud", 0) != 0;
    const bool tach = num(L"rig_tach", 1) != 0, matrix = num(L"rig_matrix", 1) != 0;
    const rigp::TachCal tc = tach_cal();
    say(L"Connecting to " + wstring(port.begin(), port.end()) + L"...", true);
    std::thread([=] {
        rigp::Port p;
        if (!p.open(port, baud)) {
            const std::string e = p.error;
            say(wstring(e.begin(), e.end()), false);
            g_testing = false;
            return;
        }
        say(L"Testing: the needle sweeps up and down while the matrix counts R, N, 1-9.", true);
        uint8_t c[32];
        const int steps = 120;  // 6 s at 20 updates a second
        for (int i = 0; i <= steps; i++) {
            const float t = (float)i / steps, up = t < 0.5f ? t * 2 : (1 - t) * 2;
            if (tach) p.send(c, rigp::tach_cmd(rigp::tach_hz(up * gauge, (float)gauge, cyl, gauge, false, tc), c));
            if (matrix) {
                uint8_t rows[8];
                rigp::glyph(-1 + (int)(t * 11), rows);  // R, N, 1 .. 9
                rigp::rotate(rows, rot);
                rigp::mirror(rows, lr, ud);
                p.send(c, rigp::matrix_cmd(rows, bright, c));
            }
            p.drain();
            Sleep(50);
        }
        uint8_t dark[8] = {};
        if (tach) p.send(c, rigp::tach_cmd(0, c));
        if (matrix) p.send(c, rigp::matrix_cmd(dark, bright, c));
        Sleep(100);
        p.close();
        wchar_t m[160];
        swprintf(m, 160, L"Board answered (firmware '%c') and the test ran. If the gear looked turned, change Rotation.", p.version ? p.version : L'?');
        say(m, true);
        g_testing = false;
    }).detach();
}

// The gear as the matrix will show it: 8 x 8 dots, with the rotation.
void draw_matrix(float x, float y, float cell, int gear) {
    uint8_t rows[8];
    rigp::glyph(gear, rows);
    rigp::rotate(rows, num(L"rig_rotate", 0) & 3);
    rigp::mirror(rows, num(L"rig_mirror_lr", 0) != 0, num(L"rig_mirror_ud", 0) != 0);
    rrect(x - 6, y - 6, cell * 8 + 12, cell * 8 + 12, 8, rgb(8, 10, 12));
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++) circle(x + c * cell + cell / 2, y + r * cell + cell / 2, cell * 0.36f, rows[r] >> (7 - c) & 1 ? rgb(255, 60, 40) : rgb(40, 22, 20));
}

float draw(float x, float y) {
    if (!has_cap("rig_tach_max")) {
        text(L"This GT6.exe can't drive rig devices. Update the game build to use this tab.", x, y, kCW, 34, F_BODY, C_MUTED);
        return y + 44;
    }
    const float lx = x + 14, cx = x + 190, cw = 330;
    auto row_label = [&](float ry, const wchar_t* s, const wchar_t* sub = L"") { hudp::label(lx, ry, s, sub); };

    // the board
    float top = y;
    rrect(x, y, kCW, 34 + 40 + 42 + 42 + 44, 12, C_CARD);
    draw_section(L"Dash board on a COM port (SimHub's Arduino firmware, no SimHub needed)", x + 14, y + 10);
    const bool use = on(L"rig");
    hudp::tick(x + 6, y + 34, kCW - 12, use, L"The game drives the tachometer and gear display itself", false, [use] { set_value(L"rig", use ? L"0" : L"1"); },
               [use] { set_value(L"rig", use ? L"0" : L"1"); });
    y += 74;
    row_label(y, L"Port");
    {
        std::vector<Choice> items;
        const wstring cur = get(L"rig_port").empty() ? L"COM3" : get(L"rig_port");
        bool have = false;
        for (auto& p : ports()) items.push_back({p.name + L"  " + p.desc, p.name}), have = have || p.name == cur;
        if (!have) items.push_back({cur + L"  (not connected)", cur});
        hudp::seg(cx, y, std::min(kCW - 204, 170.0f * items.size()), L"rig_port", items, L"COM3");
    }
    y += 42;
    row_label(y, L"Speed");
    hudp::seg(cx, y, cw, L"rig_baud", {{L"115200 (as SimHub)", L"115200"}, {L"19200", L"19200"}}, L"115200");
    y += 42;
    {
        const bool busy = g_testing.load() || g_game || g_hold_row.load() >= 0;
        button(g_testing ? L"Testing..." : L"Test the board", lx, y, 170, 34, [busy] {
            if (!busy) test();
        });
        std::lock_guard<std::mutex> lk(g_msg_mutex);
        const wstring m = g_game ? L"The game is running and has the port." : g_msg.empty() ? L"Close SimHub first: only one program can have the port." : g_msg;
        text(m, lx + 184, y, kCW - 210, 34, F_SMALL, g_game || g_msg.empty() || g_msg_ok ? C_MUTED : C_AMBER, DT_LEFT | DT_VCENTER | DT_WORDBREAK);
    }
    y = top + 34 + 40 + 42 + 42 + 44 + 10;

    // the tachometer
    top = y;
    const float th = 34 + 40 + 42 * 5 + 40 + 40 * 12 + 42 + 8;
    rrect(x, y, kCW, th, 12, C_CARD);
    draw_section(L"Tachometer gauge", x + 14, y + 10);
    const bool tach = num(L"rig_tach", 1) != 0;
    hudp::tick(x + 6, y + 34, kCW - 12, tach, L"Drive the needle from the engine's rpm", false, [tach] { set_value(L"rig_tach", tach ? L"0" : L"1"); },
               [tach] { set_value(L"rig_tach", tach ? L"0" : L"1"); });
    y += 74;
    row_label(y, L"Cylinders", L"the gauge's setting");
    hudp::range(cx, y, cw - 90, L"rig_cylinders", 1, 12, 1, 4, L"");
    y += 42;
    row_label(y, L"Gauge maximum");
    hudp::range(cx, y, cw - 90, L"rig_tach_max", 4000, 16000, 500, 11000, L" rpm");
    y += 42;
    row_label(y, L"Needle");
    hudp::seg(cx, y, cw + 60, L"rig_tach_stretch", {{L"Real rpm (as the car)", L"0"}, {L"Car's range over the gauge", L"1"}}, L"0");
    y += 42;
    // calibration: an overall trim, and a scale at 0/25/50/75/100 % of the gauge, each with a Hold button
    row_label(y, L"Smoothing", L"steadier needle, a little later");
    hudp::range(cx, y, cw - 90, L"rig_tach_smooth", 0, 400, 20, 0, L" ms");
    y += 42;
    row_label(y, L"Calibration", L"whole gauge");
    hudp::range(cx, y, cw - 90, L"rig_tach_cal", 80, 120, 1, 100, L"%");
    y += 42;
    text(L"Fine tuning every 1,000 rpm: press Hold, read the needle, then add rpm if it reads low or take some off if it reads high. 0 = no change; "
         L"in between two points it blends from one to the next.",
         lx, y, kCW - 28, 36, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    y += 40;
    {
        const bool busy = g_testing.load() || g_game;
        // the held row's tone with the settings as they are now: the worker sends it when it changes (live adjust)
        if (const int held = g_hold_row.load(); held >= 0)
            g_want_hz = rigp::tach_floor(rigp::gauge_hz((float)(held * 1000), num(L"rig_cylinders", 4), num(L"rig_tach_max", 11000), tach_cal()));
        for (int i = 0; i < rigp::TACH_POINTS; i++) {
            const int rpm = i * 1000;
            wchar_t lab[32];
            swprintf(lab, 32, L"%d,%03d rpm", rpm / 1000, rpm % 1000);
            if (rpm == 0) swprintf(lab, 32, L"0 rpm");
            text(lab, lx, y, 160, 34, F_BODY, C_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            hudp::range(cx, y, cw - 90, L"rig_tach_cal_" + std::to_wstring(i), -500, 500, 10, 0, L" rpm");
            if (i > 0) {
                const bool holding = g_hold_row.load() == i;
                if (holding) rrect(cx + cw + 26, y - 4, 108, 40, 9, hudp::C_TEAL);  // (a ring round the row that is holding)
                button(holding ? L"Holding" : L"Hold", cx + cw + 30, y, 100, 32, [i, busy] {
                    if (!busy) hold_toggle(i);
                });
            }
            y += 40;
        }
        button(L"Reset all", cx, y, 120, 32, [] {
            for (int i = 0; i < rigp::TACH_POINTS; i++) g_cfg.erase(L"rig_tach_cal_" + std::to_wstring(i));
            g_cfg.erase(L"rig_tach_cal");
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        });
        y += 42;
    }
    y = top + th + 10;

    // the gear matrix
    top = y;
    const float mh = 34 + 40 + 42 * 4 + 16;
    rrect(x, y, kCW, mh, 12, C_CARD);
    draw_section(L"Gear display (8x8 matrix)", x + 14, y + 10);
    const bool mat = num(L"rig_matrix", 1) != 0;
    hudp::tick(x + 6, y + 34, kCW - 140, mat, L"Show R, N, 1-9", false, [mat] { set_value(L"rig_matrix", mat ? L"0" : L"1"); },
               [mat] { set_value(L"rig_matrix", mat ? L"0" : L"1"); });
    y += 74;
    row_label(y, L"Brightness");
    hudp::range(cx, y, cw - 90, L"rig_bright", 0, 15, 1, 7, L"");
    y += 42;
    row_label(y, L"Rotation");
    hudp::seg(cx, y, cw, L"rig_rotate", {{L"0°", L"0"}, {L"90°", L"1"}, {L"180°", L"2"}, {L"270°", L"3"}}, L"0");
    y += 42;
    row_label(y, L"Mirror");
    {
        const bool lr = num(L"rig_mirror_lr", 0) != 0, ud = num(L"rig_mirror_ud", 0) != 0;
        hudp::tick(cx - 8, y + 2, 160, lr, L"Left-right", false, [lr] { set_value(L"rig_mirror_lr", lr ? L"0" : L"1"); }, [lr] { set_value(L"rig_mirror_lr", lr ? L"0" : L"1"); });
        hudp::tick(cx + 160, y + 2, 160, ud, L"Up-down", false, [ud] { set_value(L"rig_mirror_ud", ud ? L"0" : L"1"); }, [ud] { set_value(L"rig_mirror_ud", ud ? L"0" : L"1"); });
    }
    y += 42;
    row_label(y, L"Shift blink", L"% of the car's max rpm");
    hudp::range(cx, y, cw - 90, L"rig_blink", 50, 100, 1, 92, L"%");
    draw_matrix(x + kCW - 120, top + 40, 12, 4);
    text(L"as the board shows 4", x + kCW - 150, top + 40 + 104, 150, 20, F_SMALL, C_DIM, DT_CENTER | DT_SINGLELINE);
    y = top + mh + 10;
    text(L"At 100% the gear never blinks. The game opens the port at the first race and keeps it until it closes, so SimHub can't use the board while the game runs.",
         x, y, kCW, 40, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    return y + 48;
}

}  // namespace rigui
