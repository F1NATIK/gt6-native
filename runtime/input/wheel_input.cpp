#include "input/wheel_input.h"

#include <windows.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "core/settings.h"

namespace {

// Where a value comes from: "0EB7:183B:x", "0483:0526:b3", "0EB7:0006:h0u" (a hat direction).
// An axis can end in ":i" to invert it. Empty = not bound.
struct Source {
    u16 vid = 0, pid = 0;
    char kind = 0;  // 'a' axis, 'b' button, 'h' hat
    int index = 0;  // axis 0-7 (x y z rx ry rz s0 s1), button number, hat number
    int hat_dir = 0;  // hundredths of a degree: 0 up, 9000 right, 18000 down, 27000 left
    bool invert = false;
};

struct AxisCfg {
    Source src;
    int min = 0, max = 65535;  // calibration in the device's 0-65535 range
    int deadzone = 0;          // percent: pedals at the released end, steering around the centre
};

// The G27's buttons. Bits 0-3 of byte 0 are the hat; these go in bits 4-7 of byte 0, then byte 1.
enum { BTN_COUNT = 12 };
const char* const kBtnNames[BTN_COUNT] = {"cross", "square", "circle", "triangle", "paddle_right", "paddle_left",
                                          "r2", "l2", "select", "start", "r3", "l3"};

const int kBindsPerAction = 2;
struct Config {
    bool enabled = false;
    AxisCfg steer, accel, brake, clutch;
    int rotation = 900;       // degrees lock to lock the game sees as full steering
    int device_range = 1080;  // degrees lock to lock the wheelbase reports over its whole axis
    Source btn[BTN_COUNT][kBindsPerAction];
    Source shift_up[kBindsPerAction], shift_down[kBindsPerAction];  // two sets, both always active
    Source hat[4];  // up right down left
    Source gear[7];  // H pattern 1-6, then reverse
    bool h_shifter = false;
    // Force feedback on the steering device. Off unless asked for; ffb_cap is a hard limit whatever the game asks.
    bool ffb = false, ffb_invert = false;
    int ffb_gain = 15, ffb_cap = 30;  // percent of the wheelbase's full force
    // A direct drive base shows what a G27's gears hid: 60 steps a second, a small jump across zero, and
    // no friction to calm the wheel. ffb_smooth is a time constant in ms, ffb_damper a percent of full force.
    int ffb_smooth = 15, ffb_damper = 10;
};
Config g_cfg;

// What the game last asked for, set from its output reports and applied on the polling thread
std::atomic<int> g_force{0x80};    // the G27's constant force: 0x80 none
std::atomic<int> g_spring_k{0};    // the G27's centring spring, 0-15 (0 off)
std::atomic<u64> g_last_report_ms;  // the game stopped reading: treat as stalled and let the wheel go

struct Device {
    u16 vid, pid;
    GUID instance;
    IDirectInputDevice8W* di;
    DIJOYSTATE2 state;
    DWORD buttons;
    bool ok;
    bool live;  // it has reported a change: until then DirectInput shows made-up values (pedals at 50%)
};
std::vector<Device> g_devs;
std::mutex g_mtx;  // guards g_devs' states while the report is built
std::atomic<bool> g_started;
IDirectInput8W* g_di;
HWND g_hwnd;

bool parse_source(const std::string& v, Source& s) {
    unsigned vid, pid;
    char tail[16] = {};
    if (sscanf(v.c_str(), "%x:%x:%15s", &vid, &pid, tail) != 3) return false;
    s.vid = (u16)vid;
    s.pid = (u16)pid;
    std::string t = tail;
    size_t c = t.find(':');
    if (c != std::string::npos) {
        s.invert = t.substr(c + 1) == "i";
        t.resize(c);
    }
    static const char* const axes[8] = {"x", "y", "z", "rx", "ry", "rz", "s0", "s1"};
    for (int i = 0; i < 8; i++)
        if (t == axes[i]) {
            s.kind = 'a';
            s.index = i;
            return true;
        }
    if (t[0] == 'b') {
        s.kind = 'b';
        s.index = atoi(t.c_str() + 1);
        return true;
    }
    if (t[0] == 'h' && t.size() >= 3) {
        s.kind = 'h';
        s.index = t[1] - '0';
        s.hat_dir = t[2] == 'u' ? 0 : t[2] == 'r' ? 9000 : t[2] == 'd' ? 18000 : 27000;
        return true;
    }
    return false;
}

void load_config() {
    Config& c = g_cfg;
    if (const char* e = getenv("GT6_WHEEL")) c.enabled = atoi(e) != 0;
    FILE* f = fopen(settings_default_path().c_str(), "rb");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string l = line;
        while (!l.empty() && strchr(" \t\r\n", l.back())) l.pop_back();
        size_t eq = l.find('=');
        if (l.compare(0, 6, "wheel_") != 0 || eq == std::string::npos) continue;
        std::string k = l.substr(6, eq - 6), v = l.substr(eq + 1);
        int n = atoi(v.c_str());
        auto axis = [&](const char* name, AxisCfg& a) {
            std::string b = name;
            if (k == b) parse_source(v, a.src);
            else if (k == b + "_min") a.min = n;
            else if (k == b + "_max") a.max = n;
            else if (k == b + "_deadzone") a.deadzone = n;
        };
        axis("steer", c.steer);
        axis("accel", c.accel);
        axis("brake", c.brake);
        axis("clutch", c.clutch);
        if (k == "enabled" && !getenv("GT6_WHEEL")) c.enabled = n != 0;
        else if (k == "rotation" && n > 0) c.rotation = n;
        else if (k == "device_range" && n > 0) c.device_range = n;
        else if (k == "h_shifter") c.h_shifter = n != 0;
        else if (k == "ffb") c.ffb = n != 0;
        else if (k == "ffb_invert") c.ffb_invert = n != 0;
        else if (k == "ffb_gain") c.ffb_gain = n;
        else if (k == "ffb_cap") c.ffb_cap = n;
        else if (k == "ffb_smooth") c.ffb_smooth = n;
        else if (k == "ffb_damper") c.ffb_damper = n;
        for (int s = 0; s < kBindsPerAction; s++) {
            std::string num = std::to_string(s + 1);
            if (k == "shift_up_" + num) parse_source(v, c.shift_up[s]);
            if (k == "shift_down_" + num) parse_source(v, c.shift_down[s]);
            for (int b = 0; b < BTN_COUNT; b++)
                if (k == std::string("btn_") + kBtnNames[b] + "_" + num) parse_source(v, c.btn[b][s]);
        }
        static const char* const hats[4] = {"up", "right", "down", "left"};
        for (int h = 0; h < 4; h++)
            if (k == std::string("btn_") + hats[h]) parse_source(v, c.hat[h]);
        for (int g = 0; g < 7; g++)
            if (k == "gear_" + (g < 6 ? std::to_string(g + 1) : std::string("r"))) parse_source(v, c.gear[g]);
    }
    fclose(f);
}

const Device* find_dev(const Source& s) {
    // A wheelbase can appear twice under one ID (the DD1 does): the one with the most buttons is the real one.
    const Device* best = nullptr;
    for (const Device& d : g_devs)
        if (d.ok && d.vid == s.vid && d.pid == s.pid && (!best || d.buttons > best->buttons)) best = &d;
    return best;
}

// A bound axis as 0-65535 in the device's own range, or -1 when it isn't available.
int axis_raw(const Source& s) {
    if (s.kind != 'a') return -1;
    const Device* d = find_dev(s);
    if (!d) return -1;
    const DIJOYSTATE2& st = d->state;
    const LONG vals[8] = {st.lX, st.lY, st.lZ, st.lRx, st.lRy, st.lRz, st.rglSlider[0], st.rglSlider[1]};
    int v = (int)vals[s.index];
    return s.invert ? 65535 - v : v;
}

bool pressed(const Source& s) {
    if (!s.kind) return false;
    const Device* d = find_dev(s);
    if (!d) return false;
    if (s.kind == 'b') return s.index >= 0 && s.index < 128 && (d->state.rgbButtons[s.index] & 0x80);
    if (s.kind == 'h') {
        DWORD p = d->state.rgdwPOV[s.index & 3];
        if (LOWORD(p) == 0xffff) return false;
        int diff = abs((int)p - s.hat_dir);
        if (diff > 18000) diff = 36000 - diff;
        return diff < 6000;  // diagonals count for both directions
    }
    return false;
}

// 0.0 released .. 1.0 fully down
double pedal_value(const AxisCfg& a) {
    int raw = axis_raw(a.src);
    if (raw < 0 || a.max == a.min || !find_dev(a.src)->live) return 0.0;
    double v = (double)(raw - a.min) / (a.max - a.min);
    double dz = a.deadzone / 100.0;
    v = dz < 1.0 ? (v - dz) / (1.0 - dz) : 0.0;
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

// -1.0 full left .. 1.0 full right over the chosen rotation
double steer_value() {
    const AxisCfg& a = g_cfg.steer;
    int raw = axis_raw(a.src);
    if (raw < 0 || a.max == a.min) return 0.0;
    double v = 2.0 * (raw - a.min) / (a.max - a.min) - 1.0;
    double dz = a.deadzone / 100.0;
    double mag = v < 0 ? -v : v;
    mag = mag <= dz || dz >= 1.0 ? 0.0 : (mag - dz) / (1.0 - dz);
    v = v < 0 ? -mag : mag;
    v = v * g_cfg.device_range / g_cfg.rotation;
    return v < -1 ? -1 : v > 1 ? 1 : v;
}

BOOL CALLBACK enum_cb(const DIDEVICEINSTANCEW* inst, void*) {
    u16 vid = LOWORD(inst->guidProduct.Data1), pid = HIWORD(inst->guidProduct.Data1);
    for (Device& d : g_devs)
        if (IsEqualGUID(d.instance, inst->guidInstance)) return DIENUM_CONTINUE;
    IDirectInputDevice8W* di = nullptr;
    if (FAILED(g_di->CreateDevice(inst->guidInstance, &di, nullptr))) return DIENUM_CONTINUE;
    di->SetDataFormat(&c_dfDIJoystick2);
    di->SetCooperativeLevel(g_hwnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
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
    Device d{};
    d.buttons = caps.dwButtons;
    d.vid = vid;
    d.pid = pid;
    d.instance = inst->guidInstance;
    d.di = di;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_devs.push_back(d);
    }
    LOGI("wheel: found %04X:%04X %ls", vid, pid, inst->tszProductName);
    return DIENUM_CONTINUE;
}

LONG clamp_force(double v) {
    double cap = g_cfg.ffb_cap < 0 ? 0 : g_cfg.ffb_cap > 100 ? 100 : g_cfg.ffb_cap;
    cap *= DI_FFNOMINALMAX / 100.0;
    return (LONG)(v < -cap ? -cap : v > cap ? cap : v);
}

// Runs on the polling thread. The device has to be in exclusive mode for forces.
void ffb_tick() {
    static IDirectInputDevice8W* dev;
    static IDirectInputEffect* constant;
    static IDirectInputEffect* spring;
    static IDirectInputEffect* damper;
    static bool damper_stopped = true;
    static LONG applied_force;
    static LONG applied_spring;
    static bool failed;
    if (!g_cfg.ffb || failed) return;
    if (!dev) {
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            const Device* d = find_dev(g_cfg.steer.src);
            if (d) dev = d->di;
        }
        if (!dev) return;
        DWORD axis = DIJOFS_X;
        LONG dir = 1;
        DICONSTANTFORCE cf{};
        DIEFFECT e{};
        e.dwSize = sizeof(e);
        e.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
        e.dwDuration = INFINITE;
        e.dwGain = DI_FFNOMINALMAX;
        e.dwTriggerButton = DIEB_NOTRIGGER;
        e.cAxes = 1;
        e.rgdwAxes = &axis;
        e.rglDirection = &dir;
        e.cbTypeSpecificParams = sizeof(cf);
        e.lpvTypeSpecificParams = &cf;
        DIPROPDWORD ac{};
        ac.diph.dwSize = sizeof(ac);
        ac.diph.dwHeaderSize = sizeof(DIPROPHEADER);
        ac.diph.dwHow = DIPH_DEVICE;
        ac.dwData = DIPROPAUTOCENTER_OFF;
        dev->Unacquire();
        dev->SetCooperativeLevel(g_hwnd, DISCL_BACKGROUND | DISCL_EXCLUSIVE);
        dev->SetProperty(DIPROP_AUTOCENTER, &ac.diph);
        dev->Acquire();
        if (FAILED(dev->CreateEffect(GUID_ConstantForce, &e, &constant, nullptr))) {
            LOGW("wheel: this device takes no force commands, force feedback stays off");
            failed = true;
            dev->Unacquire();
            dev->SetCooperativeLevel(g_hwnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
            dev->Acquire();
            return;
        }
        constant->Start(1, 0);
        DICONDITION cond{};
        e.cbTypeSpecificParams = sizeof(cond);
        e.lpvTypeSpecificParams = &cond;
        if (FAILED(dev->CreateEffect(GUID_Spring, &e, &spring, nullptr))) spring = nullptr;
        if (g_cfg.ffb_damper > 0) {
            cond.lPositiveCoefficient = cond.lNegativeCoefficient = clamp_force(g_cfg.ffb_damper * DI_FFNOMINALMAX / 100.0);
            cond.dwPositiveSaturation = cond.dwNegativeSaturation = DI_FFNOMINALMAX;
            if (FAILED(dev->CreateEffect(GUID_Damper, &e, &damper, nullptr))) damper = nullptr;
        }
        LOGI("wheel: force feedback on, gain %d%%, cap %d%%, smoothing %d ms, damper %d%%%s", g_cfg.ffb_gain, g_cfg.ffb_cap,
             g_cfg.ffb_smooth, g_cfg.ffb_damper, g_cfg.ffb_damper > 0 && !damper ? " (no damper on this device)" : "");
    }
    bool stalled = GetTickCount64() - g_last_report_ms.load() > 300;
    if (damper && stalled != damper_stopped) {
        if (stalled) damper->Stop();
        else damper->Start(1, 0);
        damper_stopped = stalled;
    }
    // GT6 never sends levels within 3 of none (its way past a G27's gear friction): close that gap.
    int level = g_force.load() - 0x80;
    int past_gap = level > 3 ? level - 3 : level < -3 ? level + 3 : 0;
    double f = stalled ? 0.0 : past_gap / 124.0;
    if (g_cfg.ffb_invert) f = -f;
    static u64 last_us;
    static double smooth;
    u64 now_us = host_time_us();
    double dt = (now_us - last_us) / 1000.0;
    last_us = now_us;
    double a = g_cfg.ffb_smooth > 0 ? dt / (g_cfg.ffb_smooth + dt) : 1.0;
    smooth = stalled ? 0.0 : smooth + (f - smooth) * a;
    LONG force = clamp_force(smooth * g_cfg.ffb_gain * DI_FFNOMINALMAX / 100.0);
    if (force != applied_force) {
        DICONSTANTFORCE cf{force};
        DIEFFECT e{};
        e.dwSize = sizeof(e);
        e.cbTypeSpecificParams = sizeof(cf);
        e.lpvTypeSpecificParams = &cf;
        if (FAILED(constant->SetParameters(&e, DIEP_TYPESPECIFICPARAMS))) {  // lost the device: take it back
            dev->Acquire();
            constant->Start(1, 0);
        } else {
            applied_force = force;
        }
    }
    LONG k = stalled ? 0 : clamp_force(g_spring_k.load() / 15.0 * g_cfg.ffb_gain * DI_FFNOMINALMAX / 100.0);
    if (spring && k != applied_spring) {
        DICONDITION cond{};
        cond.lPositiveCoefficient = cond.lNegativeCoefficient = k;
        cond.dwPositiveSaturation = cond.dwNegativeSaturation = (DWORD)k;
        DIEFFECT e{};
        e.dwSize = sizeof(e);
        e.cbTypeSpecificParams = sizeof(cond);
        e.lpvTypeSpecificParams = &cond;
        spring->SetParameters(&e, DIEP_TYPESPECIFICPARAMS);
        if (!applied_spring) spring->Start(1, 0);
        if (!k) spring->Stop();
        applied_spring = k;
    }
}

DWORD WINAPI poll_thread(void*) {
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GT6WheelInput";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(DirectInput8Create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr))) {
        LOGW("wheel: DirectInput is not available");
        return 0;
    }
    u64 next_enum = 0;
    for (;;) {
        u64 now = GetTickCount64();
        if (now >= next_enum) {  // a device can be switched on later
            g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, enum_cb, nullptr, DIEDFL_ATTACHEDONLY);
            next_enum = now + 2000;
        }
        for (size_t i = 0; i < g_devs.size(); i++) {
            Device& d = g_devs[i];
            DIJOYSTATE2 st;
            HRESULT hr = d.di->Poll();
            if (hr == DIERR_INPUTLOST || hr == DIERR_NOTACQUIRED) d.di->Acquire();
            hr = d.di->GetDeviceState(sizeof(st), &st);
            std::lock_guard<std::mutex> lk(g_mtx);
            bool was_ok = d.ok;
            d.ok = SUCCEEDED(hr);
            if (d.ok) {
                if (was_ok && memcmp(&d.state, &st, sizeof(st))) d.live = true;
                d.state = st;
            }
        }
        ffb_tick();
        Sleep(2);
    }
    return 0;
}

}  // namespace

bool wheel_input_enabled() {
    static bool loaded = [] {
        load_config();
        return true;
    }();
    (void)loaded;
    return g_cfg.enabled;
}

void wheel_input_start() {
    if (g_started.exchange(true)) return;
    wheel_input_enabled();
    CloseHandle(CreateThread(nullptr, 0, poll_thread, nullptr, 0, nullptr));
}

bool wheel_input_steering_connected() {
    std::lock_guard<std::mutex> lk(g_mtx);
    return find_dev(g_cfg.steer.src) != nullptr;
}

void wheel_input_report(u8 r[11]) {
    g_last_report_ms = GetTickCount64();
    std::lock_guard<std::mutex> lk(g_mtx);
    const Config& c = g_cfg;
    bool btn[BTN_COUNT] = {};
    for (int b = 0; b < BTN_COUNT; b++)
        for (int s = 0; s < kBindsPerAction; s++) btn[b] = btn[b] || pressed(c.btn[b][s]);
    for (int s = 0; s < kBindsPerAction; s++) {  // both shift sets at once
        if (pressed(c.shift_up[s])) btn[4] = true;
        if (pressed(c.shift_down[s])) btn[5] = true;
    }
    bool up = pressed(c.hat[0]), right = pressed(c.hat[1]), down = pressed(c.hat[2]), left = pressed(c.hat[3]);
    int hat = 8;  // released
    if (up) hat = right ? 1 : left ? 7 : 0;
    else if (down) hat = right ? 3 : left ? 5 : 4;
    else if (right) hat = 2;
    else if (left) hat = 6;
    int wheel = (int)((steer_value() + 1.0) * 8191.5 + 0.5);
    memset(r, 0, 11);
    r[0] = (u8)hat;
    for (int b = 0; b < 4; b++)
        if (btn[b]) r[0] |= 0x10 << b;
    for (int b = 4; b < BTN_COUNT; b++)
        if (btn[b]) r[1] |= 1 << (b - 4);
    if (c.h_shifter)
        for (int g = 0; g < 6; g++)
            if (pressed(c.gear[g])) r[2] |= 1 << g;
    r[3] = (u8)((wheel & 0x3f) << 2);
    r[4] = (u8)(wheel >> 6);
    // the G27 reports its pedals as 255 released, 0 fully down
    r[5] = (u8)(255 - (int)(pedal_value(c.accel) * 255 + 0.5));
    r[6] = (u8)(255 - (int)(pedal_value(c.brake) * 255 + 0.5));
    r[7] = (u8)(255 - (int)(pedal_value(c.clutch) * 255 + 0.5));
    r[8] = 0x80;
    r[9] = 0x80;
    r[10] = 0x02;
    if (c.h_shifter) {
        r[10] |= 0x08;
        if (pressed(c.gear[6])) r[10] |= 0x01;
    }
    // Testing aid: GT6_WHEEL_SIM=<seconds> holds the throttle and sweeps the steering from that long after
    // the first report, for testing with no hardware. Every 10 s the log shows how many reports were read.
    static const char* sim = getenv("GT6_WHEEL_SIM");
    static u64 first = host_time_us();
    static u32 reports, last_log;
    double t = (host_time_us() - first) / 1e6;
    reports++;
    if (sim && t >= atof(sim)) {
        int w = (int)(8192 + 3000 * sin(t * 1.5));
        r[3] = (u8)((w & 0x3f) << 2);
        r[4] = (u8)(w >> 6);
        r[5] = 0;
    }
    if (sim && (u32)t / 10 != last_log) {
        last_log = (u32)t / 10;
        LOGI("wheel: %u reports read so far, wheel %d accel %d", reports, (r[3] >> 2) | (r[4] << 6), r[5]);
    }
}

void wheel_input_output(const u8* d, u32 len) {
    // The Logitech commands GT6 uses: slot 1 constant force (11 08 level 80), slot 2 spring (21 0b pos pos k 00 clip),
    // stop a slot (13, 23), stop everything (f3). f8 12 is the rev lights, which have nowhere to go yet.
    if (len >= 3 && d[0] == 0x11 && d[1] == 0x08) g_force = d[2];
    else if (len >= 5 && d[0] == 0x21 && d[1] == 0x0b) g_spring_k = d[4] & 0x0f;
    else if (d[0] == 0x13) g_force = 0x80;
    else if (d[0] == 0x23) g_spring_k = 0;
    else if (d[0] == 0xf3) {
        g_force = 0x80;
        g_spring_k = 0;
    }
    static FILE* trace = getenv("GT6_WHEEL_TRACE") ? fopen("wheel_output.txt", "w") : nullptr;
    if (!trace) return;
    double steer;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        steer = steer_value();
    }
    fprintf(trace, "%10.3f %+.3f", host_time_us() / 1e6, steer);
    for (u32 i = 0; i < len && i < 7; i++) fprintf(trace, " %02x", d[i]);
    fputc('\n', trace);
    fflush(trace);
}
