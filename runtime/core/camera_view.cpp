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
#include <cstdlib>
#include <cstring>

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

void hook_fov(PPUContext& c, u8* m) {  // (status), returns radians in f1
    u32 self = (u32)c.r[3];
    ppu_call(c, m, ORIG_FOV);
    if ((int)vm_r32(vm_r32(self + 20) + S_MOUNT) < 0) return;
    const float game = (float)c.f[1].d;
    if (g_triple) {  // each screen's view comes from the rig's geometry; the game only has to cull for all of them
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
