// Which of GT6's render passes the mirror, glare and shadow resolution options scale (both renderers).
// GT6 draws the rear-view mirror and its glare chain in one block of local memory, one after the other:
// the mirror in A8R8G8B8 with a depth buffer of its own, then the glare in A8R8G8B8 and FP16.
#pragma once
#include "core/camera_view.h"
#include "core/common.h"
#include "core/settings.h"

constexpr u32 RES_ATLAS = 0xC22C0000, RES_MIRROR_DEPTH = 0xC33C0000;

// Motion blur and depth of field (launcher options): each is a full-frame draw that lays a blurred image over the 3D view.
// Their fragment programs are known by how they start, since where they sit in memory could change.
inline bool fp_starts(const u32* fp, const u32* start, int n) {
    for (int i = 0; i < n; i++)
        if (__builtin_bswap32(fp[i]) != start[i]) return false;
    return true;
}
inline bool camera_blur_program(const u32* fp) {
    static const u32 start[8] = {0x9e821700, 0x5c011c9d, 0xc8000001, 0xc8003fe1, 0x10820900, 0xc9041c9d, 0x00020000, 0xc8000001};
    return fp_starts(fp, start, 8);
}
inline bool depth_of_field_program(const u32* fp) {
    // (the game has two forms of it)
    static const u32 a[8] = {0xa6800140, 0xc8011c9d, 0xc8000001, 0xc8003fe1, 0x02823840, 0xc9001c9d, 0xc9000001, 0xc8000001};
    static const u32 b[8] = {0xa6800140, 0xc8011c9d, 0xc8000001, 0xc8003fe1, 0x02020100, 0x54021c9d, 0xc8000001, 0xc8000001};
    return fp_starts(fp, a, 8) || fp_starts(fp, b, 8);
}

// For get_surface: what a color target at ea draws at, negative: exactly that (a scale of its own while the memory
// is used this way, as depth buffers have). 0: not one of these passes.
// The tyre smoke uses the same memory and depth buffer as the mirror: a small 4:3 pass (600x450 down to 180x135, by how
// much smoke there is) whose picture is laid over the 3D view by depth. It is not the mirror (whose pass is the whole
// atlas, 2048 wide): taken for it, it was enlarged with the mirror's view (res_is_mirror_pass), so the smoke no longer
// lined up with the scene and came out in boxes around the car.
inline bool res_is_smoke_pass(u32 ea, u32 cfmt, u32 z_ea, u32 w) { return ea == RES_ATLAS && cfmt == 8 && z_ea == RES_MIRROR_DEPTH && w < 1024; }
inline float res_atlas_scale(u32 ea, u32 cfmt, u32 z_ea, u32 w) {
    if (!g_settings.res_custom || ea != RES_ATLAS) return 0;
    if (res_is_smoke_pass(ea, cfmt, z_ea, w)) return 0;
    if (cfmt == 8 && z_ea == RES_MIRROR_DEPTH) return -g_settings.mirror_scale;
    if (cfmt == 8 || cfmt == 0xB) return -g_settings.glare_scale;
    return 0;
}

// The race cameras' options (core/camera_view.cpp), by moving a pass's viewport.
// Wide screens: the HUD is what the game draws after the SPUs' picture of the 3D view came back. It goes narrower around
// the display's middle by this much (1: not now), so that the stretch at the end leaves it its shape. Set when the
// picture arrives, back to 1 at the flip. (Its target is wider than the display: 1440x1080, with the display at the left.)
inline float g_wide_hud = 1.0f;
constexpr float WIDE_HUD_MIDDLE = 640.0f;
inline void wide_hud_x(float k, float rs, s32& x) {
    const float c = WIDE_HUD_MIDDLE * rs;
    x = (s32)(c + ((float)x - c) * k + 0.5f);
}
// The mirror: it is made from the same camera snapshot as the main view, so it would widen too. Its view is the game's
// own when its pass is enlarged around its own middle by what the projection was widened by; the scissor keeps it in
// its place. (A narrower setting can leave gaps: the game then culls for less than the mirror shows.)
inline bool g_mirror_pass;
inline bool res_is_mirror_pass(u32 ea, u32 cfmt, u32 z_ea, u32 w) {
    return ea == RES_ATLAS && cfmt == 8 && z_ea == RES_MIRROR_DEPTH && !res_is_smoke_pass(ea, cfmt, z_ea, w);
}
// How much narrower this draw goes on a wide screen, like the HUD: the HUD, and the mirror's picture, which the game puts
// on the 3D view earlier (a 480x99 viewport in a pass with no depth buffer; a mirror inside the car is part of the car).
// It only goes for draws into the picture, and leaves alone
// - a label's letters: masks in the stencil buffer, drawn with no colour, which a later draw reads back where the game
//   put them (the label's own text comes out empty otherwise);
// - a plain colour over the whole screen, sampling nothing: the pause menu's darkening and the fades reach the sides.
inline u32 g_wide_hud_ea, g_target_ea;  // the picture, and the color target being drawn to
// Set when the SPUs' picture arrives, cleared at the flip: the game's HUD draws come in between.
inline bool g_hud_phase;
inline int g_hud_draw_n;
// GT6's own course map (the launcher's hud_hide_map): the HUD draw that puts the map's picture on the screen samples
// the atlas the course map and the mirror are drawn into (local 0x022c0000; the mirror's picture is put on the 3D view
// before the HUD, so only the map's draw comes from it in the HUD). Skipping that one draw removes the map.
inline bool hud_skip_draw(u32 tex0_offset) {
    return g_settings.hud_hide_map && g_hud_phase && g_target_ea == g_wide_hud_ea && tex0_offset == 0x022c0000u;
}
// (This one first: the next frame's mirror can be drawn before this frame's flip, while the HUD's squeeze is still on.)
inline bool wide_is_mirror_picture(u32 surface_w, u32 surface_h, bool has_depth, u32 hv, u32 vv) {
    return surface_w == 1280 && surface_h == 720 && !has_depth && hv >> 16 == 480 && vv >> 16 == 99;
}
inline float wide_draw_squeeze(u32 surface_w, u32 surface_h, bool has_depth, u32 hv, u32 vv, u32 fp_units, u32 color_mask, u32 scissor_h, u32 scissor_v) {
    if (wide_is_mirror_picture(surface_w, surface_h, has_depth, hv, vv)) return camera_view_hud_squeeze();
    if (g_wide_hud != 1.0f) {
        if (g_target_ea != g_wide_hud_ea) return 1.0f;
        if (!(color_mask & 0x00010101u)) return 1.0f;
        if (!fp_units && scissor_h == 1280u << 16 && scissor_v == 720u << 16) return 1.0f;
        return g_wide_hud;
    }
    return 1.0f;
}
// HUD position "screen edges" (hud_position 1): the HUD's left and right parts stay at their own edge of the wide
// picture, the middle (mirror, gauges) stays centred. Bits of HUD between the zones don't exist; a whole-screen layer
// would stretch there. x, y in the game's 1280x720, k as g_wide_hud. gl_vp.cpp has the same sum for the vertices.
// The left part reaches further in the top half (Lap, up to the mirror) than the bottom (the fuel gauge belongs to the gauges).
// Vertex state: such a draw has misc.z = 0 (so the 3D view's squeeze leaves it alone) and misc.w = -k.
inline float g_wide_edges;  // this draw: k, or 0 if it goes the plain way
inline bool wide_hud_edges_on() { return g_settings.hud_edges; }
inline float wide_hud_edges_x(float x, float y, float k) {
    const float l = x * k, c = 640.0f + (x - 640.0f) * k, r = 1280.0f - (1280.0f - x) * k;
    const float z0 = y < 360.0f ? 380.0f : 210.0f, z1 = z0 + 15.0f;
    if (x <= z0) return l;
    if (x < z1) return z0 * k + ((640.0f + (z1 - 640.0f) * k) - z0 * k) * (x - z0) / 15.0f;
    if (x <= 905.0f) return c;
    if (x < 925.0f) return (640.0f + 265.0f * k) + ((1280.0f - 355.0f * k) - (640.0f + 265.0f * k)) * (x - 905.0f) / 20.0f;
    return r;
}
// A scissor's columns x0, x1, rows y0, y1 in the game's pixels: all that its vertices can reach, as the zones differ by row.
inline void wide_hud_edges_scissor(float k, float y0, float y1, float* x0, float* x1) {
    const float a = wide_hud_edges_x(*x0, y0, k), b = wide_hud_edges_x(*x0, y1, k);
    const float c = wide_hud_edges_x(*x1, y0, k), d = wide_hud_edges_x(*x1, y1, k);
    *x0 = a < b ? a : b;
    *x1 = c > d ? c : d;
}
// The viewport of the pass being drawn: the whole target, unless one of the above applies.
inline void race_viewport(float rs, float squeeze, u32 hv, u32 vv, s32& x, s32& y, s32& w, s32& h) {
    x = y = 0;
    if (squeeze != 1.0f) {
        x = (s32)(WIDE_HUD_MIDDLE * rs * (1.0f - squeeze) + 0.5f);
        w = (s32)((float)w * squeeze + 0.5f);
    } else if (g_mirror_pass) {
        float sx, sy;
        camera_view_mirror_scale(&sx, &sy);
        if (sx != 1.0f || sy != 1.0f) {
            const float cx = ((float)(hv & 0xFFFF) + (float)(hv >> 16) * 0.5f) * rs, cy = ((float)(vv & 0xFFFF) + (float)(vv >> 16) * 0.5f) * rs;
            x = (s32)(cx * (1.0f - sx) + 0.5f);
            y = (s32)(cy * (1.0f - sy) + 0.5f);
            w = (s32)((float)w * sx + 0.5f);
            h = (s32)((float)h * sy + 0.5f);
        }
    }
}

// Wide screens: how much the race's 3D view is squeezed across its 16:9 target (1: not now), around column
// WIDE_HUD_MIDDLE. The game's camera keeps its own 16:9 projection whatever shape it is told, so this is what gives
// the wider view: its draws (into the 1280x720 frame, with depth) go narrower in the vertex shaders (gl_vp.cpp,
// misc.z and misc.w), and the present pass stretches the picture back to its real shape.
inline float wide_scene_squeeze(u32 surface_w, u32 surface_h, bool has_depth, int color_targets) {
    if (!has_depth || color_targets < 1 || surface_w != 1280 || surface_h != 720) return 1.0f;
    return camera_view_scene_squeeze();
}

// A pass drawing only into a 16-bit depth buffer is a shadow map.
inline float res_depth_only_scale(u32 zfmt) { return zfmt == 1 ? g_settings.shadow_scale : 1.0f; }
