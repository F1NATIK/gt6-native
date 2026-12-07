// sys_io: game pads (XInput controller 0 -> PS3 pad 0, keyboard fallback), keyboard and mouse (none).
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/freelook.h"
#include "core/hle.h"
#include "core/hud.h"
#include "core/live_settings.h"
#include "core/rewind.h"
#include "rsx/rsx.h"

bool osk_blocks_pad(bool any_button_down);  // cellOskDialog.cpp

namespace {

struct XState {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD, XState*);
PFN_XInputGetState g_xinput;
u32 g_max_connect = 1;
bool g_pad_init;

void load_xinput() {
    static bool tried;
    if (tried) return;
    tried = true;
    const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"};
    for (auto d : dlls)
        if (HMODULE h = LoadLibraryW(d)) {
            g_xinput = (PFN_XInputGetState)(void*)GetProcAddress(h, "XInputGetState");
            if (g_xinput) return;
        }
}

struct Pad {
    u16 d1 = 0, d2 = 0;
    u8 lx = 128, ly = 128, rx = 128, ry = 128;
    u8 press[12] = {};
    bool connected = false;
};

bool key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

// Testing aid: GT6_AUTOPAD="15:start,17.5:cross,30:r2:8,40:cross:0.5:10:3,..." holds a button for
// 150 ms (or the given seconds, optionally repeated count times every n seconds) at each time
// (seconds after the first pad read, or with GT6_AUTOPAD_FROM=menu after the first menu text).
// Names: start select cross circle square triangle up down left right l1 r1 l2 r2.
// Testing aid: GT6_AUTOPAD_LIVE=<file>: lines added to the file while the game runs act at once: a button name
// (as GT6_AUTOPAD's, optionally "name:seconds" to hold it) or "shot" (the next frame as triple_shot_<100000+n>.bmp, with
// GT6_TRIPLE_SHOT set). Lets a measuring script walk menus step by step without the keyboard.
static std::atomic<int> g_live_shots;
static int g_live_shot_n;
int live_shot_take() {  // a shot asked for: its number, else 0 (autopad_live_shot, below the namespace)
    if (g_live_shots.load(std::memory_order_relaxed) <= 0) return 0;
    g_live_shots.fetch_sub(1);
    return ++g_live_shot_n;
}
static void autopad_live(Pad& p, const char* file) {
    struct Held {
        u64 until;
        bool d2;
        u16 bit;
    };
    static std::vector<Held> held;
    static long offset;
    static u64 next_poll;
    static std::string partial;
    const u64 now = host_time_us();
    if (now >= next_poll) {
        next_poll = now + 200000;
        if (FILE* f = fopen(file, "rb")) {
            fseek(f, 0, SEEK_END);
            const long end = ftell(f);
            if (end < offset) offset = 0;  // (rewritten)
            if (end > offset) {
                std::string s(end - offset, '\0');
                fseek(f, offset, SEEK_SET);
                s.resize(fread(&s[0], 1, s.size(), f));
                offset += (long)s.size();
                partial += s;
                size_t nl;
                while ((nl = partial.find('\n')) != std::string::npos) {
                    std::string line = partial.substr(0, nl);
                    partial.erase(0, nl + 1);
                    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                    if (line.empty()) continue;
                    if (line == "shot") {
                        g_live_shots.fetch_add(1);
                        LOGI("autopad live: shot");
                        continue;
                    }
                    double hold = 0.15;
                    size_t c = line.find(':');
                    if (c != std::string::npos) hold = atof(line.c_str() + c + 1), line.resize(c);
                    static const struct { const char* n; bool d2; u16 bit; } map[] = {
                        {"start", false, 0x08}, {"select", false, 0x01}, {"up", false, 0x10}, {"down", false, 0x40},
                        {"left", false, 0x80}, {"right", false, 0x20}, {"cross", true, 0x40}, {"circle", true, 0x20},
                        {"square", true, 0x80}, {"triangle", true, 0x10}, {"l1", true, 0x04}, {"r1", true, 0x08},
                        {"l2", true, 0x01}, {"r2", true, 0x02}};
                    bool found = false;
                    for (auto& m : map)
                        if (line == m.n) held.push_back({now + (u64)(hold * 1e6), m.d2, m.bit}), found = true;
                    LOGI("autopad live: %s %.2f s%s", line.c_str(), hold, found ? "" : " (unknown)");
                }
            }
            fclose(f);
        }
    }
    for (size_t i = 0; i < held.size();) {
        if (now >= held[i].until) {
            held.erase(held.begin() + i);
            continue;
        }
        (held[i].d2 ? p.d2 : p.d1) |= held[i].bit;
        i++;
    }
}

void autopad(Pad& p) {
    static const char* live = getenv("GT6_AUTOPAD_LIVE");
    if (live) autopad_live(p, live);
    struct Press {
        double t;
        bool d2;
        u16 bit;
        double hold;
        bool logged;
    };
    static std::vector<Press> presses = [] {
        std::vector<Press> v;
        const char* e = getenv("GT6_AUTOPAD");
        if (!e) return v;
        std::string s = e;
        size_t i = 0;
        while (i < s.size()) {
            size_t j = s.find(',', i);
            std::string item = s.substr(i, j == std::string::npos ? std::string::npos : j - i);
            i = j == std::string::npos ? s.size() : j + 1;
            size_t c = item.find(':');
            if (c == std::string::npos) continue;
            std::string name = item.substr(c + 1);
            // "t:button:seconds" holds the button longer; "t:button:seconds:count:every" repeats it
            double hold = 0.15, every = 0;
            int count = 1;
            size_t c2 = name.find(':');
            if (c2 != std::string::npos) {
                const char* p = name.c_str() + c2 + 1;
                hold = atof(p);
                if (const char* q = strchr(p, ':')) {
                    count = std::max(1, atoi(q + 1));
                    if (const char* r = strchr(q + 1, ':')) every = atof(r + 1);
                }
                name.resize(c2);
            }
            static const struct { const char* n; bool d2; u16 bit; } map[] = {
                {"start", false, 0x08}, {"select", false, 0x01}, {"up", false, 0x10}, {"down", false, 0x40},
                {"left", false, 0x80}, {"right", false, 0x20}, {"cross", true, 0x40}, {"circle", true, 0x20},
                {"square", true, 0x80}, {"triangle", true, 0x10}, {"l1", true, 0x04}, {"r1", true, 0x08},
                {"l2", true, 0x01}, {"r2", true, 0x02}};
            for (auto& m : map)
                if (name == m.n)
                    for (int k = 0; k < count; k++) v.push_back({atof(item.c_str()) + k * every, m.d2, m.bit, hold, false});
        }
        return v;
    }();
    if (presses.empty()) return;
    static u64 start = host_time_us();
    static const char* from = getenv("GT6_AUTOPAD_FROM");
    u64 epoch = from && !strcmp(from, "menu") ? rsx::g_gcm.first_text_us.load() : start;
    if (!epoch) return;
    double now = (host_time_us() - epoch) / 1e6;
    for (auto& pr : presses)
        if (now >= pr.t && now < pr.t + pr.hold) {
            (pr.d2 ? p.d2 : p.d1) |= pr.bit;
            if (!pr.logged) LOGI("autopad: %s %02x at %.2f s", pr.d2 ? "d2" : "d1", pr.bit, now);
            pr.logged = true;
        }
}

Pad read_pad() {
    Pad p;
    load_xinput();
    XState xs{};
    if (g_xinput && g_xinput(0, &xs) == 0) {
        p.connected = true;
        WORD b = xs.buttons;
        if (b & 0x0001) p.d1 |= 0x10;   // up
        if (b & 0x0002) p.d1 |= 0x40;   // down
        if (b & 0x0004) p.d1 |= 0x80;   // left
        if (b & 0x0008) p.d1 |= 0x20;   // right
        if (b & 0x0010) p.d1 |= 0x08;   // start
        if (b & 0x0020) p.d1 |= 0x01;   // back -> select
        if (b & 0x0040) p.d1 |= 0x02;   // L3
        if (b & 0x0080) p.d1 |= 0x04;   // R3
        if (b & 0x0100) p.d2 |= 0x04;   // LB -> L1
        if (b & 0x0200) p.d2 |= 0x08;   // RB -> R1
        if (b & 0x1000) p.d2 |= 0x40;   // A -> cross
        if (b & 0x2000) p.d2 |= 0x20;   // B -> circle
        if (b & 0x4000) p.d2 |= 0x80;   // X -> square
        if (b & 0x8000) p.d2 |= 0x10;   // Y -> triangle
        if (xs.lt > 30) p.d2 |= 0x01;   // L2
        if (xs.rt > 30) p.d2 |= 0x02;   // R2
        auto ax = [](SHORT v) { return (u8)((v + 32768) >> 8); };
        p.lx = ax(xs.lx);
        p.ly = (u8)(255 - ax(xs.ly));
        p.rx = ax(xs.rx);
        p.ry = (u8)(255 - ax(xs.ry));
        p.press[10] = xs.lt;  // L2
        p.press[11] = xs.rt;  // R2
    } else if (GetForegroundWindow() == FindWindowW(L"GT6Native", nullptr)) {
        // keyboard: arrows, Enter=start, Backspace=select, Z/X/C/V = cross/circle/square/triangle, A/S = L2/R2
        p.connected = true;
        if (key(VK_UP)) p.d1 |= 0x10;
        if (key(VK_DOWN)) p.d1 |= 0x40;
        if (key(VK_LEFT)) p.d1 |= 0x80;
        if (key(VK_RIGHT)) p.d1 |= 0x20;
        if (key(VK_RETURN)) p.d1 |= 0x08;
        if (key(VK_BACK)) p.d1 |= 0x01;
        if (key('Z')) p.d2 |= 0x40;
        if (key('X')) p.d2 |= 0x20;
        if (key('C')) p.d2 |= 0x80;
        if (key('V')) p.d2 |= 0x10;
        if (key('Q')) p.d2 |= 0x04;
        if (key('E')) p.d2 |= 0x08;
        if (key('A')) { p.d2 |= 0x01; p.press[10] = 255; }
        if (key('S')) { p.d2 |= 0x02; p.press[11] = 255; }
    } else {
        p.connected = true;
    }
    autopad(p);
    if (live_menu_blocks_pad() || osk_blocks_pad(p.d1 || p.d2)) {  // the settings panel or the on-screen keyboard has the controls
        p.d1 = p.d2 = 0;
        p.lx = p.ly = p.rx = p.ry = 128;
        p.press[10] = p.press[11] = 0;
    }
    freelook_pad(p.rx, p.ry);
    hud_pad(p.d1);
    rewind_pad(p.d1, p.d2);  // (L1 / R1 in a race's pause: core/rewind.cpp)
    // Pressure, in libpad's order after the sticks: right left up down, triangle circle cross square, L1 R1 L2 R2
    // (button[8..19]). L1/R1 come before L2/R2 here, the other way round from digital2's bits.
    p.press[0] = p.d1 & 0x20 ? 255 : 0;  // right
    p.press[1] = p.d1 & 0x80 ? 255 : 0;  // left
    p.press[2] = p.d1 & 0x10 ? 255 : 0;  // up
    p.press[3] = p.d1 & 0x40 ? 255 : 0;  // down
    p.press[4] = p.d2 & 0x10 ? 255 : 0;  // triangle
    p.press[5] = p.d2 & 0x20 ? 255 : 0;  // circle
    p.press[6] = p.d2 & 0x40 ? 255 : 0;  // cross
    p.press[7] = p.d2 & 0x80 ? 255 : 0;  // square
    p.press[8] = p.d2 & 0x04 ? 255 : 0;  // L1
    p.press[9] = p.d2 & 0x08 ? 255 : 0;  // R1
    if ((p.d2 & 0x01) && !p.press[10]) p.press[10] = 255;  // L2 / R2 pressed digitally (autopad)
    if ((p.d2 & 0x02) && !p.press[11]) p.press[11] = 255;
    // Testing aid: GT6_PAD_TRACE=1 logs each change of what the game is given (shoulders and triggers)
    static const bool trace = getenv("GT6_PAD_TRACE") != nullptr;
    static u64 last = ~0ull;
    const u64 now = (u64)(p.d2 & 0x0f) | (u64)p.press[8] << 8 | (u64)p.press[9] << 16 | (u64)p.press[10] << 24 | (u64)p.press[11] << 32;
    if (trace && now != last) {
        last = now;
        LOGI("pad: d2 L2=%d R2=%d L1=%d R1=%d | press L1=%u R1=%u L2=%u R2=%u", !!(p.d2 & 0x01), !!(p.d2 & 0x02), !!(p.d2 & 0x04),
             !!(p.d2 & 0x08), p.press[8], p.press[9], p.press[10], p.press[11]);
    }
    return p;
}

}  // namespace

int autopad_live_shot() { return live_shot_take(); }  // (rsx/vk/vk_core.cpp)

// The controller's XInput buttons and left stick as they are, for the on-screen keyboard (cellOskDialog.cpp).
u32 pad_raw_state(short* lx, short* ly) {
    load_xinput();
    XState xs{};
    *lx = *ly = 0;
    if (!g_xinput || g_xinput(0, &xs) != 0) return 0;
    *lx = xs.lx;
    *ly = xs.ly;
    return xs.buttons;
}

HLE(sys_io, cellPadInit) {
    g_max_connect = std::max<u32>(1, ARG32(0));
    g_pad_init = true;
    load_xinput();
    RET(0);
}
HLE(sys_io, cellPadEnd) {
    g_pad_init = false;
    RET(0);
}
HLE(sys_io, cellPadClearBuf) { RET(0); }
HLE(sys_io, cellPadGetInfo2) {
    u32 info = ARG32(0);
    memset(vm_ptr(info), 0, 4 * 3 + 7 * 4 * 4);
    Pad p = read_pad();
    vm_w32(info + 0, g_max_connect);
    vm_w32(info + 4, p.connected ? 1 : 0);
    vm_w32(info + 8, 0);
    vm_w32(info + 12, p.connected ? 0x1 : 0);         // port_status[0]: CONNECTED
    vm_w32(info + 12 + 28, 0x2 | 0x4);                // port_setting[0]: PRESS_ON | SENSOR_ON
    vm_w32(info + 12 + 56, 0x1 | 0x2 | 0x4 | 0x8);    // capability: PS3 conformity, press, sensor, hp analog stick
    vm_w32(info + 12 + 84, 0);                        // device type: standard
    RET(0);
}
HLE(sys_io, cellPadGetInfo) {
    u32 info = ARG32(0);
    memset(vm_ptr(info), 0, 12 + 127 * 2 * 2 + 127);  // CellPadInfo: vendor_id/product_id u16[127], status u8[127]
    Pad p = read_pad();
    vm_w32(info + 0, g_max_connect);
    vm_w32(info + 4, p.connected ? 1 : 0);
    vm_w8(info + 12 + 127 * 4, p.connected ? 1 : 0);
    RET(0);
}
HLE(sys_io, cellPadGetData) {
    u32 port = ARG32(0), data = ARG32(1);
    if (port > 0) {
        vm_w32(data, 0);
        RET(0);
    }
    Pad p = read_pad();
    memset(vm_ptr(data), 0, 4 + 64 * 2);
    vm_w32(data, 24);
    vm_w16(data + 4 + 2 * 2, p.d1);
    vm_w16(data + 4 + 3 * 2, p.d2);
    vm_w16(data + 4 + 4 * 2, p.rx);
    vm_w16(data + 4 + 5 * 2, p.ry);
    vm_w16(data + 4 + 6 * 2, p.lx);
    vm_w16(data + 4 + 7 * 2, p.ly);
    for (int i = 0; i < 12; i++) vm_w16(data + 4 + (8 + i) * 2, p.press[i]);
    for (int i = 20; i < 24; i++) vm_w16(data + 4 + i * 2, 512);  // sensors at rest
    // header word: 7 in bits 4-7 and the length in pairs of entries (GT6 drops packets without it)
    vm_w16(data + 4 + 0 * 2, 0x0000);
    vm_w16(data + 4 + 1 * 2, 0x0070 | (24 / 2));
    RET(0);
}
HLE(sys_io, cellPadGetDataExtra) {
    vm_w32(ARG32(1), 0);  // device type standard
    u32 data = ARG32(2);
    Pad p = read_pad();
    memset(vm_ptr(data), 0, 4 + 64 * 2);
    vm_w32(data, 24);
    vm_w16(data + 4 + 1 * 2, 0x0070 | (24 / 2));
    vm_w16(data + 4 + 2 * 2, p.d1);
    vm_w16(data + 4 + 3 * 2, p.d2);
    vm_w16(data + 4 + 4 * 2, p.rx);
    vm_w16(data + 4 + 5 * 2, p.ry);
    vm_w16(data + 4 + 6 * 2, p.lx);
    vm_w16(data + 4 + 7 * 2, p.ly);
    RET(0);
}
HLE(sys_io, cellPadGetCapabilityInfo) {
    memset(vm_ptr(ARG32(1)), 0, 32 * 4);
    vm_w32(ARG32(1), 0x1 | 0x2 | 0x4 | 0x8);
    RET(0);
}
HLE(sys_io, cellPadSetPortSetting) { RET(0); }
HLE(sys_io, cellPadInfoPressMode) { RET(1); }
HLE(sys_io, cellPadInfoSensorMode) { RET(1); }
HLE(sys_io, cellPadSetPressMode) { RET(0); }
HLE(sys_io, cellPadSetSensorMode) { RET(0); }
HLE(sys_io, cellPadSetActDirect) { RET(0); }
HLE(sys_io, cellPadLddRegisterController) { RET(0x80121107); }  // no custom controllers
HLE(sys_io, cellPadLddGetPortNo) { RET(0x80121107); }
HLE(sys_io, cellPadLddUnregisterController) { RET(0); }
HLE(sys_io, cellPadLddDataInsert) { RET(0); }
HLE(sys_io, cellPadPeriphGetInfo) {
    memset(vm_ptr(ARG32(0)), 0, 12 + 7 * 4 * 6);  // CellPadPeriphInfo
    vm_w32(ARG32(0), g_max_connect);
    vm_w32(ARG32(0) + 4, 1);
    vm_w32(ARG32(0) + 12, 1);
    RET(0);
}

// keyboard / mouse: none connected
HLE(sys_io, cellKbInit) { RET(0); }
HLE(sys_io, cellKbEnd) { RET(0); }
HLE(sys_io, cellKbClearBuf) { RET(0); }
HLE(sys_io, cellKbGetInfo) {
    memset(vm_ptr(ARG32(0)), 0, 12 + 127);  // CellKbInfo: status is u8[127]
    vm_w32(ARG32(0), 2);
    RET(0);
}
HLE(sys_io, cellKbRead) {
    vm_w32(ARG32(1) + 8, 0);  // len = 0
    RET(0);
}
HLE(sys_io, cellKbSetCodeType) { RET(0); }
HLE(sys_io, cellKbSetReadMode) { RET(0); }
HLE(sys_io, cellKbSetLEDStatus) { RET(0); }
HLE(sys_io, cellKbGetConfiguration) {
    memset(vm_ptr(ARG32(1)), 0, 12);
    RET(0);
}
HLE(sys_io, cellMouseInit) { RET(0); }
HLE(sys_io, cellMouseEnd) { RET(0); }
HLE(sys_io, cellMouseClearBuf) { RET(0); }
HLE(sys_io, cellMouseGetInfo) {
    memset(vm_ptr(ARG32(0)), 0, 12 + 127 * 2 * 2 + 127);  // CellMouseInfo
    vm_w32(ARG32(0), 2);
    RET(0);
}
HLE(sys_io, cellMouseGetData) {
    memset(vm_ptr(ARG32(1)), 0, 6);
    RET(0);
}
HLE(sys_io, cellMouseGetDataList) {
    vm_w32(ARG32(1), 0);
    RET(0);
}
HLE(sys_io, cellMouseInfoTabletMode) { RET(0); }
HLE(sys_io, cellMouseSetTabletMode) { RET(0); }
