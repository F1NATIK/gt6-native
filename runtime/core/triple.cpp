// Triple screens, Vulkan only (Kyle's ask, 14 Nov).
//
// Panorama (display_layout 1): one borderless window across three screens side by side, and one race picture as wide as
// all three (Hor+: the game's own wide-screen path in core/camera_view.cpp, at the window's shape plus the bezels). The
// HUD is the game's 16:9 HUD kept in the middle (camera_view_hud_squeeze), which at three equal screens is exactly the
// centre screen; the runtime's own overlay HUD is drawn on the centre screen too (vk_renderer.cpp draw_hud). Menus
// stay 16:9 in the middle, on the centre screen.
//
// Bezels (span_bezel_px): the picture is projected that much wider at each join, and the present pass skips those
// columns, so a straight line crossing a join stays straight behind the bezel.
//
// The screens: span_monitors "l,c,r" (display numbers in Windows' EnumDisplayMonitors order, as the launcher's Monitor
// list), or empty: three screens of one height, top to top, edge to edge, in the row that has the primary display.
#include "core/triple.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/common.h"
#include "core/settings.h"

namespace {

const float kMaxHalf = 82.0f;  // degrees: the widest half view the game is told (its frustum, for culling)
const float kDeg = 0.017453292519943f;

bool g_decided, g_on;
RECT g_scr[3];  // desktop coordinates
RECT g_win;

std::vector<RECT> monitors() {
    std::vector<RECT> list;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(m, &mi);
            ((std::vector<RECT>*)p)->push_back(mi.rcMonitor);
            return TRUE;
        },
        (LPARAM)&list);
    return list;
}

bool find_screens(RECT out[3]) {
    // GT6_TRIPLE_FAKE=<w>x<h> (measuring only, when the three screens are switched off): three screens of that size side
    // by side from the desktop's 0,0, whatever is connected; the window reaches past the desktop
    if (const char* f = getenv("GT6_TRIPLE_FAKE")) {
        int w = 0, h = 0;
        if (sscanf(f, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
            for (int i = 0; i < 3; i++) out[i] = RECT{i * w, 0, (i + 1) * w, h};
            LOGW("triple: GT6_TRIPLE_FAKE: three pretend screens of %dx%d", w, h);
            return true;
        }
    }
    const std::vector<RECT> mons = monitors();
    const std::string& want = g_settings.span_monitors;
    if (!want.empty()) {
        int n[3] = {0, 0, 0};
        if (sscanf(want.c_str(), "%d,%d,%d", &n[0], &n[1], &n[2]) != 3) {
            LOGW("triple: span_monitors '%s' is not three display numbers (left,centre,right)", want.c_str());
            return false;
        }
        for (int i = 0; i < 3; i++) {
            if (n[i] < 1 || n[i] > (int)mons.size()) {
                LOGW("triple: display %d of span_monitors '%s' is not connected (%d displays)", n[i], want.c_str(), (int)mons.size());
                return false;
            }
            out[i] = mons[n[i] - 1];
        }
        return true;
    }
    // automatic: a row of three edge-to-edge screens of one height; the one with the primary (0,0) in the middle
    // preferred. Any screen can be the middle one: another display elsewhere (Kyle's 4th, above the centre screen, 2 Dec)
    // must not break the row, so neighbours are found by their edges, not by sorted order.
    auto same_row = [](const RECT& a, const RECT& b) { return a.top == b.top && a.bottom == b.bottom; };
    int best[3] = {-1, -1, -1};
    const int n = (int)mons.size();
    for (int m = 0; m < n; m++) {
        int l = -1, r = -1;
        for (int i = 0; i < n; i++) {
            if (i == m || !same_row(mons[i], mons[m])) continue;
            if (mons[i].right == mons[m].left) l = i;
            if (mons[i].left == mons[m].right) r = i;
        }
        if (l < 0 || r < 0) continue;
        const RECT& b = mons[m];
        const bool primary = b.left <= 0 && b.right > 0 && b.top <= 0 && b.bottom > 0;
        if (best[1] < 0 || primary) best[0] = l, best[1] = m, best[2] = r;
        if (primary) break;
    }
    if (best[1] < 0) {
        LOGW("triple: no three screens side by side of one height found (%d displays)", n);
        return false;
    }
    for (int i = 0; i < 3; i++) out[i] = mons[best[i]];
    return true;
}

int g_mode;  // 0 one display, 1 panorama, 2 true triple (decided)

void decide() {
    if (g_decided) return;
    g_decided = true;
    Settings& s = g_settings;
    if (const char* e = getenv("GT6_DISPLAY_LAYOUT")) s.display_layout = atoi(e);
    if (s.display_layout != 1 && s.display_layout != 2) return;
    const char* r = getenv("GT6_RENDERER");
    const bool vulkan = r ? !strcmp(r, "vulkan") || !strcmp(r, "vk") : s.renderer == 1;
    if (!vulkan) {
        LOGW("triple: three screens need Vulkan; one display as usual");
        return;
    }
    if (s.display_layout == 2 && (s.upscaler || s.anti_aliasing == 2 || s.anti_aliasing == 4 || s.anti_aliasing == 5 || s.anti_aliasing == 8)) {
        // (TAA's motion vectors and MSAA's sample images are made for one view's width)
        LOGW("triple: true triple doesn't work with TAA / upscaling or MSAA yet: off for this run");
        s.upscaler = 0;
        s.anti_aliasing = 0;
    }
    if (!find_screens(g_scr)) return;
    for (int i = 0; i < 3; i++) {
        const RECT& a = g_scr[i];
        if (i && (a.top != g_scr[0].top || a.bottom != g_scr[0].bottom)) {
            LOGW("triple: the screens are not all one height and top; one display as usual");
            return;
        }
    }
    g_win = g_scr[0];
    for (int i = 1; i < 3; i++) {
        g_win.left = std::min(g_win.left, g_scr[i].left);
        g_win.right = std::max(g_win.right, g_scr[i].right);
    }
    const LONG cover = (g_scr[0].right - g_scr[0].left) + (g_scr[1].right - g_scr[1].left) + (g_scr[2].right - g_scr[2].left);
    if (cover != g_win.right - g_win.left || !(g_scr[0].right == g_scr[1].left && g_scr[1].right == g_scr[2].left)) {
        LOGW("triple: the screens are not edge to edge left to right (Windows' display arrangement); one display as usual");
        return;
    }
    g_mode = s.display_layout;
    g_on = g_mode == 1;
    s.window_mode = 1;
    s.hud_position = 0;
    if (g_mode == 1) {
        // (the window is its own shape: camera_view's "match the window", HUD centred)
        s.wide_aspect = 3;
        LOGI("triple: panorama %ldx%ld at %ld,%ld (screens %ld, %ld, %ld wide), bezels %d px, picture %.3f:1, %d rows", g_win.right - g_win.left,
             g_win.bottom - g_win.top, g_win.left, g_win.top, g_scr[0].right - g_scr[0].left, g_scr[1].right - g_scr[1].left,
             g_scr[2].right - g_scr[2].left, triple_bezel_px(), triple_panorama_aspect(), triple_rows());
        return;
    }
    s.wide_aspect = 0;  // (each view is the screen's own 16:9 shape)
    TripleGeometry g;
    triple_geometry(&g);
    // ("display_triple" on its own: the launcher offers Triple when it finds that word as a string in GT6.exe)
    LOGI("triple: %s", "display_triple");
    LOGI("triple: true triple %ldx%ld at %ld,%ld, %d rows; screens %.1f x %.1f cm, eye %.1f cm, gap %.1f cm, side angle %.1f deg%s; "
         "field of view: centre %.1f x %.1f deg, all three %.1f deg across, the game told %.1f deg high",
         g_win.right - g_win.left, g_win.bottom - g_win.top, g_win.left, g_win.top, triple_rows(), g.screen_w, g.screen_h, g.eye, g.gap,
         g.angle_deg, s.triple_angle ? "" : " (facing you)", g.centre_h_deg, g.centre_v_deg, g.total_deg, g.game_v_deg);
    if (g.capped) LOGW("triple: the side screens reach past %.0f degrees: the game's own view stops there, things beyond can appear late", kMaxHalf * 2);
}

TripleRect in_window(const RECT& r) { return {(int)(r.left - g_win.left), (int)(r.top - g_win.top), (int)(r.right - r.left), (int)(r.bottom - r.top)}; }

}  // namespace

bool triple_panorama() {
    decide();
    return g_on;
}

TripleRect triple_window() {
    decide();
    return {(int)g_win.left, (int)g_win.top, (int)(g_win.right - g_win.left), (int)(g_win.bottom - g_win.top)};
}

TripleRect triple_screen(int i) {
    decide();
    return in_window(g_scr[i < 0 ? 0 : i > 2 ? 2 : i]);
}

int triple_bezel_px() {
    const int b = g_settings.span_bezel_px;
    return b < 0 ? 0 : b > 400 ? 400 : b;
}

float triple_panorama_aspect() {
    const TripleRect w = triple_window();
    return w.h > 0 ? (float)(w.w + 2 * triple_bezel_px()) / (float)w.h : 16.0f / 9.0f;
}

int triple_rows() {
    const int r = g_settings.span_res;
    if (r > 0) return r;
    const int h = triple_window().h;  // (decides first)
    // Kyle's picks, 4 Dec (fake 3x 2560x1440 measurements, tools\measure_rest.ps1):
    // true triple has no TAA yet, so it draws 1.5x the rows (supersampling) up to 2160: 60.0 fps at 2160 (f5)
    if (g_mode == 2) return std::max(h, std::min(h * 3 / 2, 2160));
    // panorama with TAA: FSR over the 48:9 picture at 1440 rows gave 43.5 fps (f2b); at 1080 rows 58.1 (f4)
    if (g_mode == 1 && g_settings.anti_aliasing == 5) return std::min(h, 1080);
    return h;
}

bool triple_true() {
    decide();
    return g_mode == 2;
}

// Units: cm. The eye at the origin looking along +z; the centre screen in the plane z = eye, its middle straight ahead.
// The right screen is hinged at x = w/2 + gap on that plane and turned in by the angle, its own frame turned the same
// way: forward (sin a, cos a), right (cos a, -sin a). In that frame it sits at depth d' and spans u0 .. u0 + w across.
void triple_geometry(TripleGeometry* g) { triple_geometry_for(g, 0.0f); }

// cam_fov > 0 (radians, vertical): a race TV camera's own view on the centre screen (the eye as far from it as that
// view needs) and the sides turned to face that eye, so a long lens gives near-flat sides and a wide one turned-in sides
void triple_geometry_for(TripleGeometry* g, float cam_fov) {
    const Settings& s = g_settings;
    const TripleRect scr = triple_screen(1);
    const float px_w = scr.w > 0 ? (float)scr.w : 16.0f, px_h = scr.h > 0 ? (float)scr.h : 9.0f;
    const float diag = (s.triple_size_in > 5 && s.triple_size_in < 200 ? (float)s.triple_size_in : 32.0f) * 2.54f;
    g->screen_w = diag * px_w / sqrtf(px_w * px_w + px_h * px_h);
    g->screen_h = diag * px_h / sqrtf(px_w * px_w + px_h * px_h);
    g->gap = std::max(0, std::min(s.triple_bezel_mm, 200)) / 10.0f;
    const float half = g->screen_w * 0.5f;
    // the eye's distance: from the field of view across the centre screen when one is given
    const bool tv_cam = cam_fov > 0.0f;
    if (tv_cam) g->eye = g->screen_h * 0.5f / tanf(std::min(std::max(cam_fov, 0.5f * kDeg), 120.0f * kDeg) * 0.5f);
    else if (s.triple_fov >= 20 && s.triple_fov <= 160) g->eye = half / tanf(s.triple_fov * 0.5f * kDeg);
    else g->eye = s.triple_eye_cm >= 20 && s.triple_eye_cm <= 300 ? (float)s.triple_eye_cm : 70.0f;
    const float d = g->eye, A = half + g->gap;
    float a;
    if (!tv_cam && s.triple_angle > 0 && s.triple_angle < 90) a = s.triple_angle * kDeg;
    else {  // facing the eye: the line from the eye to the side screen's middle meets it square on (u0 + w/2 = 0)
        const float R = sqrtf(A * A + d * d), phi = atan2f(d, A);
        a = acosf(std::max(-1.0f, std::min(1.0f, -half / R))) - phi;
        a = std::max(0.0f, std::min(a, 85.0f * kDeg));
    }
    g->angle_deg = a / kDeg;
    const float dp = A * sinf(a) + d * cosf(a), u0 = A * cosf(a) - d * sinf(a);
    g->c_tx = half / d;
    g->c_ty = g->screen_h * 0.5f / d;
    g->s_xl = u0 / dp;
    g->s_xr = (u0 + g->screen_w) / dp;
    g->s_ty = g->screen_h * 0.5f / dp;
    g->centre_h_deg = 2.0f * atanf(g->c_tx) / kDeg;
    g->centre_v_deg = 2.0f * atanf(g->c_ty) / kDeg;
    float reach = a / kDeg + atanf(g->s_xr) / kDeg;  // the right screen's outer edge, from straight ahead
    reach = std::max(reach, g->centre_h_deg * 0.5f);
    g->total_deg = 2.0f * reach;
    g->capped = reach > kMaxHalf;
    const float game_half = std::min(reach + 2.0f, kMaxHalf);  // (a little more, for things that reach in from the side)
    // the game's frustum is 16:9: its vertical view for that half width, and never less than the screens' own heights
    float tv = tanf(game_half * kDeg) * 9.0f / 16.0f;
    tv = std::max(tv, std::max(g->c_ty, g->s_ty));
    g->game_v_deg = 2.0f * atanf(tv) / kDeg;
}

float triple_game_fov() {
    static float v = [] {
        TripleGeometry g;
        triple_geometry(&g);
        return g.game_v_deg * kDeg;
    }();
    return v;
}

// tp0 = (game's tan of half width, centre x scale, centre y scale, cos a), tp1 = (sin a, side x scale, side x offset,
// side y scale). The game's clip x is a_w * x_view with a_w = 1 / tan(half width), so x_view / depth comes back as
// clip x times tp0.x; the side screen's own projection is x_ndc = Ax * x' / d' + Ox (an off-centre frustum).
static void view_consts(const TripleGeometry& g, float game_fov, float out[8]) {
    const float tv = tanf(game_fov * 0.5f), th = tv * 16.0f / 9.0f;
    const float a = g.angle_deg * kDeg;
    out[0] = th;
    out[1] = th / g.c_tx;
    out[2] = tv / g.c_ty;
    out[3] = cosf(a);
    out[4] = sinf(a);
    out[5] = 2.0f / (g.s_xr - g.s_xl);  // (X = clip x * tp0.x is the view's own x, in the units of its depth, clip w)
    out[6] = -(g.s_xl + g.s_xr) / (g.s_xr - g.s_xl);
    out[7] = tv / g.s_ty;
}

void triple_view_consts(float game_fov, float out[8]) {
    static TripleGeometry g;
    static bool have;
    if (!have) {
        triple_geometry(&g);
        have = true;
    }
    view_consts(g, game_fov, out);
}

float triple_tv_game_fov(float cam_fov) {
    TripleGeometry g;
    triple_geometry_for(&g, cam_fov);
    return g.game_v_deg * kDeg;
}

void triple_tv_view_consts(float cam_fov, float out[8]) {
    TripleGeometry g;
    triple_geometry_for(&g, cam_fov);
    view_consts(g, g.game_v_deg * kDeg, out);
}

int triple_present_blits(float src_w, int, int, int, int, TripleBlit out[3]) {
    if (!triple_panorama()) return 0;
    const float virt = (float)(triple_window().w + 2 * triple_bezel_px());
    for (int i = 0; i < 3; i++) {
        const TripleRect d = triple_screen(i);
        const float vx = (float)(d.x + i * triple_bezel_px());  // where this screen starts in the projected picture
        out[i].src_x0 = src_w * vx / virt;
        out[i].src_x1 = src_w * (vx + d.w) / virt;
        out[i].dst = d;
    }
    return 3;
}
