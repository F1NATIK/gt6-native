// Chooses the renderer back end when the FIFO first needs one: GT6_RENDERER=gl|vulkan, else the launcher's setting.
// A PC that cannot run Vulkan stays on OpenGL. A GL context on the window would keep Vulkan from presenting there,
// so Vulkan is tried first. GT6_RENDERER=both: OpenGL runs the game and shows it, Vulkan draws everything too and is
// compared with it pixel by pixel (vk_tee_compare; GT6_TEE_EVERY=<flips>).
#include <cstdlib>
#include <cstring>

#include "core/memory.h"
#include "core/settings.h"
#include "rsx/gl/gl_renderer_names.h"
#include "rsx/renderer.h"
#include "rsx/gl/gl_renderer_undef.h"
#include "rsx/rsx.h"
#include "rsx/vk/vk_backend.h"

void renderer_init();
bool renderer_method(u32 reg, u32 arg);
void renderer_sync();
void renderer_complete_readbacks();
void renderer_flip(u32 id);
void renderer_invalidate(u32 addr, u32 size);
void renderer_zpass_enable(bool on);
void renderer_zpass_clear();
void renderer_zpass_report(u32 ea, u64 timestamp);
void renderer_fixed_report(u32 ea, u64 timestamp, u32 value);
void renderer_complete_reports();
void renderer_poll_reports();
void renderer_scaled_image();
void renderer_debug_stats();

static bool g_vk, g_both, g_chosen;

const wchar_t* renderer_name() {
    return !g_chosen ? L"starting" : g_both ? L"OpenGL + Vulkan" : g_vk ? L"Vulkan" : L"OpenGL";
}

static void choose_now();
static inline void choose() {
    if (__builtin_expect(!g_chosen, 0)) choose_now();
}
static __attribute__((noinline)) void choose_now() {
    const char* e = getenv("GT6_RENDERER");
    bool want = g_settings.renderer == 1;
    if (e) want = !strcmp(e, "vulkan") || !strcmp(e, "vk");
    if (e && !strcmp(e, "both")) {
        vk_tee_start();
        vm::watch2_enable();
        g_both = vk_renderer_start();
        if (!g_both) LOGW("Vulkan is not available on this PC: using OpenGL alone");
    } else {
        g_vk = want && vk_renderer_start();
        if (want && !g_vk) LOGW("Vulkan is not available on this PC: using OpenGL");
    }
    LOGI("Renderer: %s", g_both ? "OpenGL and Vulkan, compared" : g_vk ? "Vulkan" : "OpenGL");
    g_chosen = true;
}

// OpenGL goes first: what Vulkan compares with has to be there.
#define BOTH(gl_call, vk_call)      \
    do {                            \
        choose();                   \
        if (g_both) {               \
            gl_call;                \
            vk_call;                \
        } else if (g_vk) {          \
            vk_call;                \
        } else {                    \
            gl_call;                \
        }                           \
    } while (0)

void renderer_init() {}
bool renderer_method(u32 reg, u32 arg) {
    choose();
    if (g_vk) return vk_renderer_method(reg, arg);
    const bool known = gl_renderer_method(reg, arg);
    if (g_both) {
        vk_renderer_method(reg, arg);
        if (reg == 0x1808 && !arg) vk_tee_after_draw();
    }
    return known;
}
bool renderer_method_runs() { return g_chosen && g_vk; }
void renderer_method_run(u32 reg, const u8* be_words, u32 n) { vk_renderer_method_run(reg, be_words, n); }
void renderer_poll_reports_n(u32 calls) { vk_renderer_poll_reports(calls); }
void renderer_sync() { BOTH(gl_renderer_sync(), vk_renderer_sync()); }
void renderer_complete_readbacks() { BOTH(gl_renderer_complete_readbacks(), vk_renderer_complete_readbacks()); }
void renderer_flip(u32 id) {
    BOTH(gl_renderer_flip(id), vk_renderer_flip(id));
    if (g_both) vk_tee_compare(rsx::g_gcm.flips);
}
void renderer_invalidate(u32 addr, u32 size) { BOTH(gl_renderer_invalidate(addr, size), vk_renderer_invalidate(addr, size)); }
void renderer_zpass_enable(bool on) { BOTH(gl_renderer_zpass_enable(on), vk_renderer_zpass_enable(on)); }
void renderer_zpass_clear() { BOTH(gl_renderer_zpass_clear(), vk_renderer_zpass_clear()); }
void renderer_zpass_report(u32 ea, u64 timestamp) { BOTH(gl_renderer_zpass_report(ea, timestamp), vk_renderer_zpass_report(ea, timestamp)); }
void renderer_fixed_report(u32 ea, u64 timestamp, u32 value) { BOTH(gl_renderer_fixed_report(ea, timestamp, value), vk_renderer_fixed_report(ea, timestamp, value)); }
void renderer_complete_reports() { BOTH(gl_renderer_complete_reports(), vk_renderer_complete_reports()); }
void renderer_poll_reports() {
    if (!g_chosen) return;
    BOTH(gl_renderer_poll_reports(), vk_renderer_poll_reports());
}
void renderer_scaled_image() { BOTH(gl_renderer_scaled_image(), vk_renderer_scaled_image()); }
void renderer_debug_stats() {
    if (!g_chosen) return;
    if (g_vk || g_both) vk_renderer_debug_stats();
    if (!g_vk) gl_renderer_debug_stats();
}
