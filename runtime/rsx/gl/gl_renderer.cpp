// OpenGL back end for the RSX: render surfaces live in GL textures keyed by their RSX
// address; draws are translated from NV4097 state (see gl_draw.cpp). Texture rows are kept in
// RSX memory order (row 0 = top), so presentation flips vertically.
#include "rsx/gl/gl_renderer_names.h"
#include "rsx/gl/gl_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <vector>

#include "core/hud.h"
#include "core/memory.h"

#include "rsx/renderer.h"
#include "rsx/rsx.h"

#include "core/camera_view.h"
#include "core/settings.h"
#include "rsx/res_passes.h"
#include "rsx/aa.h"

HWND rsx_window();
void rsx_count_present();

namespace rsx {
extern u32 g_regs[0x10000 / 4];
}

namespace glr {

using rsx::g_regs;
static HDC g_dc;
static HGLRC g_rc;
static bool g_ready;
static GLuint g_present_fbo, g_draw_fbo, g_cpu_tex;
static u64 g_draws, g_clears;
State g_state;
bool g_parallel_compile;

u32 reg(u32 method) { return g_regs[method >> 2]; }
f32 regf(u32 method) {
    f32 f;
    u32 v = g_regs[method >> 2];
    memcpy(&f, &v, 4);
    return f;
}

static void APIENTRY gl_debug(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar* msg, const void*) {
    if (severity == 0x9146 /*HIGH*/ || type == 0x824C /*ERROR*/) LOGW("GL: %s", msg);
}

static bool create_context() {
    HWND h = rsx_window();
    g_dc = GetDC(h);
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    int pf = ChoosePixelFormat(g_dc, &pfd);
    SetPixelFormat(g_dc, pf, &pfd);
    HGLRC tmp = wglCreateContext(g_dc);
    wglMakeCurrent(g_dc, tmp);
    typedef HGLRC(WINAPI * PFNCREATE)(HDC, HGLRC, const int*);
    PFNCREATE create = (PFNCREATE)(void*)wglGetProcAddress("wglCreateContextAttribsARB");
    if (create) {
        // (a debug context validates more on every call; GT6_GL_DEBUG=1 asks for one)
        static const bool debug = getenv("GT6_GL_DEBUG") != nullptr;
        const int attrs[] = {0x2091, 4, 0x2092, 5, 0x9126, 0x00000001 /*core*/, 0x2094, debug ? 0x0001 : 0, 0};
        HGLRC rc = create(g_dc, nullptr, attrs);
        if (rc) {
            wglMakeCurrent(g_dc, rc);
            wglDeleteContext(tmp);
            g_rc = rc;
        }
    }
    if (!g_rc) g_rc = tmp;
    if (!gl_load_functions()) {
        LOGE("OpenGL 4.5 functions missing");
        return false;
    }
    typedef BOOL(WINAPI * PFNSWAP)(int);
    // vsync off unless the launcher asks: SwapBuffers runs on the FIFO thread and must not block it
    if (PFNSWAP swap = (PFNSWAP)(void*)wglGetProcAddress("wglSwapIntervalEXT")) swap(g_settings.vsync ? 1 : 0);
    if (getenv("GT6_GL_DEBUG")) {
        glEnable(GL_DEBUG_OUTPUT);
        glDebugMessageCallback(gl_debug, nullptr);
    }
    LOGI("OpenGL: %s / %s / %s", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
    // compiles that run in driver threads, polled without blocking (shader builds must not stall the FIFO)
    GLint next = 0;
    glGetIntegerv(GL_NUM_EXTENSIONS, &next);
    for (GLint i = 0; i < next; i++) {
        const char* e = (const char*)glGetStringi(GL_EXTENSIONS, i);
        if (e && (!strcmp(e, "GL_KHR_parallel_shader_compile") || !strcmp(e, "GL_ARB_parallel_shader_compile")))
            g_parallel_compile = true;
    }
    if (g_parallel_compile) {
        typedef void(APIENTRY * PFNMAXTHREADS)(GLuint);
        PFNMAXTHREADS mt = (PFNMAXTHREADS)(void*)wglGetProcAddress("glMaxShaderCompilerThreadsKHR");
        if (!mt) mt = (PFNMAXTHREADS)(void*)wglGetProcAddress("glMaxShaderCompilerThreadsARB");
        if (mt) mt(0xFFFFFFFF);
    }
    LOGI("OpenGL: parallel shader compile %s", g_parallel_compile ? "available" : "not available");
    glGenFramebuffers(1, &g_present_fbo);
    glGenFramebuffers(1, &g_draw_fbo);
    glGenTextures(1, &g_cpu_tex);
    draw_init();
    return true;
}

static void ensure_ready() {
    if (g_ready) return;
    g_ready = true;
    if (!create_context()) fatal("cannot create an OpenGL 4.5 context");
}

// A context sharing objects with the renderer's, for a worker thread (made current there on the
// window's DC; workers never draw to it). Created on the thread that owns the renderer context.
bool create_shared_context(HDC* dc, HGLRC* rc) {
    typedef HGLRC(WINAPI * PFNCREATE)(HDC, HGLRC, const int*);
    PFNCREATE create = (PFNCREATE)(void*)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!create) return false;
    const int attrs[] = {0x2091, 4, 0x2092, 5, 0x9126, 0x00000001 /*core*/, 0};
    HGLRC c = create(g_dc, g_rc, attrs);
    if (!c) return false;
    *dc = g_dc;
    *rc = c;
    return true;
}

// ---- surfaces ----------------------------------------------------------------------
static std::map<u32, Surface> g_surfaces;  // key: guest address

static void gl_format(u32 fmt, bool depth, GLenum* ifmt) {
    if (depth) {
        *ifmt = fmt == 1 ? GL_DEPTH_COMPONENT16 : GL_DEPTH24_STENCIL8;
        return;
    }
    switch (fmt) {
    case 0xB: *ifmt = GL_RGBA16F; break;   // F_W16Z16Y16X16
    case 0xC: *ifmt = GL_RGBA32F; break;   // F_W32Z32Y32X32
    case 0xD: *ifmt = GL_R32F; break;      // F_X32
    case 0x3: *ifmt = GL_RGB565; break;
    case 0x9: *ifmt = GL_R8; break;        // B8
    case 0xA: *ifmt = GL_RG8; break;       // G8B8
    default: *ifmt = GL_RGBA8; break;
    }
}

u32 surface_bpp(u32 fmt, bool depth) {
    if (depth) return fmt == 1 ? 2 : 4;
    switch (fmt) {
    case 0xB: return 8;
    case 0xC: return 16;
    case 0x1: case 0x2: case 0x3: case 0xA: return 2;
    case 0x9: return 1;
    default: return 4;
    }
}

// GT6 uses one block of memory as targets of several formats within a frame (22c0000: the mirror and
// minimap in A8R8G8B8, the glare passes in FP16, a Z16 shadow pass), each format reading back only what
// it wrote. Each format keeps its own surface: the others are parked while one is drawn (re-creating
// them on every switch allocated ~100 MB per frame and lost their contents).
static std::map<u64, Surface> g_parked;
static u64 g_surface_tex_gen;  // bumped whenever a surface gets a new texture
static u64 park_key(u32 addr, bool depth, u32 fmt, float scale) {
    return (u64)addr << 16 | (u64)(scale * 8.0f + 0.5f) << 8 | (u64)depth << 7 | fmt;
}
static float surface_scale(u32 addr, u32 w, u32 h);
static void ms_forget(GLuint tex);  // (MSAA, below)

Surface* get_surface(u32 addr, u32 fmt, bool depth, u32 w, u32 h, u32 pitch, float scale) {
    auto it = g_surfaces.find(addr);
    const bool exact = depth || scale < 0;  // (res_atlas_scale)
    if (scale < 0) scale = -scale;
    if (scale == 0) scale = surface_scale(addr, w, h);
    // (a color target stays scaled once it is; depth buffers keep one texture per scale, see bind_render_targets)
    if (!exact && it != g_surfaces.end() && !it->second.depth && it->second.fmt == fmt) scale = std::max(scale, it->second.scale);
    if (it != g_surfaces.end() && (it->second.depth != depth || it->second.fmt != fmt || (exact && it->second.scale != scale))) {
        g_parked[park_key(addr, it->second.depth, it->second.fmt, it->second.scale)] = it->second;
        g_surfaces.erase(it);
        it = g_surfaces.end();
        auto p = g_parked.find(park_key(addr, depth, fmt, scale));
        if (p != g_parked.end()) {
            it = g_surfaces.emplace(addr, p->second).first;
            g_parked.erase(p);
        }
    }
    Surface old;
    bool keep = false;
    if (it != g_surfaces.end()) {
        Surface& s = it->second;
        if (s.depth == depth && s.fmt == fmt && s.w >= w && s.h >= h && s.scale == scale) {
            s.pitch = pitch;
            return &s;
        }
        // The same memory drawn with a bigger clip (GT6 shares one depth buffer between passes of
        // different sizes): grow the texture to cover both and keep what it holds.
        keep = s.depth == depth && s.fmt == fmt && s.pitch == pitch;
        if (keep) {
            ms_forget(s.tex);  // (MSAA: its picture into the texture before it is copied, see below)
            old = s;
            w = std::max(w, s.w);
            h = std::max(h, s.h);
        } else {
            ms_forget(s.tex);
            glDeleteTextures(1, &s.tex);
        }
        if (s.color_view) glDeleteTextures(1, &s.color_view);
        g_surfaces.erase(it);
    }
    Surface s;
    s.addr = addr;
    s.fmt = fmt;
    s.depth = depth;
    s.w = w;
    s.h = h;
    s.pitch = pitch;
    s.scale = scale;
    GLenum ifmt;
    gl_format(fmt, depth, &ifmt);
    glGenTextures(1, &s.tex);
    g_surface_tex_gen++;  // (texture ids of deleted surfaces recur: render-target attachments are redone)
    glBindTexture(GL_TEXTURE_2D, s.tex);
    glTexStorage2D(GL_TEXTURE_2D, 1, ifmt, res_px(scale, w), res_px(scale, h));
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    if (keep) {
        if (old.scale == scale)
            glCopyImageSubData(old.tex, GL_TEXTURE_2D, 0, 0, 0, 0, s.tex, GL_TEXTURE_2D, 0, 0, 0, 0, res_px(scale, old.w),
                               res_px(scale, old.h), 1);
        else
            scaled_blit(old.tex, 0, 0, res_px(old.scale, old.w), res_px(old.scale, old.h), s.tex, GL_TEXTURE_2D, 0, 0, 0,
                        res_px(scale, old.w), res_px(scale, old.h));
        glDeleteTextures(1, &old.tex);  // (ms_forget ran before the copy)
        s.dirty_gpu = old.dirty_gpu;
        s.gen = old.gen + 1;
    }
    LOGI("RSX: new %s surface %08x %ux%u fmt %x pitch %u%s", depth ? "depth" : "color", addr, w, h, fmt, pitch,
         keep ? " (grown)" : "");
    return &(g_surfaces[addr] = s);
}

Surface* find_surface(u32 addr) {
    auto it = g_surfaces.find(addr);
    return it == g_surfaces.end() ? nullptr : &it->second;
}

// The surface at addr to sample as texels of bpp bytes: the one drawn last unless that has another
// size per pixel and a parked one matches.
Surface* find_surface_for(u32 addr, u32 bpp, bool depth) {
    Surface* s = find_surface(addr);
    if (s && s->depth == depth && surface_bpp(s->fmt, depth) == bpp) return s;
    if (g_settings.res_custom) {  // the mirror's and the glare's scales of this memory: the one drawn last
        Surface* best = nullptr;
        for (auto it = g_parked.lower_bound((u64)addr << 16); it != g_parked.end() && (it->first >> 16) == addr; ++it)
            if (it->second.depth == depth && surface_bpp(it->second.fmt, depth) == bpp && (!best || it->second.bound > best->bound))
                best = &it->second;
        if (best) return best;
        return s;
    }
    for (auto it = g_parked.lower_bound((u64)addr << 16); it != g_parked.end() && (it->first >> 16) == addr; ++it)
        if (it->second.depth == depth && surface_bpp(it->second.fmt, depth) == bpp) return &it->second;
    return s;
}

GLenum surface_gl_format(const Surface* s) {
    GLenum ifmt;
    gl_format(s->fmt, s->depth, &ifmt);
    return ifmt;
}

// The color surface whose memory holds addr, and the pixel there (GT6 copies a 1280-wide target out
// in a 1024 and a 256 column part, the second starting inside the surface).
Surface* find_surface_at(u32 addr, u32* x, u32* y) {
    auto it = g_surfaces.upper_bound(addr);
    while (it != g_surfaces.begin()) {
        --it;
        Surface& s = it->second;
        if (addr - s.addr >= 0x10000000u) break;  // too far below
        if (s.depth || !s.pitch) continue;
        u32 off = addr - s.addr, bpp = surface_bpp(s.fmt, false);
        if (off / s.pitch < s.h && (off % s.pitch) / bpp < s.w) {
            *y = off / s.pitch;
            *x = (off % s.pitch) / bpp;
            return &s;
        }
    }
    return nullptr;
}

// ---- internal resolution (res_scale != 1) -----------------------------------------------------------
// Only the 3D view, its depth and the display buffers are scaled; everything else keeps the size the
// game gave it. A Surface's w and h stay in guest pixels, its texture is scale times larger.
//
// GT6 reads the 3D frame back into memory and its SPUs tone-map it, filter its edges and add the glare,
// row by row into the display buffer, at the game's resolution. They still get that frame (scaled down), so
// the game is unaffected; the hi-res picture is then made here from what they wrote:
//   final = up(SPU output) + tonemap(hi-res frame) - up(tonemap(frame the SPUs got))
// tonemap is the decoded part of their kernel (0x07520): byte = C * N(a) / D(a), a = A / 256.
// GT6_RES_COMPOSE: 0 only the upscaled SPU output, 1 the above, 2 tonemap(hi) + up(max(SPU - tonemap(lo), 0)).
void scaled_blit(GLuint src, s32 sx0, s32 sy0, s32 sx1, s32 sy1, GLuint dst, GLenum dst_target, u32 level, s32 dx0,
                 s32 dy0, s32 dx1, s32 dy1) {
    static GLuint fbo[2];
    if (!fbo[0]) glGenFramebuffers(2, fbo);
    GLint dfb = 0, rfb = 0;
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src, 0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dst_target, dst, level);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    glBlitFramebuffer(sx0, sy0, sx1, sy1, dx0, dy0, dx1, dy1, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

static bool res_is_display(u32 addr) {
    for (const rsx::DisplayBuffer& b : rsx::g_gcm.display)
        if (b.width && rsx::LOCAL_BASE + b.offset == addr) return true;
    return false;
}

// The 3D frame: a target of the display's size (the display buffers themselves are larger, GT6 grew them).
static bool res_is_frame(const Surface* s) {
    for (const rsx::DisplayBuffer& b : rsx::g_gcm.display)
        if (b.width && b.width == s->w && b.height == s->h) return true;
    return false;
}

static float surface_scale(u32 addr, u32 w, u32 h) {
    const float rs = g_settings.res_scale;
    if (rs == 1.0f) return 1.0f;
    // the display buffers, and targets of their size (the 3D view)
    for (const rsx::DisplayBuffer& b : rsx::g_gcm.display)
        if (b.width && (rsx::LOCAL_BASE + b.offset == addr || (b.width == w && b.height == h))) return rs;
    return 1.0f;
}

static GLuint g_hi_snap, g_lo_snap, g_up_tex;  // the 3D frame as drawn and as the SPUs got it; rows they wrote
static GLuint g_glare_hi, g_glare_lo;          // the same for the glare image
static s32 g_glare_w, g_glare_h;
static u64 g_glare_flip;
static u32 g_snap_w, g_snap_h, g_snap_src, g_up_w, g_up_h;
static float g_snap_scale;
static u64 g_snap_flip;
static bool g_snap_valid;

// The frame being read back for the SPUs: kept until what they make of it arrives (the target may be
// drawn to again before that).
static void res_snapshot(const Surface* s) {
    const s32 W = res_px(s->scale, s->w), H = res_px(s->scale, s->h);
    if (!g_hi_snap || g_snap_w != s->w || g_snap_h != s->h || g_snap_scale != s->scale) {
        if (g_hi_snap) glDeleteTextures(1, &g_hi_snap);
        if (g_lo_snap) glDeleteTextures(1, &g_lo_snap);
        glGenTextures(1, &g_hi_snap);
        glBindTexture(GL_TEXTURE_2D, g_hi_snap);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
        glGenTextures(1, &g_lo_snap);
        glBindTexture(GL_TEXTURE_2D, g_lo_snap);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, s->w, s->h);
        g_snap_w = s->w;
        g_snap_h = s->h;
        g_snap_scale = s->scale;
    }
    glCopyImageSubData(s->tex, GL_TEXTURE_2D, 0, 0, 0, 0, g_hi_snap, GL_TEXTURE_2D, 0, 0, 0, 0, W, H, 1);
    scaled_blit(g_hi_snap, 0, 0, W, H, g_lo_snap, GL_TEXTURE_2D, 0, 0, 0, s->w, s->h);
    g_snap_src = s->addr;
    g_snap_flip = rsx::g_gcm.flips;
    g_snap_valid = true;
}

// The glare image being read back for the SPUs at 480x270 (see res_compose).
static void res_glare_snapshot(const Surface* s, u32 w, u32 h) {
    const s32 W = res_px(s->scale, w), H = res_px(s->scale, h);
    if (!g_glare_hi || g_glare_w != W || g_glare_h != H) {
        if (g_glare_hi) glDeleteTextures(1, &g_glare_hi);
        if (g_glare_lo) glDeleteTextures(1, &g_glare_lo);
        glGenTextures(1, &g_glare_hi);
        glBindTexture(GL_TEXTURE_2D, g_glare_hi);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
        glGenTextures(1, &g_glare_lo);
        glBindTexture(GL_TEXTURE_2D, g_glare_lo);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
        g_glare_w = W;
        g_glare_h = H;
    }
    glCopyImageSubData(s->tex, GL_TEXTURE_2D, 0, 0, 0, 0, g_glare_hi, GL_TEXTURE_2D, 0, 0, 0, 0, W, H, 1);
    scaled_blit(g_glare_hi, 0, 0, W, H, g_glare_lo, GL_TEXTURE_2D, 0, 0, 0, w, h);
    g_glare_flip = rsx::g_gcm.flips;
}

static GLuint res_compose_program() {
    static GLuint prog;
    if (prog) return prog;
    const char* vs =
        "#version 450\n"
        "void main() { gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0); }\n";
    const char* fs =
        "#version 450\n"
        "layout(binding = 13) uniform sampler2D up_tex;\n"
        "layout(binding = 14) uniform sampler2D hi_tex;\n"
        "layout(binding = 15) uniform sampler2D lo_tex;\n"
        "layout(binding = 11) uniform sampler2D glare_hi;\n"
        "layout(binding = 12) uniform sampler2D glare_lo;\n"
        "layout(location = 0) uniform vec4 p;\n"     // scale, mode, a higher-resolution glare image is there
        "layout(location = 1) uniform vec4 rows;\n"  // first and last row written, last column
        "layout(location = 0) out vec4 o;\n"
        "vec3 tonemap(vec4 t) {\n"
        "  float a = floor(t.a * 255.0 + 0.5) / 256.0;\n"
        "  float d = (((2956.0017 * a + 6168.892) * a + 416.988) * a) + 1.0;\n"
        "  float n = (7432.796 * a + 2066.259) * a + 25.618;\n"
        "  return t.rgb * (n / d);\n"
        "}\n"
        "vec4 up_at(ivec2 q) { return texelFetch(up_tex, ivec2(clamp(q.x, int(rows.w), int(rows.z)), clamp(q.y, int(rows.x), int(rows.y))), 0); }\n"
        // (a menu's 3D view: the corner of the frame the SPUs got sits at rows.w, p.w of the picture)
        "ivec2 lo_last() { return rows.w + p.w > 0.0 ? ivec2(rows.z - rows.w, rows.y - rows.x) : textureSize(lo_tex, 0) - 1; }\n"
        "vec3 lo_at(ivec2 q) { return tonemap(texelFetch(lo_tex, clamp(q - ivec2(rows.w, p.w), ivec2(0), lo_last()), 0)); }\n"
        // bilinear, as the SPUs read it; they add it to the tone-mapped frame (the kernel's last step)
        "vec3 glare_at(sampler2D t, vec2 uv) {\n"
        "  ivec2 n = textureSize(t, 0);\n"
        "  vec2 g = uv * vec2(n) - 0.5, f = fract(g);\n"
        "  ivec2 i = ivec2(floor(g)), a = clamp(i, ivec2(0), n - 1), b = clamp(i + 1, ivec2(0), n - 1);\n"
        "  return mix(mix(texelFetch(t, a, 0).rgb, texelFetch(t, ivec2(b.x, a.y), 0).rgb, f.x),\n"
        "             mix(texelFetch(t, ivec2(a.x, b.y), 0).rgb, texelFetch(t, b, 0).rgb, f.x), f.y);\n"
        "}\n"
        "void main() {\n"
        "  vec2 g = gl_FragCoord.xy / p.x - 0.5, f = fract(g);\n"
        "  ivec2 i = ivec2(floor(g));\n"
        "  vec4 up = mix(mix(up_at(i), up_at(i + ivec2(1, 0)), f.x), mix(up_at(i + ivec2(0, 1)), up_at(i + ivec2(1, 1)), f.x), f.y);\n"
        "  vec3 c = up.rgb;\n"
        "  if (p.y != 0.0) {\n"
        "    vec3 lo = mix(mix(lo_at(i), lo_at(i + ivec2(1, 0)), f.x), mix(lo_at(i + ivec2(0, 1)), lo_at(i + ivec2(1, 1)), f.x), f.y);\n"
        "    vec3 hi = tonemap(texelFetch(hi_tex, ivec2(gl_FragCoord.xy) - ivec2(vec2(rows.w, p.w) * p.x + 0.5), 0));\n"
        "    c = p.y == 2.0 ? hi + max(up.rgb - lo, vec3(0.0)) : up.rgb + hi - lo;\n"
        "    if (p.z != 0.0) {\n"
        "      vec2 uv = gl_FragCoord.xy / vec2(textureSize(hi_tex, 0));\n"
        "      c += glare_at(glare_hi, uv) - glare_at(glare_lo, uv);\n"
        "    }\n"
        "  }\n"
        "  o = vec4(clamp(c, 0.0, 1.0), up.a);\n"
        "}\n";
    prog = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char* src = i ? fs : vs;
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        glAttachShader(prog, sh);
        glDeleteShader(sh);
    }
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        LOGE("internal resolution: composite shader failed: %s", log);
    }
    return prog;
}

// May run in the middle of setting up a draw, so all it changes is put back.
// A menu's 3D view (top_left): the frame's corner is at column x0, row first of the picture.
static void res_compose(Surface* s, u32 first, u32 last, u32 row_px, u32 x0 = 0, bool top_left = false) {
    static const float mode = getenv("GT6_RES_COMPOSE") ? (float)atof(getenv("GT6_RES_COMPOSE")) : 1.0f;
    static GLuint fbo, vao;
    if (!fbo) {
        glGenFramebuffers(1, &fbo);
        glGenVertexArrays(1, &vao);
    }
    GLint dfb = 0, rfb = 0, prog = 0, array = 0, unit = 0, tex[5], view[4], box[4];
    GLboolean mask[4];
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    glGetIntegerv(0x8B8D /*CURRENT_PROGRAM*/, &prog);
    glGetIntegerv(0x85B5 /*VERTEX_ARRAY_BINDING*/, &array);
    glGetIntegerv(0x84E0 /*ACTIVE_TEXTURE*/, &unit);
    glGetIntegerv(0x0BA2 /*VIEWPORT*/, view);
    glGetIntegerv(0x0C10 /*SCISSOR_BOX*/, box);
    glGetBooleanv(0x0C23 /*COLOR_WRITEMASK*/, mask);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST), blend = glIsEnabled(GL_BLEND), dtest = glIsEnabled(GL_DEPTH_TEST),
                    stest = glIsEnabled(GL_STENCIL_TEST), cull = glIsEnabled(GL_CULL_FACE);
    zq_pause(true);
    const bool glare = !top_left && g_glare_hi && rsx::g_gcm.flips - g_glare_flip <= 2 && bloom_strength() == 1.0f;  // (a changed strength: the SPUs' glare alone)
    const GLuint src[5] = {g_up_tex, g_hi_snap, g_lo_snap, glare ? g_glare_hi : g_lo_snap, glare ? g_glare_lo : g_lo_snap};
    static const int units[5] = {13, 14, 15, 11, 12};
    for (int i = 0; i < 5; i++) {
        glActiveTexture(GL_TEXTURE0 + units[i]);
        glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &tex[i]);
        glBindTexture(GL_TEXTURE_2D, src[i]);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->tex, 0);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    const u32 cols = std::min(row_px, g_snap_w);
    glViewport(0, 0, res_px(s->scale, cols), res_px(s->scale, g_snap_h));
    glEnable(GL_SCISSOR_TEST);
    glScissor(res_px(s->scale, x0), res_px(s->scale, first), res_px(s->scale, cols) - res_px(s->scale, x0), res_px(s->scale, last) - res_px(s->scale, first));
    glDisablei(GL_BLEND, 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMaski(0, 1, 1, 1, 1);
    glUseProgram(res_compose_program());
    const GLfloat p[4] = {s->scale, mode, glare ? 1.0f : 0.0f, top_left ? (float)first : 0.0f}, rows[4] = {(float)first, (float)(last - 1), (float)(row_px - 1), (float)x0};
    glUniform4fv(0, 1, p);
    glUniform4fv(1, 1, rows);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    // back as it was
    glUseProgram(prog);
    glBindVertexArray(array);
    for (int i = 0; i < 5; i++) {
        glActiveTexture(GL_TEXTURE0 + units[i]);
        glBindTexture(GL_TEXTURE_2D, tex[i]);
    }
    glActiveTexture(unit);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
    glViewport(view[0], view[1], view[2], view[3]);
    glScissor(box[0], box[1], box[2], box[3]);
    if (!scissor) glDisable(GL_SCISSOR_TEST);
    if (blend) glEnablei(GL_BLEND, 0);
    if (dtest) glEnable(GL_DEPTH_TEST);
    if (stest) glEnable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    zq_pause(false);
}

// ---- anti-aliasing: FXAA or SMAA on the SPUs' picture (see rsx/aa.h) --------------------------------------------------
static GLuint aa_program(const char* fs) {
    const char* vs = "#version 450\nvoid main() { gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0); }\n";
    GLuint prog = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char* src = i ? fs : vs;
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        glAttachShader(prog, sh);
        glDeleteShader(sh);
    }
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = "";
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        LOGE("anti-aliasing: shader failed: %s", log);
    }
    return prog;
}
static GLuint aa_texture(GLuint* t, s32* tw, s32* th, s32 W, s32 H) {
    if (!*t || *tw != W || *th != H) {
        if (*t) glDeleteTextures(1, t);
        glGenTextures(1, t);
        glBindTexture(GL_TEXTURE_2D, *t);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
        *tw = W;
        *th = H;
    }
    return *t;
}
// Filters the rect of the display buffer s in place, from a copy of it. Puts back all the state it changes.
static void aa_post(Surface* s, const AaRect& r) {
    static GLuint fxaa, smaa_e, smaa_w, smaa_b, fbo, vao, copy, edges, weights;
    static s32 cw, ch, ew, eh, ww, wh;
    if (surface_gl_format(s) != GL_RGBA8) return;  // (only the 8-bit picture)
    const int mode = aa_post_mode();
    const s32 W = res_px(s->scale, s->w), H = res_px(s->scale, s->h);
    const s32 x0 = std::min(res_px(s->scale, r.x0), W), y0 = std::min(res_px(s->scale, r.y0), H);
    const s32 x1 = std::min(res_px(s->scale, r.x1), W), y1 = std::min(res_px(s->scale, r.y1), H);
    if (x1 - x0 < 2 || y1 - y0 < 2 || !mode) return;
    if (!fbo) {
        fxaa = aa_program("#version 450\nlayout(binding = 13) uniform sampler2D src;\nlayout(location = 0) uniform vec4 r;\n" AA_FXAA_BODY);
        smaa_e = aa_program("#version 450\nlayout(binding = 13) uniform sampler2D src;\nlayout(location = 0) uniform vec4 r;\n" AA_SMAA_EDGES_BODY);
        smaa_w = aa_program("#version 450\nlayout(binding = 14) uniform sampler2D edg;\nlayout(location = 0) uniform vec4 r;\n" AA_SMAA_WEIGHTS_BODY);
        smaa_b = aa_program("#version 450\nlayout(binding = 13) uniform sampler2D src;\nlayout(binding = 14) uniform sampler2D wgt;\nlayout(location = 0) uniform vec4 r;\n" AA_SMAA_BLEND_BODY);
        glGenFramebuffers(1, &fbo);
        glGenVertexArrays(1, &vao);
    }
    aa_texture(&copy, &cw, &ch, W, H);
    glCopyImageSubData(s->tex, GL_TEXTURE_2D, 0, x0, y0, 0, copy, GL_TEXTURE_2D, 0, x0, y0, 0, x1 - x0, y1 - y0, 1);
    GLint dfb = 0, rfb = 0, cur = 0, array = 0, unit = 0, tex13 = 0, tex14 = 0, view[4], box[4];
    GLboolean mask[4];
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    glGetIntegerv(0x8B8D /*CURRENT_PROGRAM*/, &cur);
    glGetIntegerv(0x85B5 /*VERTEX_ARRAY_BINDING*/, &array);
    glGetIntegerv(0x84E0 /*ACTIVE_TEXTURE*/, &unit);
    glGetIntegerv(0x0BA2 /*VIEWPORT*/, view);
    glGetIntegerv(0x0C10 /*SCISSOR_BOX*/, box);
    glGetBooleanv(0x0C23 /*COLOR_WRITEMASK*/, mask);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST), blend = glIsEnabled(GL_BLEND), dtest = glIsEnabled(GL_DEPTH_TEST),
                    stest = glIsEnabled(GL_STENCIL_TEST), cull = glIsEnabled(GL_CULL_FACE);
    zq_pause(true);
    glActiveTexture(GL_TEXTURE0 + 13);
    glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &tex13);
    glActiveTexture(GL_TEXTURE0 + 14);
    glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &tex14);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    glViewport(0, 0, W, H);
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0, y0, x1 - x0, y1 - y0);
    glDisablei(GL_BLEND, 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMaski(0, 1, 1, 1, 1);
    glBindVertexArray(vao);
    const GLfloat rr[4] = {(float)x0, (float)y0, (float)(x1 - 1), (float)(y1 - 1)};
    // one full-screen pass into dst, reading t13 and t14
    const auto pass = [&](GLuint prog, GLuint dst, GLuint t13, GLuint t14) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst, 0);
        glActiveTexture(GL_TEXTURE0 + 13);
        glBindTexture(GL_TEXTURE_2D, t13);
        glActiveTexture(GL_TEXTURE0 + 14);
        glBindTexture(GL_TEXTURE_2D, t14);
        glUseProgram(prog);
        glUniform4fv(0, 1, rr);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    };
    if (mode == 1) {
        pass(fxaa, s->tex, copy, 0);
    } else {
        aa_texture(&edges, &ew, &eh, W, H);
        aa_texture(&weights, &ww, &wh, W, H);
        pass(smaa_e, edges, copy, 0);
        pass(smaa_w, weights, 0, edges);
        pass(smaa_b, s->tex, copy, weights);
    }
    glUseProgram(cur);
    glBindVertexArray(array);
    glActiveTexture(GL_TEXTURE0 + 13);
    glBindTexture(GL_TEXTURE_2D, tex13);
    glActiveTexture(GL_TEXTURE0 + 14);
    glBindTexture(GL_TEXTURE_2D, tex14);
    glActiveTexture(unit);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
    glViewport(view[0], view[1], view[2], view[3]);
    glScissor(box[0], box[1], box[2], box[3]);
    if (!scissor) glDisable(GL_SCISSOR_TEST);
    if (blend) glEnablei(GL_BLEND, 0);
    if (dtest) glEnable(GL_DEPTH_TEST);
    if (stest) glEnable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    zq_pause(false);
    s->gen++;
    static int logged;
    if (logged++ < 3) LOGI("anti-aliasing: %s on %08x, %d,%d to %d,%d", mode == 1 ? "FXAA" : "SMAA", s->addr, x0, y0, x1, y1);
}
static bool res_is_display(u32 addr);
// Before the first draw into a display buffer, and at the flip: the SPUs' picture there gets its filter.
static void aa_apply_pending(Surface* s) {
    AaRect r;
    if (s && !s->depth && res_is_display(s->addr) && aa_take_rect(s->addr, s->gen, &r)) aa_post(s, r);
}

// Rows the CPU/SPUs wrote, into a scaled surface: stretched in, and if they are the SPUs' picture of the
// frame kept by res_snapshot, composed with it.
static void upload_scaled(Surface* s, u32 first, u32 last, u32 row_px, const u32* px) {
    if (!g_up_tex || g_up_w < s->w || g_up_h < s->h) {
        if (g_up_tex) glDeleteTextures(1, &g_up_tex);
        g_up_w = std::max(g_up_w, s->w);
        g_up_h = std::max(g_up_h, s->h);
        glGenTextures(1, &g_up_tex);
        glBindTexture(GL_TEXTURE_2D, g_up_tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, g_up_w, g_up_h);
    }
    glBindTexture(GL_TEXTURE_2D, g_up_tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, row_px, last - first, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, px);
    scaled_blit(g_up_tex, 0, first, row_px, last, s->tex, GL_TEXTURE_2D, 0, 0, res_px(s->scale, first),
                res_px(s->scale, row_px), res_px(s->scale, last));
    const u32 end = std::min(last, g_snap_h);
    if (g_snap_valid && res_is_display(s->addr) && g_snap_scale == s->scale && first < end &&
        rsx::g_gcm.flips - g_snap_flip <= 2) {
        res_compose(s, first, end, row_px);
        g_wide_hud = camera_view_hud_squeeze();
        g_wide_hud_ea = s->addr;
        g_hud_phase = true, g_hud_draw_n = 0;
    }
}

// Rows of a 32-bit color surface the CPU or SPUs wrote since its memory was last looked at are
// uploaded (GT6's SPUs compose the 3D frame straight into the display buffer, then the GPU draws the
// HUD over it). Checked when a surface starts being drawn to or read, not per draw.
static u64 g_rt_epoch = 1;  // bumped when the render targets change
// Remembers what the surface's rows hold in guest memory, to tell later whether they were really written.
static void note_memory_rows(Surface* s, u32 first, u32 last) {
    if (s->row_hash.size() != s->h) {
        s->row_hash.assign(s->h, 0);
        first = 0;
        last = s->h;
    }
    const u32 row_bytes = std::min(s->w, s->pitch / 4) * 4;
    for (u32 y = first; y < last; y++) s->row_hash[y] = mem_hash(vm_ptr(s->addr + y * s->pitch), row_bytes);
}
// A menu's small 3D view (Racing Gear's driver, 293x373; the Tuning & Servicing panels, 1122x253): the SPUs write only
// that rectangle of the display buffer. The rest of its rows in memory is an old picture, which must not go over what
// the GPU drew there. The size comes from the copy for the SPUs, the place from which pixels first change.
static u32 g_part_w, g_part_h, g_part_x = ~0u, g_part_y = ~0u;
static u64 g_part_flip;
static void set_frame_part(u32 w, u32 h) {
    if (w != g_part_w || h != g_part_h) g_part_x = g_part_y = ~0u;
    g_part_w = w;
    g_part_h = h;
    g_part_flip = rsx::g_gcm.flips;
}
// Copies wider than 1024 go in two pieces, the second from column 1024; only its width tells a whole frame from a view.
static void note_frame_copy(const Surface* s, u32 sx, u32 w, u32 h) {
    if (sx == 0 && w < 1024) set_frame_part(w, h);
    else if (sx == 0 && h != g_part_h) set_frame_part(0, 0);
    else if (sx == 1024) (1024 + w < s->w || h < s->h) ? set_frame_part(1024 + w, h) : set_frame_part(0, 0);
}
// Returns true if it dealt with the rows [first, last) just written.
static bool compose_rect(Surface* s, u32 row_px, u32 first, u32 last) {
    if (g_part_w && rsx::g_gcm.flips - g_part_flip > 4) set_frame_part(0, 0);  // (the view has gone: a movie, say)
    const size_t n = (size_t)row_px * s->h;
    if (s->shadow.size() != n) {
        s->shadow.resize(n);
        first = 0;
        last = s->h;
    }
    for (u32 y = first; y < last; y++) {
        const u32* mem = (const u32*)vm_ptr(s->addr + y * s->pitch);
        u32* old = &s->shadow[(size_t)y * row_px];
        if (!memcmp(mem, old, row_px * 4)) continue;
        if (g_part_w) {
            u32 x = 0;
            while (mem[x] == old[x]) x++;
            g_part_x = std::min(g_part_x, x);
            g_part_y = std::min(g_part_y, y);
        }
        memcpy(old, mem, row_px * 4);
    }
    if (!g_part_w) return false;
    if (g_part_x >= row_px || g_part_y >= s->h) return true;  // (nothing of it has arrived yet)
    const u32 x = g_part_x, y = g_part_y, w = std::min(g_part_w, row_px - x), h = std::min(g_part_h, s->h - y);
    std::vector<u32> px((size_t)w * h);
    for (u32 r = 0; r < h; r++) memcpy(&px[(size_t)r * w], vm_ptr(s->addr + (y + r) * s->pitch + x * 4), w * 4);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (s->scale == 1.0f) {
        glBindTexture(GL_TEXTURE_2D, s->tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, px.data());
    } else {
        if (!g_up_tex || g_up_w < s->w || g_up_h < s->h) {
            if (g_up_tex) glDeleteTextures(1, &g_up_tex);
            g_up_w = std::max(g_up_w, s->w);
            g_up_h = std::max(g_up_h, s->h);
            glGenTextures(1, &g_up_tex);
            glBindTexture(GL_TEXTURE_2D, g_up_tex);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, g_up_w, g_up_h);
        }
        glBindTexture(GL_TEXTURE_2D, g_up_tex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, px.data());
        scaled_blit(g_up_tex, x, y, x + w, y + h, s->tex, GL_TEXTURE_2D, 0, res_px(s->scale, x), res_px(s->scale, y), res_px(s->scale, x + w), res_px(s->scale, y + h));
        // The panels come out sharp this way; the Racing Gear driver gets bright specks, so it stays stretched.
        if (w > 1024 && g_snap_valid && g_snap_scale == s->scale && x + w <= g_snap_w && y + h <= g_snap_h && rsx::g_gcm.flips - g_snap_flip <= 2)
            res_compose(s, y, y + h, x + w, x, true);
    }
    aa_note_rows(s->addr, x, y, w, h, rsx::g_gcm.flips, s->gen + 1);
    s->gen++;
    s->row_hash.clear();
    s->recomposed = true;
    return true;
}
void sync_surface_from_memory(Surface* s, bool always) {
    if (s->checked_epoch == g_rt_epoch && !always) return;
    s->checked_epoch = g_rt_epoch;
    compose_subsurfaces(s);
    if (s->depth || surface_bpp(s->fmt, false) != 4 || s->pitch < 4) return;
    u32 row_px = std::min(s->w, s->pitch / 4), first = 0, last = 0;
    const bool known = s->row_hash.size() == s->h;
    if (!vm::written_rows(s->addr, s->pitch * s->h, s->pitch, &first, &last)) {
        if (!known) note_memory_rows(s, 0, s->h);
        return;
    }
    last = std::min(last, s->h);
    if (first >= last) return;
    const auto upload = [&](u32 a, u32 b) {
        std::vector<u32> px((size_t)row_px * (b - a));
        for (u32 y = a; y < b; y++)
            memcpy(&px[(size_t)(y - a) * row_px], vm_ptr(s->addr + y * s->pitch), row_px * 4);
        if (s->scale != 1.0f) {
            upload_scaled(s, a, b, row_px, px.data());
        } else {
            glBindTexture(GL_TEXTURE_2D, s->tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, a, row_px, b - a, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, px.data());
        }
        if (res_is_display(s->addr)) aa_note_rows(s->addr, 0, a, row_px, b - a, rsx::g_gcm.flips, s->gen + 1);
        s->gen++;
        static int logged;
        if (logged++ < 10 || draw_logging()) LOGI("RSX: surface %08x rows %u-%u uploaded from memory", s->addr, a, b);
    };
    if (res_is_display(s->addr) && compose_rect(s, row_px, first, last)) return;
    // The SPUs recomposing a whole display buffer: it counts even where the bytes come out the same, since
    // the GPU has drawn over the last picture. (Nothing to compare then, and it happens every frame.)
    // (GT6 grew its display buffers past the 720 rows it composes, and a menu's 3D view is only some of the rows. A
    // paused or still picture comes out the same bytes: skipping those rows left the GPU's HUD and clears in them.)
    if ((first == 0 && last == s->h && (u64)s->pitch * s->h >= 0x40000 && !s->dirty_gpu) || (res_is_display(s->addr) && (u64)s->pitch * (last - first) >= 0x40000)) {
        s->row_hash.clear();
        s->recomposed = true;
        upload(first, last);
        return;
    }
    if (!known) {
        // Once the GPU has drawn here, memory holds whatever was there before (old pages still marked written): the
        // image is the contents. (Uploading it over a blit or a grown target gave the car pictures their black
        // and noisy bands.)
        const bool from_memory = !s->dirty_gpu || s->recomposed;
        s->recomposed = false;
        note_memory_rows(s, 0, s->h);
        if (from_memory) upload(first, last);
        return;
    }
    // Writes are only known per 4 KB page and other data shares pages with small surfaces, so what the GPU
    // drew stays unless the row's own bytes changed.
    for (u32 y = first; y < last;) {
        u64 h = mem_hash(vm_ptr(s->addr + y * s->pitch), row_px * 4);
        if (h == s->row_hash[y]) {
            y++;
            continue;
        }
        u32 end = y;
        for (; end < last; end++) {
            h = mem_hash(vm_ptr(s->addr + end * s->pitch), row_px * 4);
            if (h == s->row_hash[end]) break;
            s->row_hash[end] = h;
        }
        upload(y, end);
        y = end;
    }
}

// Render targets that lie inside another surface's memory (GT6 draws its shadow cascades into row
// slices of one atlas) are textures of their own; before the bigger surface is read, the parts drawn
// since are copied into it.
void compose_subsurfaces(Surface* s) {
    if (s->depth || !s->pitch) return;
    u32 bpp = surface_bpp(s->fmt, false);
    u64 end = (u64)s->addr + (u64)s->pitch * s->h;
    for (auto it = g_surfaces.upper_bound(s->addr); it != g_surfaces.end() && it->first < end; ++it) {
        Surface& sub = it->second;
        if (sub.depth || sub.pitch != s->pitch || surface_bpp(sub.fmt, false) != bpp || sub.composed_gen == sub.gen)
            continue;
        u32 off = sub.addr - s->addr, oy = off / s->pitch, ox = (off % s->pitch) / bpp;
        if (ox >= s->w || oy >= s->h) continue;
        u32 w = std::min(sub.w, s->w - ox), h = std::min(sub.h, s->h - oy);
        if (sub.scale == 1.0f && s->scale == 1.0f)
            glCopyImageSubData(sub.tex, GL_TEXTURE_2D, 0, 0, 0, 0, s->tex, GL_TEXTURE_2D, 0, ox, oy, 0, w, h, 1);
        else
            scaled_blit(sub.tex, 0, 0, res_px(sub.scale, w), res_px(sub.scale, h), s->tex, GL_TEXTURE_2D, 0,
                        res_px(s->scale, ox), res_px(s->scale, oy), res_px(s->scale, ox + w), res_px(s->scale, oy + h));
        sub.composed_gen = sub.gen;
        s->gen++;
    }
}

static u32 surface_ea(u32 dma, u32 offset) {
    return (dma & 0xF) == 1 ? rsx::io_to_ea(offset) : rsx::LOCAL_BASE + offset;
}

// Debug (GT6_FP_PROBE): probed programs also write their probe value into a 1280x720 texture of its
// own (colour attachment 4 of 1280x720 targets). It is copied when the 3D frame is read back for the
// SPUs and saved with every shot (frame_NNN_probe.bmp), pixel for pixel with what the frame shows.
bool g_cur_prog_probe;
static GLuint g_probe_tex, g_probe_snap;
static bool g_probe_attached;
static const bool g_probing = getenv("GT6_FP_PROBE") != nullptr;
bool probe_attached() { return g_probe_attached; }
static GLuint probe_texture(GLuint* t) {
    if (!*t) {
        glGenTextures(1, t);
        glBindTexture(GL_TEXTURE_2D, *t);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1280, 720);
    }
    return *t;
}
static void probe_snapshot() {
    static GLuint fbo[2];
    if (!fbo[0]) glGenFramebuffers(2, fbo);
    GLint dfb = 0, rfb = 0;
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo[0]);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, probe_texture(&g_probe_tex), 0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo[1]);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, probe_texture(&g_probe_snap), 0);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    glDisable(GL_SCISSOR_TEST);
    glBlitFramebuffer(0, 0, 1280, 720, 0, 0, 1280, 720, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
}

// The GL textures the draw FBO has attached: a draw sampling one of them needs a texture barrier.
static GLuint g_attached_tex[5];
bool texture_is_attached(GLuint tex) {
    for (GLuint t : g_attached_tex)
        if (t == tex) return true;
    return false;
}

// ---- anti-aliasing: MSAA for the race's 3D view (see rsx/aa.h) --------------------------------------------------------
// The 1280x720 frame and its depth buffer are drawn into multisampled renderbuffers instead of their textures. The
// textures get the resolved picture (and one sample of depth and stencil) whenever anything reads them and when the
// targets change. Whenever the frame is bound again after something else, the renderbuffers are filled from the
// textures first (colour and depth; stencil starts cleared), since the game may have changed them in between.
struct MsFrame {
    GLuint color = 0, depth = 0, fbo = 0, dst = 0, fill = 0, vao = 0, smp = 0;
    s32 w = 0, h = 0;
    int samples = 0;
    GLenum cfmt = 0;
    GLuint ctex = 0, ztex = 0;  // the textures the renderbuffers stand in for
    bool live = false;          // attached to the draw FBO for the frame
    bool dirty = false;         // drawn since the textures last got a resolve
};
static MsFrame g_ms;
static float g_zq_ms = 1.0f;  // occlusion counts: samples per pixel while the renderbuffers are drawn to, as a side length
static int ms_samples() {
    const int a = aa_setting();
    if ((a != 2 && a != 4 && a != 8) || g_aa_ab_off) return 0;
    static int most = -1;
    if (most < 0) {
        glGetIntegerv(GL_MAX_SAMPLES, &most);
        LOGI("anti-aliasing: MSAA %dx asked, %d the most this GPU does", a, most);
    }
    return std::min(a, std::max(most, 1));
}
// Colour and depth (and stencil) of the renderbuffers into the textures.
static void ms_resolve() {
    if (!g_ms.live || !g_ms.dirty) return;
    GLint dfb = 0, rfb = 0;
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    GLboolean mask[4], zmask = 1;
    glGetBooleanv(0x0C23 /*COLOR_WRITEMASK*/, mask);
    glGetBooleanv(0x0B72 /*DEPTH_WRITEMASK*/, &zmask);
    GLint smask = 0;
    glGetIntegerv(0x0B98 /*STENCIL_WRITEMASK*/, &smask);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    glColorMaski(0, 1, 1, 1, 1);
    glDepthMask(1);
    glStencilMask(0xFF);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_ms.fbo);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_ms.dst);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_ms.ctex, 0);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, g_ms.ztex, 0);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    zq_pause(true);
    glBlitFramebuffer(0, 0, g_ms.w, g_ms.h, 0, 0, g_ms.w, g_ms.h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBlitFramebuffer(0, 0, g_ms.w, g_ms.h, 0, 0, g_ms.w, g_ms.h, GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT, GL_NEAREST);
    zq_pause(false);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    glDepthMask(zmask);
    glStencilMask((GLuint)smask);
    g_ms.dirty = false;
}
// Before anything reads a surface's texture, and before one is deleted.
void ms_before_read(const Surface* s) {
    if (s && g_ms.live && g_ms.dirty && (s->tex == g_ms.ctex || s->tex == g_ms.ztex)) ms_resolve();
}
static void ms_forget(GLuint tex) {
    if (!g_ms.live || (tex != g_ms.ctex && tex != g_ms.ztex)) return;
    ms_resolve();
    g_ms.live = false;
    g_ms.ctex = g_ms.ztex = 0;
}
// The textures into the renderbuffers: a full-screen draw writing colour and depth to every sample.
static void ms_fill() {
    if (!g_ms.fill) {
        const char* vs = "#version 450\nvoid main() { gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0); }\n";
        const char* fs =
            "#version 450\n"
            "layout(binding = 13) uniform sampler2D ctex;\n"
            "layout(binding = 14) uniform sampler2D ztex;\n"
            "layout(location = 0) out vec4 o;\n"
            "void main() { ivec2 c = ivec2(gl_FragCoord.xy); o = texelFetch(ctex, c, 0); gl_FragDepth = texelFetch(ztex, c, 0).r; }\n";
        g_ms.fill = glCreateProgram();
        for (int i = 0; i < 2; i++) {
            GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
            const char* src = i ? fs : vs;
            glShaderSource(sh, 1, &src, nullptr);
            glCompileShader(sh);
            glAttachShader(g_ms.fill, sh);
            glDeleteShader(sh);
        }
        glLinkProgram(g_ms.fill);
        GLint ok = 0;
        glGetProgramiv(g_ms.fill, GL_LINK_STATUS, &ok);
        if (!ok) LOGE("anti-aliasing: MSAA fill shader failed");
        glGenVertexArrays(1, &g_ms.vao);
        glGenSamplers(1, &g_ms.smp);
        glSamplerParameteri(g_ms.smp, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glSamplerParameteri(g_ms.smp, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glSamplerParameteri(g_ms.smp, 0x884C /*TEXTURE_COMPARE_MODE*/, 0 /*NONE*/);
    }
    GLint dfb = 0, rfb = 0, cur = 0, array = 0, unit = 0, t13 = 0, t14 = 0, s13 = 0, s14 = 0, view[4], dfunc = 0, smask = 0;
    GLboolean mask[4], zmask = 1;
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    glGetIntegerv(0x8B8D /*CURRENT_PROGRAM*/, &cur);
    glGetIntegerv(0x85B5 /*VERTEX_ARRAY_BINDING*/, &array);
    glGetIntegerv(0x84E0 /*ACTIVE_TEXTURE*/, &unit);
    glGetIntegerv(0x0BA2 /*VIEWPORT*/, view);
    glGetIntegerv(0x0B74 /*DEPTH_FUNC*/, &dfunc);
    glGetIntegerv(0x0B98 /*STENCIL_WRITEMASK*/, &smask);
    glGetBooleanv(0x0C23 /*COLOR_WRITEMASK*/, mask);
    glGetBooleanv(0x0B72 /*DEPTH_WRITEMASK*/, &zmask);
    const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST), blend = glIsEnabled(GL_BLEND), dtest = glIsEnabled(GL_DEPTH_TEST),
                    stest = glIsEnabled(GL_STENCIL_TEST), cull = glIsEnabled(GL_CULL_FACE);
    zq_pause(true);
    glBindFramebuffer(GL_FRAMEBUFFER, g_ms.fbo);
    GLenum b0 = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &b0);
    glDisable(GL_SCISSOR_TEST);
    glDisablei(GL_BLEND, 0);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glColorMaski(0, 1, 1, 1, 1);
    glDepthMask(1);
    glStencilMask(0xFF);
    glClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_ALWAYS);
    glViewport(0, 0, g_ms.w, g_ms.h);
    glActiveTexture(GL_TEXTURE0 + 13);
    glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &t13);
    glGetIntegerv(0x8919 /*SAMPLER_BINDING*/, &s13);
    glBindTexture(GL_TEXTURE_2D, g_ms.ctex);
    // (the game's swizzle on the colour texture would apply to texelFetch too)
    GLint swz[4];
    glGetTexParameteriv(GL_TEXTURE_2D, 0x8E46 /*TEXTURE_SWIZZLE_RGBA*/, swz);
    static const GLint ident[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
    glTexParameteriv(GL_TEXTURE_2D, 0x8E46, ident);
    glBindSampler(13, g_ms.smp);
    glActiveTexture(GL_TEXTURE0 + 14);
    glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &t14);
    glGetIntegerv(0x8919 /*SAMPLER_BINDING*/, &s14);
    glBindTexture(GL_TEXTURE_2D, g_ms.ztex);
    glBindSampler(14, g_ms.smp);
    glUseProgram(g_ms.fill);
    glBindVertexArray(g_ms.vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    // back as it was
    glUseProgram(cur);
    glBindVertexArray(array);
    glBindSampler(14, s14);
    glBindTexture(GL_TEXTURE_2D, t14);
    glActiveTexture(GL_TEXTURE0 + 13);
    glBindTexture(GL_TEXTURE_2D, g_ms.ctex);
    glTexParameteriv(GL_TEXTURE_2D, 0x8E46, swz);
    glBindTexture(GL_TEXTURE_2D, t13);
    glBindSampler(13, s13);
    glActiveTexture(unit);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
    glViewport(view[0], view[1], view[2], view[3]);
    glDepthFunc(dfunc);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (blend) glEnablei(GL_BLEND, 0);
    if (!dtest) glDisable(GL_DEPTH_TEST);
    if (stest) glEnable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    glColorMaski(0, mask[0], mask[1], mask[2], mask[3]);
    glDepthMask(zmask);
    glStencilMask((GLuint)smask);
    zq_pause(false);
}
// The renderbuffers for these surfaces (made again when the size, format or sample count changes).
static bool ms_prepare(const Surface* c, const Surface* z, int samples) {
    const s32 W = res_px(c->scale, c->w), H = res_px(c->scale, c->h);
    const GLenum cf = surface_gl_format(c);
    if (!g_ms.fbo) {
        glGenFramebuffers(1, &g_ms.fbo);
        glGenFramebuffers(1, &g_ms.dst);
    }
    if (!g_ms.color || g_ms.w != W || g_ms.h != H || g_ms.samples != samples || g_ms.cfmt != cf) {
        if (g_ms.color) glDeleteRenderbuffers(1, &g_ms.color);
        if (g_ms.depth) glDeleteRenderbuffers(1, &g_ms.depth);
        glGenRenderbuffers(1, &g_ms.color);
        glBindRenderbuffer(GL_RENDERBUFFER, g_ms.color);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, cf, W, H);
        glGenRenderbuffers(1, &g_ms.depth);
        glBindRenderbuffer(GL_RENDERBUFFER, g_ms.depth);
        glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, GL_DEPTH24_STENCIL8, W, H);
        GLint dfb = 0;
        glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_ms.fbo);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_ms.color);
        glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_ms.depth);
        const GLenum st = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
        g_ms.w = W;
        g_ms.h = H;
        g_ms.samples = samples;
        g_ms.cfmt = cf;
        LOGI("anti-aliasing: MSAA %dx buffers %dx%d, format %x: %s", samples, W, H, cf, st == 0x8CD5 /*COMPLETE*/ ? "ready" : "not usable");
        if (st != 0x8CD5) {
            glDeleteRenderbuffers(1, &g_ms.color);
            glDeleteRenderbuffers(1, &g_ms.depth);
            g_ms.color = g_ms.depth = 0;
            return false;
        }
    }
    g_ms.ctex = c->tex;
    g_ms.ztex = z->tex;
    return true;
}

// Bind the current NV4097 render targets to the draw FBO; returns false if nothing to draw to.
static bool g_clearing_zs;  // do_clear is about to clear depth or stencil
bool bind_render_targets() {
    u32 fmtreg = reg(0x0208);
    u32 cfmt = fmtreg & 0x1F, zfmt = (fmtreg >> 5) & 7;
    u32 clip_w = reg(0x0200) >> 16, clip_h = reg(0x0204) >> 16;
    u32 clip_x = reg(0x0200) & 0xFFFF, clip_y = reg(0x0204) & 0xFFFF;
    u32 w = clip_x + clip_w, h = clip_y + clip_h;
    if (!w || !h) return false;
    u32 target = reg(0x0220);
    static const u32 off_reg[4] = {0x0210, 0x0218, 0x0288, 0x028C}, pitch_reg[4] = {0x020C, 0x021C, 0x0280, 0x0284},
                     dma_reg[4] = {0x0194, 0x018C, 0x01B4, 0x01B8};
    int list[4], n = 0;
    switch (target) {
    case 0x01: list[n++] = 0; break;
    case 0x02: list[n++] = 1; break;
    case 0x13: list[n++] = 0; list[n++] = 1; break;
    case 0x17: list[n++] = 0; list[n++] = 1; list[n++] = 2; break;
    case 0x1F: list[n++] = 0; list[n++] = 1; list[n++] = 2; list[n++] = 3; break;
    default: break;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, g_draw_fbo);
    GLenum bufs[4];
    for (int i = 0; i < 4; i++) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, 0, 0);
    memset(g_attached_tex, 0, sizeof(g_attached_tex));
    // SET_WINDOW_OFFSET moves where pixels land in memory, not the window coordinates (viewport, scissor,
    // WPOS). GT6 draws the faces of its environment cube this way: each at a base n rows short, offset n.
    const u32 wox = reg(0x02B8) & 0xFFFF, woy = reg(0x02B8) >> 16;
    static u32 last_target[4];
    float pass_scale = 0;  // all the targets of a pass draw at the scale of the first
    g_mirror_pass = false;
    Surface* first_color = nullptr;
    for (int i = 0; i < n; i++) {
        int k = list[i];
        u32 pitch = reg(pitch_reg[k]);
        u32 ea = surface_ea(reg(dma_reg[k]), reg(off_reg[k])) + woy * pitch + wox * surface_bpp(cfmt, false);
        if (ea != last_target[i]) g_rt_epoch++;  // a new pass: surfaces get checked for CPU/SPU writes again
        static const bool copy_log = getenv("GT6_COPY_LOG") != nullptr;  // debug: first use of each target
        if (copy_log && ea != last_target[i]) {
            static std::map<u64, int> seen;
            if (!seen[(u64)ea << 32 | w << 16 | h]++)
                LOGI("target %08x %ux%u pitch %u fmt %u, flip %llu", ea, w, h, pitch, cfmt, (unsigned long long)rsx::g_gcm.flips);
        }
        last_target[i] = ea;
        float scale = pass_scale;
        if (!i) {
            g_target_ea = ea;
            const u32 pass_z = surface_ea(reg(0x0198), reg(0x0214)) + woy * reg(0x022C) + wox * surface_bpp(zfmt, true);
            scale = res_atlas_scale(ea, cfmt, pass_z, w);
            g_mirror_pass = res_is_mirror_pass(ea, cfmt, pass_z, w);
        }
        Surface* s = get_surface(ea, cfmt, false, w, h, pitch, scale);
        if (!i) first_color = s;
        pass_scale = s->scale;
        static u64 bound_count;
        s->bound = ++bound_count;
        sync_surface_from_memory(s);
        if (!i) aa_apply_pending(s);  // (the SPUs' picture, before the HUD goes over it)
        s->dirty_gpu = true;
        s->gen++;  // about to be drawn to
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + i, GL_TEXTURE_2D, s->tex, 0);
        g_attached_tex[i] = s->tex;
        bufs[i] = GL_COLOR_ATTACHMENT0 + i;
    }
    g_probe_attached = g_probing && n == 1 && w == 1280 && h == 720 && g_cur_prog_probe;
    if (g_probing)
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + 4, GL_TEXTURE_2D,
                               g_probe_attached ? probe_texture(&g_probe_tex) : 0, 0);
    if (g_probe_attached) {
        GLenum pb[5] = {bufs[0], GL_NONE, GL_NONE, GL_NONE, GL_COLOR_ATTACHMENT0 + 4};
        glDrawBuffers(5, pb);
    } else {
        glDrawBuffers(n, bufs);
    }
    if (!n) {
        pass_scale = res_depth_only_scale(zfmt);
        if (pass_scale == 1.0f) pass_scale = surface_scale(0, w, h);
    }
    u32 zpitch = reg(0x022C);
    g_state.depth_surface = nullptr;
    bool use_z = zfmt && zpitch >= 64;
    const u32 z_ea = use_z ? surface_ea(reg(0x0198), reg(0x0214)) + woy * zpitch + wox * surface_bpp(zfmt, true) : 0;
    if (use_z && !reg(0x0A74) && !reg(0x0328) && !g_clearing_zs) {
        // GT6 leaves its one depth buffer set during passes of other sizes that do not use it, then samples
        // what the 3D view drew there: a pass at another scale that does not use it must not replace it.
        Surface* cur = find_surface(z_ea);
        if (cur && cur->depth && cur->scale != pass_scale) use_z = false;
    }
    if (use_z) {
        u32 ea = z_ea;
        Surface* z = get_surface(ea, zfmt, true, w, h, zpitch, pass_scale);
        glFramebufferTexture2D(GL_FRAMEBUFFER, zfmt == 1 ? GL_DEPTH_ATTACHMENT : GL_DEPTH_STENCIL_ATTACHMENT,
                               GL_TEXTURE_2D, z->tex, 0);
        g_attached_tex[4] = z->tex;
        if (zfmt == 1) glFramebufferTexture2D(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
        g_state.depth_surface = z;
    } else {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, 0, 0);
    }
    {  // anti-aliasing: the race's 3D view into the multisampled renderbuffers (see above)
        const int ns = ms_samples();
        Surface* zs = g_state.depth_surface;
        const bool want = ns > 1 && n == 1 && first_color && zs && zfmt == 2 && w == 1280 && h == 720 && !g_probe_attached;
        const bool same = want && g_ms.live && g_ms.ctex == first_color->tex && g_ms.ztex == zs->tex && g_ms.samples == ns;
        if (g_ms.live && !same) {
            ms_resolve();
            g_ms.live = false;
        }
        if (want && !same && ms_prepare(first_color, zs, ns)) {
            ms_fill();
            g_ms.live = true;
        }
        const float zq = g_ms.live ? sqrtf((float)g_ms.samples) : 1.0f;
        if (zq != g_zq_ms) {  // (a query per sample count, as per scale)
            zq_pause(true);
            g_zq_ms = zq;
            zq_pause(false);
        }
        if (g_ms.live) {
            glBindFramebuffer(GL_FRAMEBUFFER, g_draw_fbo);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, g_ms.color);
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER, g_ms.depth);
            g_attached_tex[0] = g_attached_tex[4] = 0;
            g_ms.dirty = true;
        }
    }
    g_state.surface_w = w;
    g_state.surface_h = h;
    g_state.color_targets = n;
    g_state.depth_fmt = use_z ? zfmt : 0;
    if (g_state.scale != pass_scale) {  // the occlusion count goes by guest pixels: a query per scale
        zq_pause(true);
        g_state.scale = pass_scale;
        zq_pause(false);
    }
    return n > 0 || g_state.depth_fmt;
}

static void do_clear(u32 mask) {
    g_clearing_zs = (mask & 3) != 0;
    const bool bound = bind_render_targets();
    g_clearing_zs = false;
    if (!bound) return;
    g_clears++;
    static const u32 trace_w = getenv("GT6_TRACE_SURF") ? (u32)atoi(getenv("GT6_TRACE_SURF")) : 0;  // see gl_draw.cpp
    if (draw_logging() || (trace_w && g_state.surface_w == trace_w))
        LOGI("fclear mask %02x color %x zeta %x %ux%u, rect %08x %08x, value %08x, zs %08x depth fmt %u, clip %08x %08x sc %08x %08x",
             mask, reg(0x0210), reg(0x0214), g_state.surface_w, g_state.surface_h, reg(0x1D98), reg(0x1D9C), reg(0x1D90),
             reg(0x1D8C), g_state.depth_fmt, reg(0x0200), reg(0x0204), reg(0x08C0), reg(0x08C4));
    // clear rectangle
    u32 cx = reg(0x1D98) & 0xFFFF, cw = reg(0x1D98) >> 16, cy = reg(0x1D9C) & 0xFFFF, ch = reg(0x1D9C) >> 16;
    if (!cw || !ch) cx = cy = 0, cw = g_state.surface_w, ch = g_state.surface_h;
    // clears stay inside SET_SCISSOR too (GT6 sets it for each clear)
    {
        u32 sx = reg(0x08C0) & 0xFFFF, sw = reg(0x08C0) >> 16, sy = reg(0x08C4) & 0xFFFF, sh = reg(0x08C4) >> 16;
        if (sw && sh) {
            u32 x1 = std::min(cx + cw, sx + sw), y1 = std::min(cy + ch, sy + sh);
            cx = std::max(cx, sx);
            cy = std::max(cy, sy);
            cw = x1 > cx ? x1 - cx : 0;
            ch = y1 > cy ? y1 - cy : 0;
        }
    }
    glEnable(GL_SCISSOR_TEST);
    {
        const float rs = g_state.scale;
        glScissor(res_px(rs, cx), res_px(rs, cy), res_px(rs, cx + cw) - res_px(rs, cx), res_px(rs, cy + ch) - res_px(rs, cy));
    }
    if (mask & 0xF0) {
        u32 cc = reg(0x1D90);
        u32 cm = reg(0x0324);
        (void)cm;
        GLfloat col[4] = {((cc >> 16) & 0xFF) / 255.0f, ((cc >> 8) & 0xFF) / 255.0f, (cc & 0xFF) / 255.0f,
                          (cc >> 24) / 255.0f};
        for (int i = 0; i < g_state.color_targets; i++) {
            glColorMaski(i, (mask & 0x10) != 0, (mask & 0x20) != 0, (mask & 0x40) != 0, (mask & 0x80) != 0);
            glClearBufferfv(GL_COLOR, i, col);
        }
        // debug (GT6_FP_PROBE): a new 1280x720 frame starts the probe image afresh
        if (g_probing && g_state.color_targets == 1 && g_state.surface_w == 1280 && g_state.surface_h == 720) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + 4, GL_TEXTURE_2D, probe_texture(&g_probe_tex), 0);
            GLenum pb[5] = {GL_COLOR_ATTACHMENT0, GL_NONE, GL_NONE, GL_NONE, GL_COLOR_ATTACHMENT0 + 4};
            glDrawBuffers(5, pb);
            glColorMaski(4, 1, 1, 1, 1);
            const GLfloat black[4] = {0, 0, 0, 1};
            glClearBufferfv(GL_COLOR, 4, black);
            glDrawBuffers(1, pb);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0 + 4, GL_TEXTURE_2D, 0, 0);
            g_probe_attached = false;
        }
    }
    if ((mask & 3) && g_state.depth_fmt) {
        u32 zs = reg(0x1D8C);
        GLfloat depth = g_state.depth_fmt == 1 ? (zs & 0xFFFF) / 65535.0f : (zs >> 8) / 16777215.0f;
        glDepthMask((mask & 1) ? GL_TRUE : GL_FALSE);
        glStencilMaskSeparate(GL_FRONT_AND_BACK, (mask & 2) ? reg(0x032C) & 0xFF : 0);
        if (g_state.depth_fmt == 2) glClearBufferfi(GL_DEPTH_STENCIL, 0, depth, zs & 0xFF);
        else glClearBufferfv(GL_DEPTH, 0, &depth);
        if (g_state.depth_surface) g_state.depth_surface->gen++;
    }
    glDisable(GL_SCISSOR_TEST);
    for (int i = 0; i < 4; i++) glColorMaski(i, 1, 1, 1, 1);
    glDepthMask(GL_TRUE);
    glStencilMaskSeparate(GL_FRONT_AND_BACK, 0xFF);
}

// Rows [first, last) of a 32-bit colour surface, from the GPU into guest memory ([A R G B] texels).
void ms_before_read(const Surface* s);
static void write_back_rows(Surface* s, u32 first, u32 last) {
    ms_before_read(s);
    u32 row_px = std::min(s->w, s->pitch / 4);
    if (first >= last || !vm::is_committed(s->addr + first * s->pitch, (last - first) * s->pitch)) return;
    static GLuint fbo, down;
    static u32 down_w, down_h;
    if (!fbo) glGenFramebuffers(1, &fbo);
    GLuint tex = s->tex;
    if (s->scale != 1.0f) {  // memory has the guest's size: scaled down first
        if (!down || down_w < row_px || down_h < last) {
            if (down) glDeleteTextures(1, &down);
            down_w = std::max(down_w, row_px);
            down_h = std::max(down_h, last);
            glGenTextures(1, &down);
            glBindTexture(GL_TEXTURE_2D, down);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, down_w, down_h);
        }
        scaled_blit(s->tex, 0, res_px(s->scale, first), res_px(s->scale, row_px), res_px(s->scale, last), down, GL_TEXTURE_2D, 0,
                    0, first, row_px, last);
        tex = down;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    std::vector<u32> px((size_t)row_px * (last - first));
    glReadPixels(0, first, row_px, last - first, GL_BGRA, GL_UNSIGNED_BYTE, px.data());
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    for (u32 y = first; y < last; y++) {
        u32* out = (u32*)vm_ptr(s->addr + y * s->pitch);
        const u32* in = &px[(size_t)(y - first) * row_px];
        for (u32 x = 0; x < row_px; x++) out[x] = __builtin_bswap32(in[x]);
    }
    vm::forget_writes(s->addr + first * s->pitch, (last - first) * s->pitch);
    if (s->row_hash.size() == s->h) note_memory_rows(s, first, last);
}

// NV0039 memory-to-memory copy (subchannel 1 in libgcm's default object layout)
static void nv0039_transfer() {
    u32 base = 0x2000;
    u32 in = reg(base + 0x30C), out = reg(base + 0x310);
    s32 pin = (s32)reg(base + 0x314), pout = (s32)reg(base + 0x318);
    u32 len = reg(base + 0x31C), lines = reg(base + 0x320);
    u32 dma_in = reg(base + 0x184), dma_out = reg(base + 0x188);
    u32 src = surface_ea(dma_in, in), dst = surface_ea(dma_out, out);
    static const bool copy_log = getenv("GT6_COPY_LOG") != nullptr;  // debug: every copy, with its source surface
    if (draw_logging() || copy_log) {
        u32 ox = 0, oy = 0;
        Surface* ss = find_surface_at(src, &ox, &oy);
        LOGI("fcopy NV0039 %08x pitch %d -> %08x pitch %d, %u bytes x %u lines, flip %llu, source surface %08x %ux%u fmt %u",
             src, pin, dst, pout, len, lines, (unsigned long long)rsx::g_gcm.flips, ss ? ss->addr : 0, ss ? ss->w : 0,
             ss ? ss->h : 0, ss ? ss->fmt : 0);
    }
    if (!src || !dst) return;
    renderer_sync();
    // A copy out of a render target reads what was drawn, which so far only the GPU holds.
    {
        u32 ox = 0, oy = 0;
        Surface* s = find_surface_at(src, &ox, &oy);
        if (s && !s->depth && s->dirty_gpu && surface_bpp(s->fmt, false) == 4 && s->pitch >= 4 && lines) {
            u32 last = (src + (lines - 1) * (u32)std::abs(pin) + len - 1 - s->addr) / s->pitch + 1;
            write_back_rows(s, oy, std::min(last, s->h));
        }
    }
    for (u32 y = 0; y < lines; y++) memmove(vm_ptr(dst + y * pout), vm_ptr(src + y * pin), len);
    invalidate_range(dst, (lines ? (lines - 1) * (u32)std::abs(pout) : 0) + len);
}

void invalidate_range(u32 addr, u32 size) { texture_invalidate(addr, size); }

// Copies into main memory being read back (scaled_image): each lands in guest memory when completed.
struct Readback {
    GLuint pbo;
    GLsync fence;
    u32 dst_ea, dst_pitch, dx0, dy0, w, h;
    bool logged = false;  // issued in the GT6_DRAWLOG frame (debug)
    bool glare = false;   // the glare image, for the SPUs (see bloom_copy)
};
static std::vector<Readback> g_readbacks;
static std::vector<GLuint> g_rb_free;  // buffers to reuse
bool readbacks_pending() { return !g_readbacks.empty(); }

void complete_readbacks() {
    for (Readback& rb : g_readbacks) {
        glClientWaitSync(rb.fence, GL_SYNC_FLUSH_COMMANDS_BIT, ~0ull);
        glDeleteSync(rb.fence);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, rb.pbo);
        const u32* px = (const u32*)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)rb.w * rb.h * 4, GL_MAP_READ_BIT);
        // one commit check for the whole rectangle (a query per row cost more than the copy)
        if (px && vm::is_committed(rb.dst_ea + rb.dy0 * rb.dst_pitch + rb.dx0 * 4, (rb.h - 1) * rb.dst_pitch + rb.w * 4))
            for (u32 y = 0; y < rb.h; y++) {
                u32* out = (u32*)vm_ptr(rb.dst_ea + (rb.dy0 + y) * rb.dst_pitch + rb.dx0 * 4);
                const u32* in = px + (size_t)y * rb.w;
                for (u32 x = 0; x < rb.w; x++) out[x] = __builtin_bswap32(in[x]);
                if (rb.glare && bloom_strength() != 1.0f) bloom_copy(out, rb.w, bloom_strength());
                // debug: GT6_ZERO_COPY=<dst ea hex>[:first-last row]: this destination (rows) gets zeros
                static const char* zc = getenv("GT6_ZERO_COPY");
                if (zc && rb.dst_ea == (u32)strtoul(zc, nullptr, 16)) {
                    const char* r = strchr(zc, ':');
                    u32 a = r ? (u32)atoi(r + 1) : 0, b = r && strchr(r, '-') ? (u32)atoi(strchr(r, '-') + 1) : ~0u;
                    if (y >= a && y <= b) memset(out, 0, rb.w * 4);
                }
                static const char* fa = getenv("GT6_FORCE_A");  // debug: alpha byte forced to this value
                // debug: GT6_OVERLAY_TEST=<ea>: rows 0-98 become red with alpha 255 in the left half, 0 in the right
                static const char* ot = getenv("GT6_OVERLAY_TEST");
                if (ot && rb.dst_ea == (u32)strtoul(ot, nullptr, 16) && y < 99)
                    for (u32 x = 0; x < rb.w; x++) {
                        u8* p = (u8*)&out[x];
                        p[0] = x < rb.w / 2 ? 255 : 0;
                        p[1] = 255;
                        p[2] = 0;
                        p[3] = 0;
                    }
                static const char* fa_ea = getenv("GT6_FORCE_A_EA");  // (only into this destination)
                if (fa && rb.w >= 256 && (!fa_ea || rb.dst_ea == (u32)strtoul(fa_ea, nullptr, 16)))
                    for (u32 x = 0; x < rb.w; x++) ((u8*)&out[x])[0] = (u8)strtoul(fa, nullptr, 0);
            }
        // debug: GT6_DUMP_COPY=<dst ea hex>[@n]: save the n-th such copy (colour and alpha) as BMPs;
        // GT6_DUMP_COPY=frame: every copy of the GT6_DRAWLOG frame, as PNGs into GT6_DUMP_DIR
        static const char* dcopy = getenv("GT6_DUMP_COPY");
        static const bool dump_frame = dcopy && !strcmp(dcopy, "frame");
        if (px && dump_frame && rb.logged) {
            static int k;
            char stem[64];
            snprintf(stem, sizeof(stem), "copy_%02d_%08x_%ux%u", k++, rb.dst_ea + rb.dy0 * rb.dst_pitch + rb.dx0 * 4,
                     rb.w, rb.h);
            write_png_bgra(dump_path(stem), rb.w, rb.h, (const u8*)px, true);
            LOGI("  copy saved as %s", stem);
        }
        static bool dumped_copy;
        static u32 dcopy_seen;
        if (px && dcopy && !dump_frame && !dumped_copy && rb.dst_ea == (u32)strtoul(dcopy, nullptr, 16) &&
            ++dcopy_seen > (strchr(dcopy, '@') ? (u32)atoi(strchr(dcopy, '@') + 1) : 0)) {
            dumped_copy = true;
            for (int pass = 0; pass < 2; pass++) {
                std::vector<u8> img((size_t)rb.w * rb.h * 4);
                for (size_t i = 0; i < (size_t)rb.w * rb.h; i++) {
                    const u8* s = (const u8*)&px[i];  // B G R A
                    u8* d = &img[i * 4];
                    if (pass) d[0] = d[1] = d[2] = s[3];
                    else d[0] = s[0], d[1] = s[1], d[2] = s[2];
                    d[3] = 255;
                }
                CreateDirectoryA("shots", nullptr);
                if (FILE* f = fopen(pass ? "shots\\copy_alpha.bmp" : "shots\\copy_rgb.bmp", "wb")) {
                    u32 W = rb.w, H = rb.h, size = 54 + W * H * 4, off = 54, v = 40;
                    u8 fh[14] = {'B', 'M'}, ih[40] = {};
                    memcpy(fh + 2, &size, 4);
                    memcpy(fh + 10, &off, 4);
                    memcpy(ih, &v, 4);
                    memcpy(ih + 4, &W, 4);
                    s32 nh = -(s32)H;
                    memcpy(ih + 8, &nh, 4);
                    ih[12] = 1, ih[14] = 32;
                    fwrite(fh, 1, 14, f);
                    fwrite(ih, 1, 40, f);
                    fwrite(img.data(), 1, img.size(), f);
                    fclose(f);
                }
            }
        }
        if (px) glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        g_rb_free.push_back(rb.pbo);
        invalidate_range(rb.dst_ea + rb.dy0 * rb.dst_pitch, rb.h * rb.dst_pitch);
    }
    g_readbacks.clear();
}

// NV3089 scaled image (subchannel 6): a filtered, scaled copy of a source image into the NV3062
// destination. GT6 uses it to downsample render targets, so it runs on the GPU: the source is the
// render surface at that address (or guest memory) and the destination becomes a render surface.
static void scaled_image() {
    u32 in_fmt = reg(0xC404), in_size = reg(0xC400), in_pt = reg(0xC40C);
    u32 out = reg(0xC310), out_size = reg(0xC314), clip = reg(0xC308), clip_size = reg(0xC30C);
    double sx = (s32)reg(0xC318) / 1048576.0, sy = (s32)reg(0xC31C) / 1048576.0;  // 12.20 fixed point
    u32 in_w = in_size & 0xFFFF, in_h = in_size >> 16, in_pitch = in_fmt & 0xFFFF;
    bool corner = ((in_fmt >> 16) & 0xFF) == 2, linear = (in_fmt >> 24) == 1;
    u32 src_fmt = reg(0xC300), op = reg(0xC304), dst_fmt = reg(0x6300);
    static int warned;
    if ((src_fmt != 3 && src_fmt != 4) || (dst_fmt != 0x0A && dst_fmt != 0x0B) || (op != 3 && op != 0) ||
        reg(0xC198) != 0x313371C3) {  // 32-bit copy into a linear (NV3062) surface only
        if (warned++ < 8 || draw_logging())
            LOGW("RSX: NV3089 copy not supported (src fmt %u, dst fmt %u, op %u, surface %08x)", src_fmt, dst_fmt, op,
                 reg(0xC198));
        return;
    }
    // destination rectangle: the output window clipped
    s32 dx0 = std::max(out & 0xFFFF, clip & 0xFFFF), dy0 = std::max(out >> 16, clip >> 16);
    s32 dx1 = std::min((out & 0xFFFF) + (out_size & 0xFFFF), (clip & 0xFFFF) + (clip_size & 0xFFFF));
    s32 dy1 = std::min((out >> 16) + (out_size >> 16), (clip >> 16) + (clip_size >> 16));
    if (dx0 >= dx1 || dy0 >= dy1 || !in_w || !in_h) return;
    // source rectangle: output pixel i samples u0 + i * sx (CORNER origin: that is a pixel's centre)
    double u0 = (in_pt & 0xFFFF) / 16.0, v0 = (in_pt >> 16) / 16.0;
    double half_x = corner ? 0.5 * sx : 0, half_y = corner ? 0.5 * sy : 0;
    double fx0 = u0 + (dx0 - (s32)(out & 0xFFFF)) * sx - half_x, fy0 = v0 + (dy0 - (s32)(out >> 16)) * sy - half_y;
    double fx1 = fx0 + (dx1 - dx0) * sx, fy1 = fy0 + (dy1 - dy0) * sy;
    auto rnd = [](double v) { return (s32)std::floor(v + 0.5); };  // half up: a 1:1 copy from 0 starts at 0
    s32 sx0 = rnd(fx0), sy0 = rnd(fy0), sx1 = rnd(fx1), sy1 = rnd(fy1);

    static GLuint read_fbo, draw_fbo, tmp_tex;
    if (!read_fbo) {
        glGenFramebuffers(1, &read_fbo);
        glGenFramebuffers(1, &draw_fbo);
    }
    u32 src_ea = surface_ea(reg(0xC184), reg(0xC408));
    GLuint src_tex = 0;
    u32 ox = 0, oy = 0;
    Surface* s = find_surface_at(src_ea, &ox, &oy);
    if (draw_logging() && s)
        LOGI("  NV3089 source %08x: surface %08x pitch %u (%ux%u), copy pitch %u, offset %u,%u", src_ea, s->addr,
             s->pitch, s->w, s->h, in_pitch, ox, oy);
    if (s && surface_bpp(s->fmt, false) == 4) {
        ms_before_read(s);
        sync_surface_from_memory(s, true);  // the SPUs may have just written what is copied
        src_tex = s->tex;
        sx0 += ox;
        sx1 += ox;
        sy0 += oy;
        sy1 += oy;
    } else {  // from guest memory: upload the rows the copy reads
        s = nullptr;
        sx0 = std::max(sx0, 0);
        sy0 = std::max(sy0, 0);
        sx1 = std::min(sx1, (s32)in_w);
        sy1 = std::min(sy1, (s32)in_h);
        if (sx0 >= sx1 || sy0 >= sy1 || !vm::is_committed(src_ea + sy0 * in_pitch, (sy1 - sy0) * in_pitch)) return;
        complete_readbacks();  // the source may be an earlier copy's destination
        std::vector<u32> px((size_t)in_w * (sy1 - sy0));
        for (s32 y = sy0; y < sy1; y++) memcpy(&px[(size_t)(y - sy0) * in_w], vm_ptr(src_ea + y * in_pitch), in_w * 4);
        if (tmp_tex) glDeleteTextures(1, &tmp_tex);
        glGenTextures(1, &tmp_tex);
        glBindTexture(GL_TEXTURE_2D, tmp_tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, in_w, sy1 - sy0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, in_w, sy1 - sy0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, px.data());
        src_tex = tmp_tex;
        sy1 -= sy0;  // the uploaded rows start at row 0
        sy0 = 0;
    }
    const float ss = s ? s->scale : 1.0f;  // source pixels per guest pixel
    u32 dst_ea = surface_ea(reg(0x6188), reg(0x630C)), dst_pitch = reg(0x6304) >> 16;
    if (!dst_ea) return;
    Surface* d = find_surface(dst_ea);
    if (!d && dst_ea < rsx::LOCAL_BASE && dst_pitch) {
        // Into main memory, for the CPU or SPUs (GT6's SPUs post-process the 3D frame there): the copy
        // is made on the GPU and read back into guest memory.
        static GLuint scratch;
        static u32 scratch_w, scratch_h;
        u32 w = dx1 - dx0, h = dy1 - dy0;
        if (s && sy0 == 0 && res_is_frame(s)) {
            note_frame_copy(s, sx0, w, h);
            aa_note_frame_readback(rsx::g_gcm.flips);
        }
        if (s && s->scale != 1.0f && sx0 == 0 && sy0 == 0) {
            if (res_is_frame(s)) res_snapshot(s);
            else if (s->addr == RES_ATLAS && s->fmt == 8 && w == 480 && h == 270 && g_settings.res_scale != 1.0f) res_glare_snapshot(s, w, h);
        }
        if (!scratch || scratch_w < w || scratch_h < h) {
            if (scratch) glDeleteTextures(1, &scratch);
            scratch_w = std::max(scratch_w, w);
            scratch_h = std::max(scratch_h, h);
            glGenTextures(1, &scratch);
            glBindTexture(GL_TEXTURE_2D, scratch);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, scratch_w, scratch_h);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src_tex, 0);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, scratch, 0);
        GLenum b0 = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &b0);
        glDisable(GL_SCISSOR_TEST);
        // (scaled down, the SPUs always get a filtered picture)
        glBlitFramebuffer(res_px(ss, sx0), res_px(ss, sy0), res_px(ss, sx1), res_px(ss, sy1), 0, 0, w, h, GL_COLOR_BUFFER_BIT,
                          linear || ss != 1.0f ? GL_LINEAR : GL_NEAREST);
        // guest memory wants [A R G B]: read back as BGRA bytes (the driver's fast path) and reverse
        // each texel's bytes on the way into memory. The read goes into a buffer and lands in memory at
        // the next point the CPU/SPUs could look (complete_readbacks), so the FIFO goes on meanwhile.
        Readback rb{0, nullptr, dst_ea, dst_pitch, (u32)dx0, (u32)dy0, w, h, draw_logging_or_next()};
        rb.glare = s && s->addr == RES_ATLAS && s->fmt == 8 && w == 480 && h == 270 && sx0 == 0 && sy0 == 0;
        if (!g_rb_free.empty()) {
            rb.pbo = g_rb_free.back();
            g_rb_free.pop_back();
        } else {
            glGenBuffers(1, &rb.pbo);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, rb.pbo);
        glBufferData(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)w * h * 4, nullptr, GL_STREAM_READ);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, draw_fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, nullptr);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        rb.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        g_readbacks.push_back(rb);
        rsx::g_gcm.readback_us = host_time_us();
        if (g_probing && s && s->w == 1280 && s->h == 720 && sx0 == 0 && sy0 == 0) probe_snapshot();  // (debug)
        static const bool sync_now = getenv("GT6_SYNC_READBACK") != nullptr;  // debug: the old blocking way
        if (sync_now || draw_logging()) complete_readbacks();
        if (draw_logging()) {  // what the CPU/SPUs get: per-channel ranges (A is byte 0 in memory)
            std::vector<u32> px((size_t)w * h);
            for (u32 y = 0; y < h; y++) memcpy(&px[(size_t)y * w], vm_ptr(dst_ea + (dy0 + y) * dst_pitch + dx0 * 4), w * 4);
            u32 mn[4] = {255, 255, 255, 255}, mx[4] = {0, 0, 0, 0};
            u64 sum[4] = {0, 0, 0, 0};
            for (u32 v : px)
                for (int k = 0; k < 4; k++) {
                    u32 b = (v >> (8 * k)) & 0xFF;  // k = 0: A, 1: R, 2: G, 3: B (memory order)
                    mn[k] = std::min(mn[k], b);
                    mx[k] = std::max(mx[k], b);
                    sum[k] += b;
                }
            LOGI("  copy stats A %u-%u (mean %.1f) R %u-%u (%.1f) G %u-%u (%.1f) B %u-%u (%.1f)", mn[0], mx[0],
                 (double)sum[0] / px.size(), mn[1], mx[1], (double)sum[1] / px.size(), mn[2], mx[2],
                 (double)sum[2] / px.size(), mn[3], mx[3], (double)sum[3] / px.size());
        }
        static int logged_mem;
        static const bool copy_log = getenv("GT6_COPY_LOG") != nullptr;
        if (logged_mem++ < 8 || draw_logging() || (copy_log && w != 1280))
            LOGI("RSX: NV3089 %08x (%d,%d)-(%d,%d)%s -> memory %08x (%d,%d)-(%d,%d) (src fmt %u, dst fmt %u, op %u)", src_ea,
                 sx0, sy0, sx1, sy1, src_tex == tmp_tex ? " from memory" : "", dst_ea, dx0, dy0, dx1, dy1, src_fmt, dst_fmt, op);
        return;
    }
    u32 fmt = d && !d->depth && surface_bpp(d->fmt, false) == 4 ? d->fmt : 8;  // A8R8G8B8 unless it is a target
    d = get_surface(dst_ea, fmt, false, dx1, dy1, dst_pitch);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, read_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src_tex, 0);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw_fbo);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, d->tex, 0);
    GLenum buf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &buf);
    glDisable(GL_SCISSOR_TEST);
    // both textures keep guest row 0 in GL row 0, so the copy needs no vertical flip
    glBlitFramebuffer(res_px(ss, sx0), res_px(ss, sy0), res_px(ss, sx1), res_px(ss, sy1), res_px(d->scale, dx0),
                      res_px(d->scale, dy0), res_px(d->scale, dx1), res_px(d->scale, dy1), GL_COLOR_BUFFER_BIT,
                      linear || ss != d->scale ? GL_LINEAR : GL_NEAREST);
    if ((u32)(dx1 - dx0) * (u32)(dy1 - dy0) <= 4096 && dst_pitch && d->scale == 1.0f) {
        // small results (GT6's luminance reductions) are also put in memory, where the CPU/SPUs read them
        u32 w = dx1 - dx0, h = dy1 - dy0;
        std::vector<u32> px((size_t)w * h);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, draw_fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(dx0, dy0, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, px.data());
        if (vm::is_committed(dst_ea + dy0 * dst_pitch + dx0 * 4, (h - 1) * dst_pitch + w * 4))
            for (u32 y = 0; y < h; y++)
                memcpy(vm_ptr(dst_ea + (dy0 + y) * dst_pitch + dx0 * 4), &px[(size_t)y * w], w * 4);
        vm::forget_writes(dst_ea + dy0 * dst_pitch, h * dst_pitch);
        if (d->row_hash.size() == d->h && d->addr == dst_ea) note_memory_rows(d, dy0, std::min((u32)dy1, d->h));
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    d->dirty_gpu = true;
    d->gen++;
    static int logged;
    if (logged++ < 8 || draw_logging())
        LOGI("RSX: NV3089 %08x (%d,%d)-(%d,%d)%s -> %08x (%d,%d)-(%d,%d)", src_ea, sx0, sy0, sx1, sy1,
             src_tex == tmp_tex ? " from memory" : "", dst_ea, dx0, dy0, dx1, dy1);
}

}  // namespace glr

void renderer_scaled_image() {
    glr::ensure_ready();
    glr::scaled_image();
}

void gl_renderer_precompile() {  // --precompile (rsx/shader_precompile.cpp)
    glr::ensure_ready();
    glr::precompile_programs();
}

// Debug (GT6_RENDERER=both): part of a surface: colour as B, G, R, A bytes, or depth as floats.
bool gl_debug_read_rect(u32 addr, u32 x, u32 y, u32 w, u32 h, u8* bgra, float* depth) {
    glr::Surface* s = glr::find_surface(addr);
    if (!s) return false;
    GLint dfb = 0, rfb = 0;
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    const GLenum at = s->depth ? (s->fmt == 1 ? GL_DEPTH_ATTACHMENT : GL_DEPTH_STENCIL_ATTACHMENT) : GL_COLOR_ATTACHMENT0;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, glr::g_present_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, at, GL_TEXTURE_2D, s->tex, 0);
    glReadBuffer(s->depth ? GL_NONE : GL_COLOR_ATTACHMENT0);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    if (s->depth) glReadPixels(x, y, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    else glReadPixels(x, y, w, h, GL_BGRA, GL_UNSIGNED_BYTE, bgra);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, at, GL_TEXTURE_2D, 0, 0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dfb);
    return true;
}

// Debug (GT6_RENDERER=both): a 32-bit colour surface's pixels as B, G, R, A bytes.
bool gl_debug_read_surface(u32 addr, u32 w, u32 h, u8* bgra) {
    glr::Surface* s = glr::find_surface(addr);
    if (!s || s->depth || glr::surface_bpp(s->fmt, false) != 4 || s->w < w || s->h < h) return false;
    return gl_debug_read_rect(addr, 0, 0, w, h, bgra, nullptr);
}

void renderer_debug_stats() {
    if (glr::g_ready) glr::draw_debug_stats();
}

using namespace glr;

void renderer_init() {}

bool renderer_method(u32 reg_, u32 arg) {
    ensure_ready();
    switch (reg_) {
    case 0x1D94:
        do_clear(arg);
        return true;
    case 0x2000 + 0x328:  // NV0039 BUFFER_NOTIFY: run the copy
        nv0039_transfer();
        return true;
    default:
        return draw_method(reg_, arg);
    }
}

// Nothing the GPU renders reaches guest memory except through the copies that read it back on the
// spot, so a sync point only needs the queued work submitted, not finished.
void renderer_sync() {
    if (!g_ready) return;
    glr::complete_readbacks();
    glFlush();
}

// ---- occlusion counting (GT6 sizes its sun glare by how many sun pixels pass) -------------------
// While counting is on, draws run inside GL sample queries; a report waits for the queries before
// it (GT6_ZPASS_ASYNC: written once they finish, at the latest where the CPU or SPUs may look).
static GLuint g_zq_active;           // query running now (0: none)
static std::deque<GLuint> g_zq_done; // ended, not yet summed, in order
static std::deque<float> g_zq_done_scale;  // the internal-resolution scale each of them ran at
static float g_zq_scale = 1.0f;
static std::vector<GLuint> g_zq_free;
static u64 g_zq_count;               // summed so far since the last reset
static u64 g_zq_ended, g_zq_summed;  // queries ended / summed so far
static bool g_zq_on;
struct ZReport {
    u32 ea;
    u64 ts, upto;  // timestamp; the count includes the queries ended before upto
    u64 issued_us; // host time it was asked for
    bool fixed = false;  // another report type, with a value of its own (reports land in the order asked)
    u32 value = 0;
};
static std::deque<ZReport> g_zq_reports;
static bool g_zq_drawn;  // a draw ran since the active query began

static void zq_begin() {
    g_zq_drawn = false;
    g_zq_scale = glr::g_state.scale * glr::g_zq_ms;
    if (g_zq_free.empty()) {
        GLuint q;
        glGenQueries(1, &q);
        g_zq_free.push_back(q);
    }
    g_zq_active = g_zq_free.back();
    g_zq_free.pop_back();
    glBeginQuery(GL_SAMPLES_PASSED, g_zq_active);
}
static void zq_end() {
    if (!g_zq_active) return;
    glEndQuery(GL_SAMPLES_PASSED);
    g_zq_done.push_back(g_zq_active);
    g_zq_done_scale.push_back(g_zq_scale);
    g_zq_ended++;
    g_zq_active = 0;
}
// Sum the results of the queries ended before upto; without wait, only while they are available.
static bool zq_sum_to(u64 upto, bool wait) {
    while (g_zq_summed < upto) {
        GLuint q = g_zq_done.front();
        if (!wait) {
            GLuint ready = 0;
            glGetQueryObjectuiv(q, GL_QUERY_RESULT_AVAILABLE, &ready);
            if (!ready) return false;
        }
        GLuint v = 0;
        glGetQueryObjectuiv(q, GL_QUERY_RESULT, &v);
        // (the game compares these with pixel counts at its own resolution: GT6's sun glare)
        const float zs = g_zq_done_scale.front();
        g_zq_done_scale.pop_front();
        g_zq_count += zs == 1.0f ? v : (u64)(v / (zs * zs) + 0.5f);
        g_zq_free.push_back(q);
        g_zq_done.pop_front();
        g_zq_summed++;
    }
    return true;
}
// Debug: GT6_ZPASS_BOOST=<n> adds n more to the count with every report written, so each difference
// between two reports is at least n (everything the game tests reads as visible)
// (GT6_ZPASS_BOOST_FROM=<seconds>: only from that run time on, for before/after comparisons)
static u32 zq_value() {
    static const u64 boost = getenv("GT6_ZPASS_BOOST") ? strtoull(getenv("GT6_ZPASS_BOOST"), nullptr, 10) : 0;
    static const u64 from_us = getenv("GT6_ZPASS_BOOST_FROM") ? (u64)(atof(getenv("GT6_ZPASS_BOOST_FROM")) * 1e6) : 0;
    static const u64 t0 = host_time_us();
    static u64 boosted;
    if (host_time_us() - t0 >= from_us) boosted += boost;
    return (u32)std::min<u64>(g_zq_count + boosted, 0xFFFFFFFFu);
}
static const bool g_zq_log = getenv("GT6_ZPASS_LOG") != nullptr;  // debug: counting in the GT6_DRAWLOG frame
static void zq_write_reports(bool wait) {
    while (!g_zq_reports.empty()) {
        const ZReport& r = g_zq_reports.front();
        if (!zq_sum_to(r.upto, wait)) return;
        u32 v = r.fixed ? r.value : zq_value();
        rsx::land_report(r.ea, r.ts, v);
        if (g_zq_log && draw_logging_or_next()) LOGI("zpass: report %08x = %u", r.ea, v);
        g_zq_reports.pop_front();
    }
}

void renderer_zpass_enable(bool on) {
    if (g_zq_log && draw_logging_or_next()) LOGI("zpass: counting %s", on ? "on" : "off");
    if (!g_ready || on == g_zq_on) return;
    g_zq_on = on;
    if (on) zq_begin();
    else zq_end();
}

// Debug (GT6_ZPASS_LOG): the samples one draw passed. Called before the draw (starts a query of its
// own) and after it (returns its count; -1 while counting is off). The totals are unchanged.
int zq_debug_split(bool after) {
    if (!g_zq_on || !g_zq_active) return -1;
    GLuint q = g_zq_active;
    zq_end();
    zq_begin();
    if (!after) return -1;
    GLuint v = 0;
    glGetQueryObjectuiv(q, GL_QUERY_RESULT, &v);
    return (int)v;
}

void zq_pause(bool pause) {
    if (!g_zq_on) return;
    if (pause) zq_end();
    else zq_begin();
}

void renderer_zpass_clear() {
    if (g_zq_log && draw_logging_or_next()) LOGI("zpass: counter cleared");
    if (!g_ready) return;
    bool on = g_zq_on;
    zq_end();
    zq_write_reports(true);  // reports before the reset keep the old count
    g_zq_free.insert(g_zq_free.end(), g_zq_done.begin(), g_zq_done.end());  // results not needed
    g_zq_done.clear();
    g_zq_done_scale.clear();
    g_zq_summed = g_zq_ended;
    g_zq_count = 0;
    if (on) zq_begin();
}

void renderer_zpass_report(u32 ea, u64 timestamp) {
    if (!g_ready) {
        rsx::land_report(ea, timestamp, 0);
        return;
    }
    // Reports land once the GPU has the counts (renderer_poll_reports), and at the latest where the
    // CPU or SPUs may look (labels, semaphores, flips, an idle or parked FIFO), as
    // the RSX writes them when its back end gets there. (The race start used to hang with this: GT6
    // parks the FIFO on a jump to itself while its render thread waits for a report, and a parked
    // FIFO did not complete them.) GT6_ZPASS_SYNC=1 waits for every report on the spot instead.
    static const bool async = getenv("GT6_ZPASS_SYNC") == nullptr;
    // GT6 asks for reports in pairs: with nothing drawn since everything was summed, the count is
    // known without waiting for the GPU
    if (!g_zq_drawn && g_zq_done.empty() && g_zq_reports.empty()) {
        u32 v = zq_value();
        rsx::land_report(ea, timestamp, v);
        if (g_zq_log && draw_logging_or_next()) LOGI("zpass: report %08x = %u (nothing drawn since)", ea, v);
        return;
    }
    bool on = g_zq_on;
    zq_end();
    g_zq_reports.push_back({ea, timestamp, g_zq_ended, host_time_us()});
    if (on) zq_begin();
    zq_write_reports(!async);
}

void renderer_fixed_report(u32 ea, u64 timestamp, u32 value) {
    if (g_zq_reports.empty()) rsx::land_report(ea, timestamp, value);
    else g_zq_reports.push_back({ea, timestamp, g_zq_ended, host_time_us(), true, value});
}

void renderer_complete_reports() {
    if (g_ready) zq_write_reports(true);
}

void renderer_poll_reports() {
    if (g_zq_reports.empty() || !g_ready) return;
    // this runs for every method, and the check is a driver call; a report landing a few hundred
    // methods later changes nothing (labels, semaphores, flips and a parked FIFO complete them)
    static u32 n;
    if (++n & 0xFF) return;
    zq_write_reports(false);
}

void renderer_complete_readbacks() {
    if (g_ready && glr::readbacks_pending()) glr::complete_readbacks();
}

void renderer_invalidate(u32 addr, u32 size) { invalidate_range(addr, size); }

// Save the image bound as the read framebuffer as a top-down 32-bit BMP.
static void save_bmp(const char* name, u32 w, u32 h) {
    std::vector<u8> px((size_t)w * h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, px.data());
    CreateDirectoryA("shots", nullptr);
    FILE* f = fopen(name, "wb");
    if (!f) return;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + (DWORD)px.size();
    ih.biSize = sizeof(ih);
    ih.biWidth = (LONG)w;
    ih.biHeight = -(LONG)h;  // rows are stored top first
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
    LOGI("RSX: saved %s", name);
}

// The presented frame, plus every color render surface when asked (to see where drawing lands).
static void save_screenshot(u32 w, u32 h, bool surfaces) {
    static int n;
    char name[96];
    snprintf(name, sizeof(name), "shots\\frame_%03d.bmp", n);
    save_bmp(name, w, h);
    if (g_probe_snap) {  // debug (GT6_FP_PROBE): the probe image of the 3D frame last read back
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_probe_snap, 0);
        snprintf(name, sizeof(name), "shots\\frame_%03d_probe.bmp", n);
        save_bmp(name, 1280, 720);
    }
    for (auto& kv : g_surfaces) {
        if (!surfaces) break;
        const Surface& s = kv.second;
        if (s.depth) continue;
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.tex, 0);
        snprintf(name, sizeof(name), "shots\\frame_%03d_surf_%08x_%ux%u_f%u.bmp", n, s.addr, s.w, s.h, s.fmt);
        save_bmp(name, res_px(s.scale, s.w), res_px(s.scale, s.h));
    }
    n++;
}

// Launcher frame rate counter: digits from a 3x5 font, each lit pixel a scissored clear (no shader needed).
static void draw_fps_counter(int win_h) {
    static const u16 font[11] = {0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF,
                                 0x0002};  // 0-9, '.' (bit 14 = top-left)
    static u64 last_t, frames;
    static float fps;
    u64 now = host_time_us();
    frames++;
    if (now - last_t >= 500000) {
        fps = last_t ? frames * 1e6f / (now - last_t) : 0;
        last_t = now;
        frames = 0;
    }
    char text[16];
    snprintf(text, sizeof(text), "%.1f", fps);
    int px = std::max(2, win_h / 200), n = (int)strlen(text);
    int x0 = px * 3, top = win_h - px * 3;  // GL y is bottom-up
    glEnable(GL_SCISSOR_TEST);
    glScissor(x0 - px, top - px * 6, (n * 4 + 1) * px, px * 7);
    glClearColor(0, 0, 0, 0.6f);
    glClear(GL_COLOR_BUFFER_BIT);
    glClearColor(0.3f, 1.0f, 0.4f, 1);
    for (int i = 0; i < n; i++) {
        u16 g = text[i] == '.' ? font[10] : font[text[i] - '0'];
        for (int r = 0; r < 5; r++)
            for (int c = 0; c < 3; c++)
                if (g & (1 << (14 - r * 3 - c))) {
                    glScissor(x0 + (i * 4 + c) * px, top - (r + 1) * px, px, px);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
    }
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
}

// The in-race overlay (core/hud.cpp): its picture blended over the frame. Only what changed is uploaded.
static void draw_hud(int win_w, int win_h, int pic_x, int pic_y, int pic_w, int pic_h) {
    const HudImage* img = hud_frame_async(win_w, win_h, pic_x, pic_y, pic_w, pic_h);
    if (!img) return;
    static GLuint tex, prog, vao;
    static int tw, th;
    static u64 uploaded = ~0ull;
    if (!prog) {
        const char* vs = "#version 330\nvoid main() { gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0); }\n";
        const char* fs =
            "#version 330\nuniform sampler2D hud;\nout vec4 o;\n"
            "void main() { ivec2 s = textureSize(hud, 0); o = texelFetch(hud, ivec2(int(gl_FragCoord.x), s.y - 1 - int(gl_FragCoord.y)), 0); }\n";
        prog = glCreateProgram();
        for (int i = 0; i < 2; i++) {
            GLuint sh = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
            const char* src = i ? fs : vs;
            glShaderSource(sh, 1, &src, nullptr);
            glCompileShader(sh);
            glAttachShader(prog, sh);
            glDeleteShader(sh);
        }
        glLinkProgram(prog);
        glGenVertexArrays(1, &vao);
    }
    // the game's state goes back as it was: the renderer keeps track of what it bound
    GLint prev_prog = 0, prev_vao = 0, prev_unit = 0, prev_tex = 0, prev_unpack = 0, view[4], src_rgb, dst_rgb, src_a, dst_a;
    GLboolean mask[4];
    const GLboolean was_blend = glIsEnabled(GL_BLEND), was_scissor = glIsEnabled(GL_SCISSOR_TEST), was_depth = glIsEnabled(GL_DEPTH_TEST),
                    was_stencil = glIsEnabled(GL_STENCIL_TEST);
    glGetIntegerv(0x8B8D /*CURRENT_PROGRAM*/, &prev_prog);
    glGetIntegerv(0x85B5 /*VERTEX_ARRAY_BINDING*/, &prev_vao);
    glGetIntegerv(0x84E0 /*ACTIVE_TEXTURE*/, &prev_unit);
    glGetIntegerv(0x88EF /*PIXEL_UNPACK_BUFFER_BINDING*/, &prev_unpack);
    glGetIntegerv(0x0BA2 /*VIEWPORT*/, view);
    glGetBooleanv(0x0C23 /*COLOR_WRITEMASK*/, mask);
    glGetIntegerv(0x80C8 /*BLEND_SRC_RGB*/, &src_rgb);
    glGetIntegerv(0x80C9 /*BLEND_DST_RGB*/, &dst_rgb);
    glGetIntegerv(0x80CB /*BLEND_SRC_ALPHA*/, &src_a);
    glGetIntegerv(0x80CA /*BLEND_DST_ALPHA*/, &dst_a);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(0x8069 /*TEXTURE_BINDING_2D*/, &prev_tex);
    glBindBuffer(0x88EC /*PIXEL_UNPACK_BUFFER*/, 0);
    if (!tex || tw != img->w || th != img->h) {
        if (tex) glDeleteTextures(1, &tex);
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, img->w, img->h);
        tw = img->w;
        th = img->h;
        uploaded = ~0ull;
        std::vector<u32> zero((size_t)tw * th, 0);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, GL_BGRA, GL_UNSIGNED_BYTE, zero.data());
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    if (uploaded != img->version) {
        uploaded = img->version;
        glPixelStorei(GL_UNPACK_ROW_LENGTH, img->w);
        for (int i = 0; i < img->n; i++) {
            const HudImage::R& r = img->r[i];
            glTexSubImage2D(GL_TEXTURE_2D, 0, r.x, r.y, r.w, r.h, GL_BGRA, GL_UNSIGNED_BYTE, img->px + (size_t)r.y * img->w + r.x);
        }
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
    glViewport(0, 0, win_w, win_h);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(prog);
    glUniform1i(glGetUniformLocation(prog, "hud"), 0);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glBindVertexArray(prev_vao);
    glUseProgram(prev_prog);
    glBindTexture(GL_TEXTURE_2D, prev_tex);
    glActiveTexture(prev_unit);
    glBindBuffer(0x88EC /*PIXEL_UNPACK_BUFFER*/, prev_unpack);
    glBlendFuncSeparate(src_rgb, dst_rgb, src_a, dst_a);
    if (!was_blend) glDisable(GL_BLEND);
    if (was_scissor) glEnable(GL_SCISSOR_TEST);
    if (was_depth) glEnable(GL_DEPTH_TEST);
    if (was_stencil) glEnable(GL_STENCIL_TEST);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glViewport(view[0], view[1], view[2], view[3]);
}

// Launcher frame rate cap: wait out the rest of the frame (on the FIFO thread, so only on request).
static void wait_fps_cap() {
    if (g_settings.fps_cap <= 0) return;
    static u64 next;
    u64 period = 1000000 / g_settings.fps_cap, now = host_time_us();
    if (next > now && next - now <= period) {
        if (next - now > 2000) Sleep((DWORD)((next - now - 1000) / 1000));
        while (host_time_us() < next) YieldProcessor();
        next += period;
    } else {
        next = now + period;  // first frame, or fell behind: start again from now
    }
}

void renderer_flip(u32 id) {
    ensure_ready();
    const rsx::DisplayBuffer& b = rsx::g_gcm.display[id & 7];
    if (!b.width || !b.height) return;
    u32 ea = rsx::LOCAL_BASE + b.offset;
    RECT rc;
    GetClientRect(rsx_window(), &rc);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, rc.right, rc.bottom);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    Surface* s = find_surface(ea);
    GLuint tex = 0;
    u32 w = b.width, h = b.height;
    aa_ab_tick();
    if (s && !s->depth) {
        aa_apply_pending(s);  // (a picture with nothing drawn over it)
        tex = s->tex;
    } else {
        // CPU-written frame buffer: upload A8R8G8B8 rows as-is (BGRA bytes reversed)
        glBindTexture(GL_TEXTURE_2D, g_cpu_tex);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, b.pitch / 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, vm_ptr(ea));
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
        tex = g_cpu_tex;
    }
    const float tex_scale = s && !s->depth ? s->scale : 1.0f;
    const u32 tex_w = res_px(tex_scale, w), tex_h = res_px(tex_scale, h);  // the frame in the texture's pixels
    g_wide_hud = 1.0f;
    g_hud_phase = false;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_present_fbo);
    glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    // keep aspect ratio (launcher: or stretch, or whole-number scaling; smooth or sharp filter)
    const float shape = camera_view_present_aspect(), shown_w = shape > 16.0f / 9.0f ? (float)h * shape : (float)w;  // (a wide screen, see core/camera_view.cpp)
    float sx = (float)rc.right / shown_w, sy = (float)rc.bottom / h, sc = sx < sy ? sx : sy;
    if (g_settings.aspect == 2 && sc >= 1) sc = floorf(sc);
    int dw = (int)(shown_w * sc), dh = (int)(h * sc), dx = (rc.right - dw) / 2, dy = (rc.bottom - dh) / 2;
    if (g_settings.aspect == 1) dw = rc.right, dh = rc.bottom, dx = dy = 0;
    glBlitFramebuffer(0, 0, tex_w, tex_h, dx, dy + dh, dx + dw, dy, GL_COLOR_BUFFER_BIT,
                      g_settings.filter == 1 ? GL_NEAREST : GL_LINEAR);
    {  // debug: GT6_RES_AB=<seconds>: the mirror, glare and shadow scales switch between native and the chosen ones,
        // for comparing shots of one scene (the log says which is on)
        static const char* ab = getenv("GT6_RES_AB");
        static u64 ab_next;
        static bool ab_on = true;
        static const float ab_m = g_settings.mirror_scale, ab_g = g_settings.glare_scale, ab_s = g_settings.shadow_scale;
        if (ab && host_time_us() >= ab_next) {
            ab_next = host_time_us() + (u64)(atof(ab) * 1e6);
            ab_on = !ab_on;
            g_settings.mirror_scale = ab_on ? ab_m : 1.0f;
            g_settings.glare_scale = ab_on ? ab_g : 1.0f;
            g_settings.shadow_scale = ab_on ? ab_s : 1.0f;
            LOGI("res A/B: options %s", ab_on ? "on" : "native");
        }
    }
    // GT6_SHOTS=<seconds between shots>[,surf[@<seconds>]]: screenshots into run\shots ("1" = every
    // 4 s), with every color render surface too (only after the given run time with @)
    static const char* shots = getenv("GT6_SHOTS");
    static u64 shot_us = shots && atof(shots) > 1 ? (u64)(atof(shots) * 1e6) : 4000000;
    static const char* surf = shots ? strstr(shots, "surf") : nullptr;
    static u64 surf_after = surf && surf[4] == '@' ? (u64)(atof(surf + 5) * 1e6) : 0;
    static u64 start = host_time_us();
    static u64 last_shot;
    if (shots && host_time_us() - last_shot > shot_us) {
        last_shot = host_time_us();
        save_screenshot(tex_w, tex_h, surf && host_time_us() - start >= surf_after);
    }
    {  // debug: GT6_DRAWLOG_WHEN=<seconds>:<x>,<y>,<max>:<x2>,<y2>,<min>: GT6_DRAWLOG logs the next frame once,
       // after that run time, the shown frame's pixel x,y has green at most max and pixel x2,y2 at least min
        static const char* when = getenv("GT6_DRAWLOG_WHEN");
        static double w_s;
        static int wx, wy, wmax, wx2, wy2, wmin;
        static bool w_done, w_parsed;
        if (when && !w_parsed) {
            w_parsed = true;
            sscanf(when, "%lf:%d,%d,%d:%d,%d,%d", &w_s, &wx, &wy, &wmax, &wx2, &wy2, &wmin);
        }
        if (when && !w_done && host_time_us() - start >= (u64)(w_s * 1e6)) {
            u8 a[4], b[4];
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glReadPixels(wx, wy, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, a);
            glReadPixels(wx2, wy2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, b);
            if (a[1] <= wmax && b[1] >= wmin) {
                w_done = true;
                g_drawlog_request = true;
                LOGI("drawlog trigger: pixel %d,%d = %u %u %u, %d,%d = %u %u %u", wx, wy, a[0], a[1], a[2], wx2, wy2, b[0], b[1], b[2]);
            }
        }
    }
    {  // debug: GT6_BURST=<start seconds>:<seconds>:<file>: every frame for that long, half size, appended raw
        // as BGRA top row first (for finding what flickers)
        static const char* burst = getenv("GT6_BURST");
        static u64 burst_from, burst_to;
        static FILE* burst_f;
        static GLuint burst_fbo, burst_tex;
        if (burst && !burst_from) {
            double a = 0, b = 0;
            char path[260] = "";
            sscanf(burst, "%lf:%lf:%259[^\n]", &a, &b, path);
            burst_from = start + (u64)(a * 1e6);
            burst_to = burst_from + (u64)(b * 1e6);
            burst_f = fopen(path, "wb");
            glGenFramebuffers(1, &burst_fbo);
            glGenTextures(1, &burst_tex);
            glBindTexture(GL_TEXTURE_2D, burst_tex);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 640, 360);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, burst_fbo);
            glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, burst_tex, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        }
        const u64 now = host_time_us();
        if (burst_f && now >= burst_from && now < burst_to) {
            static std::vector<u8> px(640 * 360 * 4);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, burst_fbo);
            glBlitFramebuffer(0, 0, tex_w, tex_h, 0, 0, 640, 360, GL_COLOR_BUFFER_BIT, GL_LINEAR);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, burst_fbo);
            glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
            glReadPixels(0, 0, 640, 360, GL_BGRA, GL_UNSIGNED_BYTE, px.data());
            fwrite(px.data(), 1, px.size(), burst_f);
            fflush(burst_f);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        }
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    if (g_settings.fps_overlay) draw_fps_counter(rc.bottom);
    draw_hud(rc.right, rc.bottom, dx, rc.bottom - dy - dh, dw, dh);  // (GL rows count from the bottom)
    wait_fps_cap();
    SwapBuffers(g_dc);
    rsx_count_present();
    texture_new_frame();
    static u64 last_log;
    if (host_time_us() - last_log > 5000000) {
        last_log = host_time_us();
        LOGI("RSX: flip %u (%ux%u from %s), %llu draws, %llu clears so far", id, w, h, s ? "GPU surface" : "memory",
             (unsigned long long)g_draws, (unsigned long long)g_clears);
    }
}

namespace glr {
void count_draw() {
    g_draws++;
    g_zq_drawn = true;
}
}  // namespace glr
