// Launcher option: the right stick turns the race camera. The stick's direction is the direction to look
// (up ahead, down behind, any angle between) and letting go returns to the game's own view.
//
// Every race view reports its position and rotation through GTCamera::DirectRaceCameraStatus, slots 4 and 5
// of its vtable, and the renderer builds the view from those two calls. They are only reached through the
// vtable, so their descriptors can point here: the camera's own state stays as it was, and its
// damping and collision never see the turn. Views at the car (bumper, hood, cockpit) turn on the spot; the
// chase view, whose eye is metres away, moves around the car.
#include "core/freelook.h"

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"
#include "rsx/rsx.h"

namespace {

const u32 STATUS_VTABLE = 0x0158db10;
const u32 ORIG_POS = 0x002e1b48, ORIG_QUAT = 0x002e1ac4;
// Fields of the camera state at status+20: the eye, the car's point under the view and the view's mount,
// -1 for everything that is not a view from the car (the fly-by before the start, menus).
enum : u32 { S_EYE = 0x30, S_CAR = 0x40, S_MOUNT = 448 };
const float PI = 3.14159265f;
const float DEADZONE = 0.27f;       // of a full push
const float TURN_SECONDS = 0.07f;   // how quickly the view follows the stick
const float RETURN_SECONDS = 0.12f;  // and returns on release
const float ORBIT_MIN_METRES = 3.0f;

bool g_on;
std::atomic<int> g_rx{128}, g_ry{128};
std::atomic<u64> g_race_us{0};  // when a view from the car was last asked for
std::atomic<float> g_yaw{0};    // radians, to the right
std::atomic_flag g_tick_lock = ATOMIC_FLAG_INIT;
u64 g_tick_us;

float rf(u32 a) {
    u32 v = vm_r32(a);
    float f;
    memcpy(&f, &v, 4);
    return f;
}
void wf(u32 a, float f) {
    u32 v;
    memcpy(&v, &f, 4);
    vm_w32(a, v);
}

// Follows the stick. The calls come from more than one thread, one of them at a time does the step.
float tick() {
    u64 now = host_time_us();
    g_race_us.store(now, std::memory_order_relaxed);
    if (!g_tick_lock.test_and_set(std::memory_order_acquire)) {
        float dt = g_tick_us ? std::min((now - g_tick_us) / 1e6f, 0.1f) : 0;
        g_tick_us = now;
        float x = (g_rx.load(std::memory_order_relaxed) - 128) / 127.0f, y = (128 - g_ry.load(std::memory_order_relaxed)) / 127.0f;
        bool held = x * x + y * y > DEADZONE * DEADZONE;
        float want = held ? atan2f(x, y) : 0, yaw = g_yaw.load(std::memory_order_relaxed);
        float d = remainderf(want - yaw, 2 * PI);  // the short way round
        yaw = remainderf(yaw + d * (1 - expf(-dt / (held ? TURN_SECONDS : RETURN_SECONDS))), 2 * PI);
        if (!held && fabsf(yaw) < 0.002f) yaw = 0;
        g_yaw.store(yaw, std::memory_order_relaxed);
        g_tick_lock.clear(std::memory_order_release);
    }
    return g_yaw.load(std::memory_order_relaxed);
}

bool view_from_car(u32 status) { return (int)vm_r32(vm_r32(status + 20) + S_MOUNT) >= 0; }

// The eye is far enough from the car to go around it.
bool orbits(u32 status) {
    u32 st = vm_r32(status + 20);
    float dx = rf(st + S_EYE) - rf(st + S_CAR), dz = rf(st + S_EYE + 8) - rf(st + S_CAR + 8);
    return dx * dx + dz * dz >= ORBIT_MIN_METRES * ORBIT_MIN_METRES;
}

void hook_pos(PPUContext& c, u8* m) {  // (status, vec3* out)
    u32 self = (u32)c.r[3], out = (u32)c.r[4];
    ppu_call(c, m, ORIG_POS);
    if (!view_from_car(self)) return;
    float yaw = tick();
    if (yaw == 0 || !orbits(self)) return;
    u32 car = vm_r32(self + 20) + S_CAR;
    float dx = rf(out) - rf(car), dz = rf(out + 8) - rf(car + 8);
    float s = sinf(-yaw), k = cosf(-yaw);
    wf(out, rf(car) + dx * k + dz * s);
    wf(out + 8, rf(car + 8) - dx * s + dz * k);
}

void hook_quat(PPUContext& c, u8* m) {  // (status, quat* out), x y z w
    u32 self = (u32)c.r[3], out = (u32)c.r[4];
    ppu_call(c, m, ORIG_QUAT);
    if (!view_from_car(self)) return;
    float yaw = tick();
    if (yaw == 0) return;
    float s = sinf(-yaw / 2), k = cosf(-yaw / 2);
    float x = rf(out), y = rf(out + 4), z = rf(out + 8), w = rf(out + 12);
    if (orbits(self)) {  // around the world's up, as the eye moved
        wf(out, k * x + s * z);
        wf(out + 8, k * z - s * x);
    } else {  // around the view's own up: a head turning in a car that leans
        wf(out, k * x - s * z);
        wf(out + 8, k * z + s * x);
    }
    wf(out + 4, k * y + s * w);
    wf(out + 12, k * w - s * y);
}

// Testing aid: GT6_LOOK_TEST="t:x:y:seconds,..." holds the stick there (0-255) at those seconds after the
// first menu text, as GT6_AUTOPAD_FROM=menu counts them.
void test_stick(int& rx, int& ry) {
    struct Hold {
        double t, end;
        int x, y;
    };
    static std::vector<Hold> holds = [] {
        std::vector<Hold> v;
        const char* e = getenv("GT6_LOOK_TEST");
        while (e && *e) {
            double t = 0, secs = 0;
            int x = 128, y = 128, n = 0;
            if (sscanf(e, "%lf:%d:%d:%lf%n", &t, &x, &y, &secs, &n) < 4) break;
            v.push_back({t, t + secs, x, y});
            e += n;
            if (*e == ',') e++;
        }
        return v;
    }();
    if (holds.empty() || !rsx::g_gcm.first_text_us.load()) return;
    double now = (host_time_us() - rsx::g_gcm.first_text_us.load()) / 1e6;
    for (const Hold& h : holds)
        if (now >= h.t && now < h.end) {
            rx = h.x;
            ry = h.y;
        }
}

}  // namespace

void freelook_init() {
    if (!g_settings.free_look) return;
    u32 pos = vm_r32(STATUS_VTABLE + 4 * 4), quat = vm_r32(STATUS_VTABLE + 5 * 4);
    if (vm_r32(pos) != ORIG_POS || vm_r32(quat) != ORIG_QUAT) {
        LOGW("free look: no race camera status at %08x", STATUS_VTABLE);
        return;
    }
    vm_w32(pos, vm_r32(ppu_register_host_fn(hook_pos)));
    vm_w32(quat, vm_r32(ppu_register_host_fn(hook_quat)));
    g_on = true;
    LOGI("free look on");
}

void freelook_pad(u8& rx, u8& ry) {
    if (!g_on) return;
    int x = rx, y = ry;
    test_stick(x, y);
    g_rx.store(x, std::memory_order_relaxed);
    g_ry.store(y, std::memory_order_relaxed);
    // in a race the stick belongs to the camera, everywhere else it stays the game's
    u64 race = g_race_us.load(std::memory_order_relaxed);
    if (race && host_time_us() - race < 500000) rx = ry = 128;
    else {
        rx = (u8)x;
        ry = (u8)y;
    }
}
