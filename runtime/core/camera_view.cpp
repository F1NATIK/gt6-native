// Launcher options for the race cameras' projection. Every race view reports its vertical field of view and its
// picture shape through GTCamera::DirectRaceCameraStatus: slot 10 of its vtable (camera state +112, in degrees, returned
// in radians) and slot 11 (a constant, 16:9). Those slots are only reached through the vtable, so their descriptors can
// point here and the camera's own state stays as it was. The fly-by before the start and the menus (mount -1, see
// freelook.cpp) keep the game's view. At the defaults nothing is hooked.
//
// Wide screens: the 3D view is projected for the wider shape and drawn into the game's own 16:9 targets, at an internal
// resolution high enough that the wider width has its pixels (see main.cpp). So everything the game does to the
// picture afterwards, the SPUs' post-processing and glare included, stays as it is. The renderers stretch it to the
// real shape at the end, undoing the squeeze, and draw the HUD narrower so that it keeps its shape (res_passes.h).
#include "core/camera_view.h"


#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"
#include "core/triple.h"
#include "rsx/rsx.h"

void present_monitor_size(int n, int* w, int* h);  // rsx/present_gdi.cpp

namespace {

const u32 STATUS_VTABLE = 0x0158db10, ORIG_FOV = 0x002e12d4, ORIG_ASPECT = 0x002e12ec;
const u32 S_MOUNT = 448;  // of the camera state at status+20
const float DEG = 0.01745329238f;
const float MIN_DEGREES = 10.0f, MAX_DEGREES = 130.0f;
const float GAME_ASPECT = 16.0f / 9.0f;

float g_add;  // radians
float g_aspect = GAME_ASPECT;
bool g_wide_cull;  // see camera_view_wide_cull
u32 g_fov_desc, g_fov_entry;  // the field of view slot's descriptor, and what it holds when hooked (0: no camera found)
std::atomic<u64> g_race_us{0};  // when a view from the car was last asked for

// Wide culling on now: whenever a wide shape is chosen (see camera_view_wide_cull).
bool cull_now() { return g_wide_cull; }
std::atomic<float> g_fov_ratio{1.0f};  // how much taller the view is than the game's, as tan(fov / 2)

bool g_triple;  // true triple screens (core/triple.cpp): the game is told the view that covers all three
// true triple, a race TV camera (the fly-by before the start, replays): its own vertical view in radians; 0 the car's.
// The game asks while it builds a frame; the GPU draws that frame later. So each view is stamped with the command
// buffer's put at the time (rsx CTRL put: everything before it is earlier frames) and becomes the drawn one when the
// FIFO reaches that put (camera_view_fifo_at): the side screens follow a zoom on the same frame as the centre.
struct TvStamp {
    u32 put;
    float fov;
    u64 us;  // when asked
};
std::mutex g_tv_mu;
TvStamp g_tv_q[8];
int g_tv_n;                                  // (under g_tv_mu)
std::atomic<u32> g_tv_front{0xFFFFFFFFu};    // the oldest waiting stamp's put, ~0 none
std::atomic<u64> g_tv_front_us{0};           // and when it was asked
std::atomic<float> g_tv_drawn{0.0f};         // the view of the frame the FIFO is in now

void tv_stamp(float fov) {
    const u32 put = vm_r32(rsx::CTRL_ADDR);
    std::lock_guard<std::mutex> lk(g_tv_mu);
    if (g_tv_n && g_tv_q[g_tv_n - 1].put == put) {
        g_tv_q[g_tv_n - 1].fov = fov;  // (asked again before the game flushed: the latest counts)
    } else {
        if (g_tv_n == 8) {  // (a put the FIFO never stopped at, e.g. across a wrap: don't wait for it)
            g_tv_drawn.store(g_tv_q[0].fov, std::memory_order_relaxed);
            memmove(g_tv_q, g_tv_q + 1, 7 * sizeof(TvStamp));
            g_tv_n = 7;
        }
        g_tv_q[g_tv_n++] = {put, fov, host_time_us()};
    }
    g_tv_front_us.store(g_tv_q[0].us, std::memory_order_relaxed);
    g_tv_front.store(g_tv_q[0].put, std::memory_order_release);
}
std::atomic<float> g_tv_fov{0.0f};  // the latest asked (for the trace)

// A race's TV camera (mount -1) and not a menu's: from GT6_TRIPLE_TRACE's dumps (4 Dec), the status's word 8 is
// 0x0101xxxx for the race fly-by and the TV views after the finish, 0x0000f684 for the menu camera.
bool race_tv_camera(u32 self) { return (vm_r32(self + 32) >> 16) == 0x0101; }

void hook_fov(PPUContext& c, u8* m) {  // (status), returns radians in f1
    u32 self = (u32)c.r[3];
    const u32 caller = (u32)c.lr;
    ppu_call(c, m, ORIG_FOV);
    {  // GT6_TRIPLE_TRACE (measuring only): which camera statuses ask, every 2 s
        static const bool trace = getenv("GT6_TRIPLE_TRACE") != nullptr;
        static u64 next, n_mount, n_other;
        static float last_other;
        if (trace) {
            const int mount = (int)vm_r32(vm_r32(self + 20) + S_MOUNT);
            if (mount < 0) n_other++, last_other = (float)c.f[1].d;
            else n_mount++;
            // the asking status and its camera object, once per caller and 10 s (to tell a race's TV camera from a menu's)
            static u64 dump_next;
            static u32 last_lr;
            const u32 lr = caller;
            if (host_time_us() >= dump_next || lr != last_lr) {
                dump_next = host_time_us() + 10000000;
                last_lr = lr;
                const u32 obj = vm_r32(self + 20);
                char a[200], b[200];
                int n = 0, k = 0;
                for (int i = 0; i < 16; i++) n += snprintf(a + n, sizeof(a) - n, " %08x", vm_r32(self + 4 * i));
                for (int i = 0; i < 16; i++) k += snprintf(b + k, sizeof(b) - k, " %08x", vm_r32(obj + 4 * i));
                LOGI("triple trace: lr %08x self %08x mount %d fov %.1f | self:%s | cam %08x:%s", lr, self, mount, (float)c.f[1].d / DEG, a, obj, b);
            }
            if (host_time_us() >= next) {
                next = host_time_us() + 2000000;
                LOGI("triple trace: fov asks in 2 s: %llu mounted (last mount %d), %llu not mounted (last %.1f deg); race view live %d", (unsigned long long)n_mount, mount,
                     (unsigned long long)n_other, last_other / DEG, (int)camera_view_triple_live());
                n_mount = n_other = 0;
            }
        }
    }
    if ((int)vm_r32(vm_r32(self + 20) + S_MOUNT) < 0) {
        // true triple, a race TV camera: the centre keeps the camera's view, the sides extend it (triple_geometry_for)
        if (g_triple && race_tv_camera(self)) {
            const float cam = (float)c.f[1].d;
            if (!(cam > 0.0f && cam < 3.0f)) return;
            const float fov = triple_tv_game_fov(cam);
            c.f[1].d = fov;
            g_tv_fov.store(cam, std::memory_order_relaxed);
            tv_stamp(cam);
            g_race_us.store(host_time_us(), std::memory_order_relaxed);
        }
        return;
    }
    const float game = (float)c.f[1].d;
    if (g_triple) {  // each screen's view comes from the rig's geometry; the game only has to cull for all of them
        if (g_tv_fov.exchange(0.0f, std::memory_order_relaxed) != 0.0f) tv_stamp(0.0f);  // (back to the car's view)
        const float fov = triple_game_fov();
        c.f[1].d = fov;
        g_fov_ratio.store(tanf(fov * 0.5f) / tanf(game * 0.5f), std::memory_order_relaxed);
        g_race_us.store(host_time_us(), std::memory_order_relaxed);
        return;
    }
    float fov = std::min(std::max(game + g_add, MIN_DEGREES * DEG), MAX_DEGREES * DEG);
    // wide culling: the vertical view that makes the game's 16:9 frustum as wide as the wide picture
    if (cull_now()) fov = 2.0f * atanf(tanf(fov * 0.5f) * g_aspect / GAME_ASPECT);
    c.f[1].d = fov;
    g_fov_ratio.store(tanf(fov * 0.5f) / tanf(game * 0.5f), std::memory_order_relaxed);
}

void hook_aspect(PPUContext& c, u8* m) {  // (status), returns the shape in f1
    u32 self = (u32)c.r[3];
    ppu_call(c, m, ORIG_ASPECT);
    if ((int)vm_r32(vm_r32(self + 20) + S_MOUNT) < 0) return;
    g_race_us.store(host_time_us(), std::memory_order_relaxed);
    c.f[1].d = g_aspect;
}

bool in_race() {
    const u64 race = g_race_us.load(std::memory_order_relaxed);
    return race && host_time_us() - race < 500000;
}

}  // namespace

float camera_view_wide_aspect() {
    Settings& s = g_settings;
    if (triple_panorama()) return triple_panorama_aspect();  // three screens as one picture (core/triple.cpp)
    if (triple_true()) return GAME_ASPECT;  // three views, each of a screen's own shape
    if (const char* e = getenv("GT6_WIDE_ASPECT")) s.wide_aspect = atoi(e);
    switch (s.wide_aspect) {
    case 1: return 64.0f / 27.0f;   // 21:9, as 2560x1080
    case 2: return 32.0f / 9.0f;
    case 3: {                       // the window's own shape, and never narrower than the game's
        int w = s.window_width, h = s.window_height;
        if (s.window_mode == 1) present_monitor_size(s.monitor, &w, &h);
        return h > 0 ? std::max((float)w / h, GAME_ASPECT) : GAME_ASPECT;
    }
    default: return GAME_ASPECT;
    }
}

void camera_view_init() {
    if (const char* e = getenv("GT6_FOV")) g_settings.fov = atoi(e);
    g_aspect = camera_view_wide_aspect();
    const u32 fov = vm_r32(STATUS_VTABLE + 10 * 4), aspect = vm_r32(STATUS_VTABLE + 11 * 4);
    if (vm_r32(fov) != ORIG_FOV || vm_r32(aspect) != ORIG_ASPECT) {
        if (g_settings.fov || g_aspect != GAME_ASPECT) LOGW("race camera options: no race camera status at %08x", STATUS_VTABLE);
        return;
    }
    g_wide_cull = camera_view_wide_cull();
    // (made here even when not used, so the field of view can be changed while the game runs: camera_view_set_fov)
    g_fov_desc = fov;
    g_fov_entry = vm_r32(ppu_register_host_fn(hook_fov));
    if (triple_true()) {
        g_triple = true;
        vm_w32(fov, g_fov_entry);
        LOGI("settings: race camera view for three screens: the game is told %.1f degrees high", triple_game_fov() / DEG);
        return;
    }
    if (g_settings.fov || g_wide_cull) {
        g_add = g_settings.fov * DEG;
        vm_w32(fov, g_fov_entry);
        LOGI("settings: race camera field of view %+d degrees%s", g_settings.fov, g_wide_cull ? ", widened for the wide picture's culling" : "");
    }
    if (g_aspect != GAME_ASPECT) {
        vm_w32(aspect, vm_r32(ppu_register_host_fn(hook_aspect)));
        LOGI("settings: race camera picture shape %.3f, internal resolution x%g", g_aspect, g_settings.res_scale);
    }
}

// While the game runs: the hook goes in the first time the view is changed and stays (at 0 it hands back the game's own
// view, as without it). The next call of the camera's slot uses the new value.
void camera_view_set_fov(int degrees) {
    g_settings.fov = degrees;
    g_add = degrees * DEG;
    if (g_fov_desc && degrees && vm_r32(g_fov_desc) == ORIG_FOV) vm_w32(g_fov_desc, g_fov_entry);
    if (!g_fov_desc && degrees) LOGW("race camera options: no race camera status at %08x", STATUS_VTABLE);
}

bool camera_view_triple_live() { return g_triple && in_race(); }
float camera_view_triple_game_fov() { return triple_game_fov(); }
float camera_view_triple_tv_fov() {
    // (a stamp the FIFO never stopped at, older than 200 ms: take it anyway, so the view can't stay behind)
    if (g_tv_front.load(std::memory_order_acquire) != 0xFFFFFFFFu && host_time_us() - g_tv_front_us.load(std::memory_order_relaxed) > 200000) {
        std::lock_guard<std::mutex> lk(g_tv_mu);
        const u64 now = host_time_us();
        int i = 0;
        while (i < g_tv_n && now - g_tv_q[i].us > 200000) g_tv_drawn.store(g_tv_q[i++].fov, std::memory_order_relaxed);
        memmove(g_tv_q, g_tv_q + i, (g_tv_n - i) * sizeof(TvStamp));
        g_tv_n -= i;
        if (g_tv_n) g_tv_front_us.store(g_tv_q[0].us, std::memory_order_relaxed);
        g_tv_front.store(g_tv_n ? g_tv_q[0].put : 0xFFFFFFFFu, std::memory_order_release);
    }
    return g_tv_drawn.load(std::memory_order_relaxed);
}

// (rsx FIFO thread, every command: one compare unless a stamped put is reached)
void camera_view_fifo_at(u32 get) {
    if (get != g_tv_front.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_tv_mu);
    int i = 0;
    while (i < g_tv_n && g_tv_q[i].put == get) g_tv_drawn.store(g_tv_q[i++].fov, std::memory_order_relaxed);
    if (!i) return;
    memmove(g_tv_q, g_tv_q + i, (g_tv_n - i) * sizeof(TvStamp));
    g_tv_n -= i;
    if (g_tv_n) g_tv_front_us.store(g_tv_q[0].us, std::memory_order_relaxed);
    g_tv_front.store(g_tv_n ? g_tv_q[0].put : 0xFFFFFFFFu, std::memory_order_release);
}

float camera_view_present_aspect() { return g_aspect != GAME_ASPECT && in_race() ? g_aspect : GAME_ASPECT; }

float camera_view_hud_squeeze() { return g_aspect != GAME_ASPECT && in_race() ? GAME_ASPECT / g_aspect : 1.0f; }

// (negative with wide culling: then the rows are stretched by its inverse instead, see gl_vp.cpp)
float camera_view_scene_squeeze() { return cull_now() ? -camera_view_hud_squeeze() : camera_view_hud_squeeze(); }

bool camera_view_wide_cull() {
    const bool wide = camera_view_wide_aspect() > GAME_ASPECT + 1e-3f;
    return wide;
}

// (The camera's projection stays 16:9 whatever shape it reports: the wider view comes from the squeeze in the vertex
// shaders, which leaves the mirror's pass alone, so only a changed field of view needs undoing there.)
void camera_view_mirror_scale(float* sx, float* sy) {
    *sy = g_fov_ratio.load(std::memory_order_relaxed);
    *sx = *sy;
}
