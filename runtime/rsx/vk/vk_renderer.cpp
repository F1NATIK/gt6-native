// Vulkan back end for the RSX: render surfaces live in images keyed by their RSX address; draws are translated from
// NV4097 state (vk_draw.cpp). Image rows are kept in RSX memory order (row 0 = top), as with OpenGL. Follows
// gl_renderer.cpp function by function.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <vector>

#include "core/camera_view.h"
#include "core/hud.h"
#include "core/memory.h"
#include "core/phone.h"
#include "core/settings.h"
#include "core/triple.h"
#include "rsx/aa.h"
#include "rsx/res_passes.h"
#include "rsx/rsx.h"
#include "rsx/vk/vk_backend.h"
#include "rsx/vk/vk_renderer.h"

HWND rsx_window();
void rsx_count_present();

namespace rsx {
extern u32 g_regs[0x10000 / 4];
}

namespace vkr {

using rsx::g_regs;
static u64 g_draws, g_clears;
State g_state;

u32 reg(u32 method) { return g_regs[method >> 2]; }
f32 regf(u32 method) {
    f32 f;
    u32 v = g_regs[method >> 2];
    memcpy(&f, &v, 4);
    return f;
}

// ---- surfaces ----------------------------------------------------------------------------------------
static std::map<u32, Surface> g_surfaces;

// This hardware has no D24: the RSX's D24S8 is D32F + S8 here.
VkFormat surface_format(u32 fmt, bool depth) {
    if (depth) return fmt == 1 ? VK_FORMAT_D16_UNORM : VK_FORMAT_D32_SFLOAT_S8_UINT;
    switch (fmt) {
    case 0xB: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0xC: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0xD: return VK_FORMAT_R32_SFLOAT;
    case 0x3: return VK_FORMAT_R5G6B5_UNORM_PACK16;
    case 0x9: return VK_FORMAT_R8_UNORM;
    case 0xA: return VK_FORMAT_R8G8_UNORM;
    default: return VK_FORMAT_B8G8R8A8_UNORM;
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

static std::map<u64, Surface> g_parked;
u64 g_surf_changes;  // surfaces added, moved or removed (see bind_render_targets)
static void ms_forget(Image* im);  // (MSAA, below)
static u64 park_key(u32 addr, bool depth, u32 fmt, float scale) {
    return (u64)addr << 16 | (u64)(scale * 8.0f + 0.5f) << 8 | (u64)depth << 7 | fmt;
}
static float surface_scale(u32 addr, u32 w, u32 h);

// New surfaces start out zero, so nothing depends on what the driver's memory held.
static void clear_new_image(Image* im, bool depth) {
    image_use_transfer_dst(im);
    if (depth) {
        VkClearDepthStencilValue v{0.0f, 0};
        VkImageSubresourceRange r{im->aspect, 0, 1, 0, 1};
        vkCmdClearDepthStencilImage(cmd(), im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    } else {
        VkClearColorValue v{};
        VkImageSubresourceRange r{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd(), im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &r);
    }
}

Surface* get_surface(u32 addr, u32 fmt, bool depth, u32 w, u32 h, u32 pitch, float scale) {
    auto it = g_surfaces.find(addr);
    const bool exact = depth || scale < 0;  // (res_atlas_scale)
    if (scale < 0) scale = -scale;
    if (scale == 0) scale = surface_scale(addr, w, h);
    // (a color target stays scaled once it is; depth buffers keep one image per scale, see bind_render_targets)
    if (!exact && it != g_surfaces.end() && !it->second.depth && it->second.fmt == fmt) scale = std::max(scale, it->second.scale);
    if (it != g_surfaces.end() && (it->second.depth != depth || it->second.fmt != fmt || (exact && it->second.scale != scale))) {
        g_surf_changes++;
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
    }
    g_surf_changes++;  // (a new or grown surface from here on)
    if (it != g_surfaces.end()) {
        Surface& s = it->second;
        keep = s.depth == depth && s.fmt == fmt && s.pitch == pitch;
        if (keep) {
            old = s;
            w = std::max(w, s.w);
            h = std::max(h, s.h);
        } else {
            forget_feedback(s.tex);
            ms_forget(s.tex);
            image_destroy(s.tex);
        }
        image_destroy(s.color_view);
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
    // True triple screens (core/triple.cpp): the 3D frame's size (color and depth) is held three times as wide, the side
    // screens' views beside the game's own, which stays in its place at the left (nothing else sees the extra columns)
    // GT6's one depth buffer is larger than the frame (1536x1408 at c1500000), so it gets at least three frames' width:
    // a draw's scissor stops at its narrowest attachment (Kyle's first run, 14 Nov: only 512 columns of the left screen).
    u32 img_w = res_px(scale, w);
    if (triple_true()) {
        if (w == 1280 && h == 720) img_w *= 3;
        else if (depth && w >= 1280 && w <= 1600 && h >= 720 && h <= 1440) img_w = std::max<u32>(img_w, 3 * res_px(scale, 1280));
    }
    const bool wide = img_w > res_px(scale, w);
    s.tex = image_create(surface_format(fmt, depth), img_w, res_px(scale, h), 1, 1, false, depth ? IMG_DEPTH_TARGET : IMG_COLOR_TARGET,
                         wide ? "surface (three screens)" : "surface");
    clear_new_image(s.tex, depth);
    if (keep) {
        if (old.scale == scale) image_copy(old.tex, 0, 0, s.tex, 0, 0, old.tex->w, old.tex->h);
        else blit_image(old.tex, 0, 0, old.tex->w, old.tex->h, s.tex, 0, 0, res_px(scale, old.w), res_px(scale, old.h), true);
        forget_feedback(old.tex);
        ms_forget(old.tex);
        image_destroy(old.tex);
        s.dirty_gpu = old.dirty_gpu;
        s.gen = old.gen + 1;
    }
    LOGI("RSX: new %s surface %08x %ux%u fmt %x pitch %u%s", depth ? "depth" : "color", addr, w, h, fmt, pitch, keep ? " (grown)" : "");
    return &(g_surfaces[addr] = s);
}

Surface* find_surface(u32 addr) {
    auto it = g_surfaces.find(addr);
    return it == g_surfaces.end() ? nullptr : &it->second;
}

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

Surface* find_surface_at(u32 addr, u32* x, u32* y) {
    auto it = g_surfaces.upper_bound(addr);
    while (it != g_surfaces.begin()) {
        --it;
        Surface& s = it->second;
        if (addr - s.addr >= 0x10000000u) break;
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

// Upload rows of guest A8R8G8B8 pixels (bytes A R G B) into a B8G8R8A8 image at row y0: each texel's bytes reverse.
static void upload_guest_rows(Image* im, u32 y0, u32 row_px, u32 rows, u32 ea, u32 pitch, u32 x0 = 0) {
    const u64 bytes = (u64)row_px * rows * 4;
    const u64 off = g_ring_upload.alloc(bytes, 16);
    u32* out = (u32*)g_ring_upload.at(off);
    for (u32 y = 0; y < rows; y++) {
        const u32* in = (const u32*)vm_ptr(ea + y * pitch);
        u32* o = out + (size_t)y * row_px;
        for (u32 x = 0; x < row_px; x++) o[x] = __builtin_bswap32(in[x]);
    }
    image_use_transfer_dst(im);
    VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
    r.bufferOffset = off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageOffset = {(s32)x0, (s32)y0, 0};
    r.imageExtent = {row_px, rows, 1};
    VkCopyBufferToImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
    ci.srcBuffer = g_ring_upload.buffer();
    ci.dstImage = im->img;
    ci.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ci.regionCount = 1;
    ci.pRegions = &r;
    vkCmdCopyBufferToImage2(cmd(), &ci);
}

// ---- internal resolution (res_scale != 1), see gl_renderer.cpp ----------------------------------------------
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
    // the display buffers, and targets of their size (the 3D view: lower when the upscaler brings it up to them)
    for (const rsx::DisplayBuffer& b : rsx::g_gcm.display)
        if (b.width && rsx::LOCAL_BASE + b.offset == addr) return rs;
    for (const rsx::DisplayBuffer& b : rsx::g_gcm.display)
        if (b.width == w && b.height == h) return upscale_on() ? upscale_render_scale() : rs;
    return 1.0f;
}

// ---- upscaling: what it takes from the 3D frame --------------------------------------------------------------
static Image* g_up_mv;     // motion vectors, drawn along with the 3D frame
static Image* g_up_mv_last;  // those of the frame the SPUs are working on (the two swap)
static Image* g_up_depth;  // the frame's depth buffer, as bound
static Image* g_up_color;  // its inputs: the tone-mapped frame in linear light, the depth as a colour
static Image* g_up_zcopy;
static Image* g_up_out;
static bool g_up_clear_mv = true;
static bool g_up_active;   // the last frame went through it: this one is drawn for it too
static u64 g_up_flip;
static bool g_snap_upscaled;
static bool g_up_pending;  // its inputs are ready; it runs when the picture from the SPUs arrives, so the SPUs never wait for it
static bool g_up_reset;
static float g_up_ms, g_up_jx, g_up_jy;

bool res_frame_jitter(float* ndc_x, float* ndc_y) {
    if (!g_up_active || rsx::g_gcm.flips - g_up_flip > 2 || !g_up_mv) return false;
    float x, y;
    upscale_jitter(&x, &y);
    *ndc_x = 2.0f * x / g_up_mv->w;
    *ndc_y = 2.0f * y / g_up_mv->h;
    return true;
}

static Image* g_hi_snap;  // the 3D frame as drawn and as the SPUs got it; rows they wrote
static Image* g_lo_snap;
static Image* g_up_tex;
static Image* g_glare_hi;  // the same for the glare image
static Image* g_glare_lo;
static u32 g_glare_w, g_glare_h;
static u64 g_glare_flip;
static u32 g_snap_w, g_snap_h, g_snap_src, g_up_w, g_up_h;
static float g_snap_scale;
static u64 g_snap_flip;
static bool g_snap_valid;

static const char* const kComposeVs =
    "#version 450\n"
    "void main() { gl_Position = vec4(float((gl_VertexIndex & 1) * 4 - 1), float((gl_VertexIndex >> 1) * 4 - 1), 0.0, 1.0); }\n";
// The game's own tone map, so what the upscaler works on is the picture that is seen; it wants that in linear light.
static const char* const kUpColorFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D t;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  vec4 c = texelFetch(t, ivec2(gl_FragCoord.xy), 0);\n"
    "  float a = floor(c.a * 255.0 + 0.5) / 256.0;\n"
    "  float d = (((2956.0017 * a + 6168.892) * a + 416.988) * a) + 1.0;\n"
    "  float n = (7432.796 * a + 2066.259) * a + 25.618;\n"
    "  o = vec4(pow(clamp(c.rgb * (n / d), 0.0, 1.0), vec3(2.2)), 1.0);\n"
    "}\n";
static const char* const kUpDepthFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D t;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() { o = vec4(texelFetch(t, ivec2(gl_FragCoord.xy), 0).r); }\n";

static void up_pass(Image* src, VkImageAspectFlags aspect, Image* dst, const char* fs) {
    const Targets saved = current_targets();
    end_rendering();
    image_use_sampled(src);
    Targets t;
    t.color[0] = dst;
    t.n = 1;
    set_targets(t);
    g_render_internal = true;
    begin_rendering();
    VkCommandBuffer c = cmd();
    draw_internal_state(dst->w, dst->h, 0xF);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, fs, (u32)dst->fmt, 1, 0));
    VkDescriptorImageInfo ii{nearest_sampler(), image_view(src, kIdentity, aspect), aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstBinding = 13;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 1, &w);
    vkCmdDraw(c, 3, 1, 0, 0);
    end_rendering();
    g_render_internal = false;
    set_targets(saved);
    draw_state_lost();
}

// The frame through the upscaler, for the composing to use. False: it isn't a whole frame with what the upscaler needs.
static bool up_run(const Surface* s, u32 W, u32 H, u32 DW, u32 DH, bool whole, bool few_matched) {
    if (!upscale_on() || !whole || !g_up_mv || !g_up_depth || g_up_mv->w != W || g_up_mv->h != H) return false;
    if (!g_up_color || g_up_color->w != W || g_up_color->h != H) {
        image_destroy(g_up_color);
        image_destroy(g_up_zcopy);
        g_up_color = image_create(VK_FORMAT_R16G16B16A16_SFLOAT, W, H, 1, 1, false, IMG_COLOR_TARGET, "upscaler color");
        g_up_zcopy = image_create(VK_FORMAT_R32_SFLOAT, W, H, 1, 1, false, IMG_COLOR_TARGET, "upscaler depth");
    }
    if (!g_up_out || g_up_out->w != DW || g_up_out->h != DH) {
        image_destroy(g_up_out);
        g_up_out = image_create(VK_FORMAT_R16G16B16A16_SFLOAT, DW, DH, 1, 1, false, IMG_STORAGE, "upscaler output");
    }
    up_pass(s->tex, VK_IMAGE_ASPECT_COLOR_BIT, g_up_color, kUpColorFs);
    up_pass(g_up_depth, VK_IMAGE_ASPECT_DEPTH_BIT, g_up_zcopy, kUpDepthFs);
    static u64 last_us;
    const u64 now = host_time_us();
    const float ms = last_us ? (now - last_us) / 1000.0f : 16.7f;
    last_us = now;
    const bool first = !g_up_active || rsx::g_gcm.flips - g_up_flip > 2;
    g_up_reset = first || few_matched;
    g_up_ms = ms;
    upscale_jitter(&g_up_jx, &g_up_jy);
    upscale_next_jitter();
    std::swap(g_up_mv, g_up_mv_last);  // (the next frame draws into the other one)
    if (!g_up_mv || g_up_mv->w != W || g_up_mv->h != H) {
        image_destroy(g_up_mv);
        g_up_mv = image_create(VK_FORMAT_R16G16_SFLOAT, W, H, 1, 1, false, IMG_COLOR_TARGET, "motion vectors");
    }
    g_up_pending = true;
    return true;
}

// The frame being read back for the SPUs: kept until what they make of it arrives.
static void res_snapshot(const Surface* s, bool whole) {
    const u32 W = res_px(s->scale, s->w), H = res_px(s->scale, s->h);
    const float disp = upscale_on() ? g_settings.res_scale : s->scale;  // (the scale the display buffers have)
    const u32 DW = res_px(disp, s->w), DH = res_px(disp, s->h);
    if (!g_hi_snap || g_snap_w != s->w || g_snap_h != s->h || g_snap_scale != disp) {
        image_destroy(g_hi_snap);
        image_destroy(g_lo_snap);
        g_hi_snap = image_create(VK_FORMAT_B8G8R8A8_UNORM, DW, DH, 1, 1, false, IMG_TEXTURE, "frame snapshot");
        g_lo_snap = image_create(VK_FORMAT_B8G8R8A8_UNORM, s->w, s->h, 1, 1, false, IMG_TEXTURE, "frame snapshot");
        g_snap_w = s->w;
        g_snap_h = s->h;
        g_snap_scale = disp;
    }
    bool few_matched = false;
    if (upscale_wanted()) draw_mv_next_frame(&few_matched);
    g_snap_upscaled = up_run(s, W, H, DW, DH, whole, few_matched);
    if (g_snap_upscaled) {
        g_up_active = true;
        g_up_flip = rsx::g_gcm.flips;
    } else {
        g_up_active = false;
        if (W == DW) image_copy(s->tex, 0, 0, g_hi_snap, 0, 0, W, H);
        else blit_image(s->tex, 0, 0, W, H, g_hi_snap, 0, 0, DW, DH, true);
    }
    g_up_clear_mv = true;
    g_up_depth = nullptr;
    blit_image(s->tex, 0, 0, W, H, g_lo_snap, 0, 0, s->w, s->h, true);
    g_snap_src = s->addr;
    g_snap_flip = rsx::g_gcm.flips;
    g_snap_valid = true;
}

// The glare image being read back for the SPUs at 480x270 (see res_compose).
static void res_glare_snapshot(const Surface* s, u32 w, u32 h) {
    const u32 W = res_px(s->scale, w), H = res_px(s->scale, h);
    if (!g_glare_hi || g_glare_w != W || g_glare_h != H) {
        image_destroy(g_glare_hi);
        image_destroy(g_glare_lo);
        g_glare_hi = image_create(VK_FORMAT_B8G8R8A8_UNORM, W, H, 1, 1, false, IMG_TEXTURE, "glare snapshot");
        g_glare_lo = image_create(VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1, false, IMG_TEXTURE, "glare snapshot");
        g_glare_w = W;
        g_glare_h = H;
    }
    image_copy(s->tex, 0, 0, g_glare_hi, 0, 0, W, H);
    blit_image(g_glare_hi, 0, 0, W, H, g_glare_lo, 0, 0, w, h, true);
    g_glare_flip = rsx::g_gcm.flips;
}

// ---- true triple screens (core/triple.cpp): the side screens' pictures -----------------------------------------------
// When the frame is read back for the SPUs, its side views (the columns past the game's own) go through the game's tone
// map into g_side_pic, left screen then right. The SPUs' own work (glare, blur, edge smoothing) is on the centre only.
static const char* const kSideFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D t;\n"
    "layout(push_constant) uniform P { vec4 p; };\n"  // first column of the side views in the frame; p.y 1: GT6_TRIPLE_CENTRE_RAW
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  int off = p.y > 0.5 && gl_FragCoord.x < p.x ? 0 : int(p.x);\n"  // (measuring: the left screen gets the centre view)
    "  vec4 c = texelFetch(t, ivec2(gl_FragCoord.xy) + ivec2(off, 0), 0);\n"
    "  float a = floor(c.a * 255.0 + 0.5) / 256.0;\n"
    "  float d = (((2956.0017 * a + 6168.892) * a + 416.988) * a) + 1.0;\n"
    "  float n = (7432.796 * a + 2066.259) * a + 25.618;\n"
    "  float k = p.y > 1.5 && gl_FragCoord.x < p.x ? 0.25 : 1.0;\n"  // (measuring, GT6_TRIPLE_CENTRE_RAW=2: a quarter, to see above white)
    "  o = vec4(clamp(c.rgb * (n / d) * k, 0.0, 1.0), 1.0);\n"
    "}\n";
static Image* g_side_pic;
static u64 g_side_flip;
static bool g_side_valid;

static void triple_side_snapshot(const Surface* s) {
    const u32 W = res_px(s->scale, s->w), H = res_px(s->scale, s->h);
    if (!triple_true() || !camera_view_triple_live() || s->tex->w < 3 * W) return;
    if (!g_side_pic || g_side_pic->w != 2 * W || g_side_pic->h != H) {
        image_destroy(g_side_pic);
        g_side_pic = image_create(VK_FORMAT_B8G8R8A8_UNORM, 2 * W, H, 1, 1, false, IMG_COLOR_TARGET, "side screens");
    }
    const Targets saved = current_targets();
    end_rendering();
    image_use_sampled(s->tex);
    Targets t;
    t.color[0] = g_side_pic;
    t.n = 1;
    set_targets(t);
    g_render_internal = true;
    begin_rendering();
    VkCommandBuffer c = cmd();
    draw_internal_state(g_side_pic->w, g_side_pic->h, 0xF);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, kSideFs, (u32)g_side_pic->fmt, 1, 0));
    VkDescriptorImageInfo ii{nearest_sampler(), image_view(s->tex, kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstBinding = 13;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &ii;
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 1, &w);
    // GT6_TRIPLE_CENTRE_RAW=1 (measuring only): the left screen gets the centre view through the same tone map as the
    // sides, so the centre screen beside it shows what the SPUs add
    // (=2: at a quarter of its brightness, so what the tone map clips above white can be read back)
    static const float centre_raw = getenv("GT6_TRIPLE_CENTRE_RAW") ? (float)atoi(getenv("GT6_TRIPLE_CENTRE_RAW")) : 0.0f;
    const float pc[4] = {(float)W, centre_raw, 0, 0};
    vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
    vkCmdDraw(c, 3, 1, 0, 0);
    end_rendering();
    g_render_internal = false;
    set_targets(saved);
    draw_state_lost();
    g_side_flip = rsx::g_gcm.flips;
    g_side_valid = true;
}

static const char* const kComposeFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D up_tex;\n"
    "layout(set = 1, binding = 14) uniform sampler2D hi_tex;\n"
    "layout(set = 1, binding = 15) uniform sampler2D lo_tex;\n"
    "layout(set = 1, binding = 11) uniform sampler2D glare_hi;\n"
    "layout(set = 1, binding = 12) uniform sampler2D glare_lo;\n"
    "layout(push_constant) uniform P { vec4 p; vec4 rows; };\n"  // scale, mode, a higher-resolution glare image is there, top row of a menu's 3D view; first and last row written, last column, first column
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
    "vec3 lo_at(ivec2 q) {\n"
    "  vec3 v = tonemap(texelFetch(lo_tex, clamp(q - ivec2(rows.w, p.w), ivec2(0), lo_last()), 0));\n"
    "  return p.y >= 4.0 ? clamp(v, 0.0, 1.0) : v;\n"
    "}\n"  // (what went into the upscaler was clamped: bright clouds came out pink and green)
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
    "  float m = p.y >= 4.0 ? p.y - 4.0 : p.y;\n"  // (4 up: hi is the upscaler's output, tone-mapped already and in linear light)
    "  if (m != 0.0) {\n"
    "    vec3 lo = mix(mix(lo_at(i), lo_at(i + ivec2(1, 0)), f.x), mix(lo_at(i + ivec2(0, 1)), lo_at(i + ivec2(1, 1)), f.x), f.y);\n"
    "    vec4 hi_t = texelFetch(hi_tex, ivec2(gl_FragCoord.xy) - ivec2(vec2(rows.w, p.w) * p.x + 0.5), 0);\n"
    "    vec3 hi = p.y >= 4.0 ? pow(clamp(hi_t.rgb, 0.0, 1.0), vec3(1.0 / 2.2)) : tonemap(hi_t);\n"
    "    c = m == 2.0 ? hi + max(up.rgb - lo, vec3(0.0)) : up.rgb + (hi - lo) * m;\n"
    // (a small menu view, or the upscaler's picture: the SPUs' edge smoothing makes up - lo spike at every edge, which came out as specks and fringes,
    // so only what the SPUs changed over an area counts: the smallest change near the pixel, per channel)
    "    if (p.z == 2.0 || p.y >= 4.0) {\n"
    "      vec3 e[16], d[4];\n"
    "      for (int k = 0; k < 16; k++) { ivec2 q = i + ivec2(k & 3, k >> 2) - 1; e[k] = up_at(q).rgb - lo_at(q); }\n"
    "      for (int k = 0; k < 4; k++) {\n"
    "        d[k] = vec3(1.0);\n"
    "        for (int y = 0; y < 3; y++) for (int x = 0; x < 3; x++) {\n"
    "          vec3 v = e[(k & 1) + x + ((k >> 1) + y) * 4];\n"
    "          d[k] = mix(d[k], v, lessThan(abs(v), abs(d[k])));\n"
    "        }\n"
    "      }\n"
    "      c = hi + mix(mix(d[0], d[1], f.x), mix(d[2], d[3], f.x), f.y);\n"
    "    }\n"
    "    if (p.z == 1.0) {\n"
    "      vec2 uv = gl_FragCoord.xy / vec2(textureSize(hi_tex, 0));\n"
    "      c += glare_at(glare_hi, uv) - glare_at(glare_lo, uv);\n"
    "    }\n"
    "  }\n"
    "  o = vec4(clamp(c, 0.0, 1.0), up.a);\n"
    "}\n";

// HDR output: what the frame has above white. The SPUs' tone map clips at 1 in the 8-bit display surface, but the same sum
// on the high-resolution frame doesn't clip, so this keeps the part above 1 in linear light for the present pass.
static const char* const kHdrExcessFs =
    "#version 450\n"
    "layout(set = 1, binding = 14) uniform sampler2D hi_tex;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() {\n"
    "  vec4 t = texelFetch(hi_tex, ivec2(gl_FragCoord.xy), 0);\n"
    "  float a = floor(t.a * 255.0 + 0.5) / 256.0;\n"
    "  float d = (((2956.0017 * a + 6168.892) * a + 416.988) * a) + 1.0;\n"
    "  float n = (7432.796 * a + 2066.259) * a + 25.618;\n"
    "  o = vec4(max(pow(t.rgb * (n / d), vec3(2.2)) - 1.0, vec3(0.0)), 1.0);\n"
    "}\n";
// The window's picture in HDR. The surface is filtered in its display values, as the blit does; 2.2 is what its tone map fits.
static const char* const kHdrPresentFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D sdr_tex;\n"
    "layout(set = 1, binding = 14) uniform sampler2D excess_tex;\n"
    "layout(set = 1, binding = 15) uniform sampler2D base_tex;\n"  // the surface as res_compose left it
    "layout(push_constant) uniform P { vec4 p; vec4 r; };\n"  // game white nits, peak / white, 1 HDR10 or 2 scRGB, 1 highlights + 2 sharp filter + black floor / white below 1; source pixels per window pixel x, y, picture's corner x, y
    "layout(location = 0) out vec4 o;\n"
    "vec3 at(sampler2D t, vec2 q) {\n"
    "  ivec2 n = textureSize(t, 0) - 1;\n"
    "  if ((int(p.w) & 2) != 0) return texelFetch(t, clamp(ivec2(floor(q)), ivec2(0), n), 0).rgb;\n"
    "  vec2 g = q - 0.5, f = fract(g);\n"
    "  ivec2 i = ivec2(floor(g));\n"
    "  return mix(mix(texelFetch(t, clamp(i, ivec2(0), n), 0).rgb, texelFetch(t, clamp(i + ivec2(1, 0), ivec2(0), n), 0).rgb, f.x),\n"
    "             mix(texelFetch(t, clamp(i + ivec2(0, 1), ivec2(0), n), 0).rgb, texelFetch(t, clamp(i + 1, ivec2(0), n), 0).rgb, f.x), f.y);\n"
    "}\n"
    "vec3 pq(vec3 nits) {\n"
    "  vec3 y = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));\n"
    "  return pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));\n"
    "}\n"
    "void main() {\n"
    "  vec2 q = (gl_FragCoord.xy - r.zw) * r.xy;\n"
    "  vec3 s = at(sdr_tex, q), lin = pow(s, vec3(2.2));\n"
    "  lin = fract(p.w) + (1.0 - fract(p.w)) * lin;\n"  // (the black level; white stays where it is)
    "  if ((int(p.w) & 1) != 0) {\n"
    // anything drawn after compose (the HUD, the pause dim) changed the surface: no highlights there
    "    vec3 d = abs(s - at(base_tex, q));\n"
    "    lin += at(excess_tex, q) * (1.0 - smoothstep(1.0 / 255.0, 4.0 / 255.0, max(d.r, max(d.g, d.b))));\n"
    // rolled off below the peak, keeping the hue
    "    float m = max(lin.r, max(lin.g, lin.b));\n"
    "    if (m > 1.0 && p.y > 1.0) lin *= (1.0 + (p.y - 1.0) * (1.0 - exp(-(m - 1.0) / (p.y - 1.0)))) / m;\n"
    "    else if (m > 1.0) lin /= m;\n"
    "  }\n"
    "  vec3 nits = lin * p.x;\n"
    "  if (p.z == 2.0) o = vec4(nits / 80.0, 1.0);\n"
    "  else o = vec4(pq(mat3(0.6274, 0.0691, 0.0164, 0.3293, 0.9195, 0.0880, 0.0433, 0.0114, 0.8956) * nits), 1.0);\n"
    "}\n";
static Image* g_hdr_excess;  // for the present pass: the frame's highlights, and the surface they go with
static Image* g_hdr_base;
static u32 g_hdr_addr;
static u64 g_hdr_flip;
static bool g_hdr_sidecar;  // the window is in HDR

// The rectangle res_compose just wrote: its highlights, and a copy of the surface to see later what was drawn over it.
static void hdr_sidecar(Surface* s, u32 x, u32 y, u32 w, u32 h, u32 surface_w, u32 surface_h) {
    if (!g_hdr_excess || g_hdr_excess->w != s->tex->w || g_hdr_excess->h != s->tex->h) {
        image_destroy(g_hdr_excess);
        image_destroy(g_hdr_base);
        g_hdr_excess = image_create(VK_FORMAT_R16G16B16A16_SFLOAT, s->tex->w, s->tex->h, 1, 1, false, IMG_COLOR_TARGET, "HDR highlights");
        g_hdr_base = image_create(VK_FORMAT_B8G8R8A8_UNORM, s->tex->w, s->tex->h, 1, 1, false, IMG_TEXTURE, "HDR base");
        g_hdr_addr = 0;
    }
    Targets t;
    t.color[0] = g_hdr_excess;
    t.n = 1;
    set_targets(t);
    begin_rendering();
    VkCommandBuffer c = cmd();
    if (g_hdr_addr != s->addr || g_hdr_flip != rsx::g_gcm.flips) {  // a new frame: nothing above white until composed
        VkClearAttachment at{};
        at.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        VkClearRect cr{{{0, 0}, {s->tex->w, s->tex->h}}, 0, 1};
        vkCmdClearAttachments(c, 1, &at, 1, &cr);
        g_hdr_addr = s->addr;
        g_hdr_flip = rsx::g_gcm.flips;
    }
    draw_clear_state(x, y, w, h, surface_w, surface_h, 0xF, false, 0, 0);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, kHdrExcessFs, VK_FORMAT_R16G16B16A16_SFLOAT, 1, 0));
    VkDescriptorImageInfo ii{nearest_sampler(), image_view(g_hi_snap, kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstBinding = 14;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 1, &wr);
    vkCmdDraw(c, 3, 1, 0, 0);
    end_rendering();
    image_copy(s->tex, x, y, g_hdr_base, x, y, w, h);
}

// final = up(SPU output) + tonemap(hi-res frame) - up(tonemap(frame the SPUs got)). May run in the middle of setting
// up a draw: the state it changes is set again.
// A menu's 3D view (top_left): the frame's corner is at column x0, row first of the picture.
static void res_compose(Surface* s, u32 first, u32 last, u32 row_px, u32 x0 = 0, bool top_left = false, bool small_view = false) {
    static const float mode = getenv("GT6_RES_COMPOSE") ? (float)atof(getenv("GT6_RES_COMPOSE")) : 1.0f;
    const Targets saved = current_targets();
    end_rendering();
    const bool glare = !top_left && g_glare_hi && rsx::g_gcm.flips - g_glare_flip <= 2 && bloom_strength() == 1.0f;  // (a changed strength: the SPUs' glare alone)
    const bool upscaled = g_snap_upscaled && !top_left;
    if (upscaled && g_up_pending) {
        g_up_pending = false;
        upscale_dispatch(g_up_color, g_up_zcopy, g_up_mv_last, g_up_out, g_up_jx, g_up_jy, g_up_reset, g_up_ms);
    }
    Image* const src[5] = {g_up_tex, upscaled ? g_up_out : g_hi_snap, g_lo_snap, glare ? g_glare_hi : g_lo_snap, glare ? g_glare_lo : g_lo_snap};
    static const u32 bindings[5] = {13, 14, 15, 11, 12};
    for (Image* im : src) image_use_sampled(im);
    Targets t;
    t.color[0] = s->tex;
    t.n = 1;
    set_targets(t);
    g_render_internal = true;
    begin_rendering();
    VkCommandBuffer c = cmd();
    const u32 cols = std::min(row_px, g_snap_w);
    const u32 y0 = res_px(s->scale, first), y1 = res_px(s->scale, last);
    const u32 px0 = res_px(s->scale, x0);
    draw_clear_state(px0, y0, res_px(s->scale, cols) - px0, y1 - y0, res_px(s->scale, cols), res_px(s->scale, g_snap_h), 0xF, false, 0, 0);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, kComposeFs, VK_FORMAT_B8G8R8A8_UNORM, 1, 0));
    VkDescriptorImageInfo ii[5];
    VkWriteDescriptorSet w[5];
    for (int i = 0; i < 5; i++) {
        ii[i] = {nearest_sampler(), image_view(src[i], kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        w[i] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstBinding = bindings[i];
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &ii[i];
    }
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 5, w);
    const float pc[8] = {s->scale, upscaled ? mode + 4.0f : mode, glare ? 1.0f : small_view ? 2.0f : 0.0f, top_left ? (float)first : 0.0f, (float)first, (float)(last - 1), (float)(row_px - 1), (float)x0};
    vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
    vkCmdDraw(c, 3, 1, 0, 0);
    end_rendering();
    if (g_hdr_sidecar && !top_left) hdr_sidecar(s, px0, y0, res_px(s->scale, cols) - px0, y1 - y0, res_px(s->scale, cols), res_px(s->scale, g_snap_h));
    g_render_internal = false;
    set_targets(saved);
    draw_state_lost();
}

// ---- anti-aliasing: FXAA or SMAA on the SPUs' picture (see rsx/aa.h) --------------------------------------------------
#define AA_VK_HEAD1 "#version 450\nlayout(set = 1, binding = 13) uniform sampler2D src;\nlayout(push_constant) uniform P { vec4 r; };\n"
static const char* const kFxaaFs = AA_VK_HEAD1 AA_FXAA_BODY;
static const char* const kSmaaEdgesFs = AA_VK_HEAD1 AA_SMAA_EDGES_BODY;
static const char* const kSmaaWeightsFs = "#version 450\nlayout(set = 1, binding = 14) uniform sampler2D edg;\nlayout(push_constant) uniform P { vec4 r; };\n" AA_SMAA_WEIGHTS_BODY;
static const char* const kSmaaBlendFs =
    "#version 450\nlayout(set = 1, binding = 13) uniform sampler2D src;\nlayout(set = 1, binding = 14) uniform sampler2D wgt;\nlayout(push_constant) uniform P { vec4 r; };\n" AA_SMAA_BLEND_BODY;
static Image* aa_image(Image** im, VkFormat fmt, u32 w, u32 h, ImageUse use, const char* what) {
    if (!*im || (*im)->w != w || (*im)->h != h || (*im)->fmt != fmt) {
        image_destroy(*im);
        *im = image_create(fmt, w, h, 1, 1, false, use, what);
    }
    return *im;
}
// Filters the rect of the display buffer s in place, from a copy of it. May run in the middle of setting up a draw: the
// state it changes is set again.
static void aa_post(Surface* s, const AaRect& r) {
    static Image *copy, *edges, *weights;
    const int mode = aa_post_mode();
    const s32 W = (s32)s->tex->w, H = (s32)s->tex->h;
    const s32 x0 = std::min(res_px(s->scale, r.x0), W), y0 = std::min(res_px(s->scale, r.y0), H);
    const s32 x1 = std::min(res_px(s->scale, r.x1), W), y1 = std::min(res_px(s->scale, r.y1), H);
    if (x1 - x0 < 2 || y1 - y0 < 2 || !mode) return;
    if (s->tex->fmt != VK_FORMAT_B8G8R8A8_UNORM && s->tex->fmt != VK_FORMAT_R8G8B8A8_UNORM) return;  // (only the 8-bit picture)
    aa_image(&copy, s->tex->fmt, s->tex->w, s->tex->h, IMG_TEXTURE, "anti-aliasing copy");
    const Targets saved = current_targets();
    end_rendering();
    image_copy(s->tex, x0, y0, copy, x0, y0, x1 - x0, y1 - y0);
    g_render_internal = true;
    const float pc[8] = {(float)x0, (float)y0, (float)(x1 - 1), (float)(y1 - 1), 0, 0, 0, 0};
    // one full-screen pass into dst, reading t13 and t14 (null: none)
    const auto pass = [&](const char* fs, Image* dst, Image* t13, Image* t14) {
        if (t13) image_use_sampled(t13);
        if (t14) image_use_sampled(t14);
        Targets t;
        t.color[0] = dst;
        t.n = 1;
        set_targets(t);
        begin_rendering();
        VkCommandBuffer c = cmd();
        draw_clear_state(x0, y0, x1 - x0, y1 - y0, W, H, 0xF, false, 0, 0);
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, fs, dst->fmt, 1, 0));
        VkDescriptorImageInfo ii[2];
        VkWriteDescriptorSet wr[2];
        int n = 0;
        Image* const src[2] = {t13, t14};
        for (int i = 0; i < 2; i++) {
            if (!src[i]) continue;
            ii[n] = {nearest_sampler(), image_view(src[i], kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            wr[n] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            wr[n].dstBinding = 13 + i;
            wr[n].descriptorCount = 1;
            wr[n].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            wr[n].pImageInfo = &ii[n];
            n++;
        }
        vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, n, wr);
        vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
        vkCmdDraw(c, 3, 1, 0, 0);
        end_rendering();
    };
    if (mode == 1) {
        pass(kFxaaFs, s->tex, copy, nullptr);
    } else {
        aa_image(&edges, VK_FORMAT_R8G8B8A8_UNORM, s->tex->w, s->tex->h, IMG_COLOR_TARGET, "SMAA edges");
        aa_image(&weights, VK_FORMAT_R8G8B8A8_UNORM, s->tex->w, s->tex->h, IMG_COLOR_TARGET, "SMAA weights");
        pass(kSmaaEdgesFs, edges, copy, nullptr);
        pass(kSmaaWeightsFs, weights, nullptr, edges);
        pass(kSmaaBlendFs, s->tex, copy, weights);
    }
    image_written(s->tex, x0, y0, x1, y1);
    // HDR: the present pass tells what was drawn after compose from this copy; the filter isn't something drawn over it
    if (g_hdr_sidecar && g_hdr_base && g_hdr_addr == s->addr && g_hdr_flip == rsx::g_gcm.flips && g_hdr_base->w == s->tex->w && g_hdr_base->h == s->tex->h)
        image_copy(s->tex, x0, y0, g_hdr_base, x0, y0, x1 - x0, y1 - y0);
    g_render_internal = false;
    set_targets(saved);
    draw_state_lost();
    s->gen++;
    static int logged;
    if (logged++ < 3) LOGI("anti-aliasing: %s on %08x, %d,%d to %d,%d", mode == 1 ? "FXAA" : "SMAA", s->addr, x0, y0, x1, y1);
}
// Before the first draw into a display buffer, and at the flip: the SPUs' picture there gets its filter.
static void aa_apply_pending(Surface* s) {
    AaRect r;
    if (s && !s->depth && res_is_display(s->addr) && aa_take_rect(s->addr, s->gen, &r)) aa_post(s, r);
}

// Rows the CPU/SPUs wrote, into a scaled surface: stretched in, and if they are the SPUs' picture of the frame kept
// by res_snapshot, composed with it.
static void upload_scaled(Surface* s, u32 first, u32 last, u32 row_px) {
    if (!g_up_tex || g_up_w < s->w || g_up_h < s->h) {
        image_destroy(g_up_tex);
        g_up_w = std::max(g_up_w, s->w);
        g_up_h = std::max(g_up_h, s->h);
        g_up_tex = image_create(VK_FORMAT_B8G8R8A8_UNORM, g_up_w, g_up_h, 1, 1, false, IMG_TEXTURE, "rows from memory");
    }
    upload_guest_rows(g_up_tex, first, row_px, last - first, s->addr + first * s->pitch, s->pitch);
    blit_image(g_up_tex, 0, first, row_px, last, s->tex, 0, res_px(s->scale, first), res_px(s->scale, row_px), res_px(s->scale, last), true);
    const u32 end = std::min(last, g_snap_h);
    if (g_snap_valid && res_is_display(s->addr) && g_snap_scale == s->scale && first < end && rsx::g_gcm.flips - g_snap_flip <= 2) {
        res_compose(s, first, end, row_px);
        g_wide_hud = camera_view_hud_squeeze();
        g_wide_hud_ea = s->addr;
        g_hud_phase = true, g_hud_draw_n = 0;
    }
}

static u64 g_rt_epoch = 1;
// Remembers what the surface's rows hold in guest memory, to tell later whether they were really written.
static void note_memory_rows(Surface* s, u32 first, u32 last) {
    if (s->row_hash.size() != s->h) {
        s->row_hash.assign(s->h, 0);
        first = 0;
        last = s->h;
    }
    const u32 row_bytes = std::min(s->w, s->pitch / 4) * 4;
    for (u32 y = first; y < last; y++) s->row_hash[y] = glr::mem_hash(vm_ptr(s->addr + y * s->pitch), row_bytes);
}
// A menu's small 3D view (Racing Gear's driver, 293x373; the Tuning & Servicing panels, 1122x253): the SPUs write only
// that rectangle of the display buffer. The rest of its rows in memory is an old picture, which must not go over what
// the GPU drew there. The size comes from the copy for the SPUs, the place from which pixels first change.
static u32 g_part_w, g_part_h, g_part_x = ~0u, g_part_y = ~0u, g_part_dx;  // (dx: columns before the view in the SPUs' buffer)
static u64 g_part_flip;
static void set_frame_part(u32 w, u32 h) {
    if (w != g_part_w || h != g_part_h) g_part_x = g_part_y = ~0u;
    g_part_w = w;
    g_part_h = h;
    g_part_flip = rsx::g_gcm.flips;
}
// Copies wider than 1024 go in two pieces, the second from column 1024; only its width tells a whole frame from a view.
static void note_frame_copy(const Surface* s, u32 sx, u32 w, u32 h, u32 dx) {
    if (sx == 0) g_part_dx = dx;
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
    const u32 ea = s->addr + y * s->pitch + x * 4;
    if (s->scale == 1.0f) {
        upload_guest_rows(s->tex, y, w, h, ea, s->pitch, x);
    } else {
        if (!g_up_tex || g_up_w < s->w || g_up_h < s->h) {
            image_destroy(g_up_tex);
            g_up_w = std::max(g_up_w, s->w);
            g_up_h = std::max(g_up_h, s->h);
            g_up_tex = image_create(VK_FORMAT_B8G8R8A8_UNORM, g_up_w, g_up_h, 1, 1, false, IMG_TEXTURE, "rows from memory");
        }
        upload_guest_rows(g_up_tex, y, w, h, ea, s->pitch, x);
        blit_image(g_up_tex, x, y, x + w, y + h, s->tex, res_px(s->scale, x), res_px(s->scale, y), res_px(s->scale, x + w), res_px(s->scale, y + h), true);
        // The panels come out sharp this way. The small views (Racing Gear's driver, Custom Parts' car) need the shader's own path, see kComposeFs.
        if (g_snap_valid && g_snap_scale == s->scale && x + w <= g_snap_w && y + h <= g_snap_h && rsx::g_gcm.flips - g_snap_flip <= 2)
            res_compose(s, y, y + h, x + w, x + g_part_dx, true, w <= 1024);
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
    if (!(g_tee ? vm::watch2_written_rows(s->addr, s->pitch * s->h, s->pitch, &first, &last) : vm::written_rows(s->addr, s->pitch * s->h, s->pitch, &first, &last))) {
        if (!known) note_memory_rows(s, 0, s->h);
        return;
    }
    last = std::min(last, s->h);
    if (first >= last) return;
    const auto upload = [&](u32 a, u32 b) {
        if (s->scale != 1.0f) upload_scaled(s, a, b, row_px);
        else upload_guest_rows(s->tex, a, row_px, b - a, s->addr + a * s->pitch, s->pitch);
        if (res_is_display(s->addr)) aa_note_rows(s->addr, 0, a, row_px, b - a, rsx::g_gcm.flips, s->gen + 1);
        s->gen++;
        static int logged;
        if (logged++ < 10) LOGI("RSX: surface %08x rows %u-%u uploaded from memory", s->addr, a, b);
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
        u64 h = glr::mem_hash(vm_ptr(s->addr + y * s->pitch), row_px * 4);
        if (h == s->row_hash[y]) {
            y++;
            continue;
        }
        u32 end = y;
        for (; end < last; end++) {
            h = glr::mem_hash(vm_ptr(s->addr + end * s->pitch), row_px * 4);
            if (h == s->row_hash[end]) break;
            s->row_hash[end] = h;
        }
        upload(y, end);
        y = end;
    }
}

void compose_subsurfaces(Surface* s) {
    if (s->depth || !s->pitch) return;
    u32 bpp = surface_bpp(s->fmt, false);
    u64 end = (u64)s->addr + (u64)s->pitch * s->h;
    for (auto it = g_surfaces.upper_bound(s->addr); it != g_surfaces.end() && it->first < end; ++it) {
        Surface& sub = it->second;
        if (sub.depth || sub.pitch != s->pitch || surface_bpp(sub.fmt, false) != bpp || sub.composed_gen == sub.gen) continue;
        u32 off = sub.addr - s->addr, oy = off / s->pitch, ox = (off % s->pitch) / bpp;
        if (ox >= s->w || oy >= s->h) continue;
        u32 w = std::min(sub.w, s->w - ox), h = std::min(sub.h, s->h - oy);
        if (sub.scale == 1.0f && s->scale == 1.0f) image_copy(sub.tex, 0, 0, s->tex, ox, oy, w, h);
        else blit_image(sub.tex, 0, 0, res_px(sub.scale, w), res_px(sub.scale, h), s->tex, res_px(s->scale, ox), res_px(s->scale, oy), res_px(s->scale, ox + w), res_px(s->scale, oy + h), true);
        sub.composed_gen = sub.gen;
        s->gen++;
    }
}

static u32 surface_ea(u32 dma, u32 offset) { return (dma & 0xF) == 1 ? rsx::io_to_ea(offset) : rsx::LOCAL_BASE + offset; }

// ---- anti-aliasing: MSAA for the race's 3D view (see rsx/aa.h; the OpenGL back end does the same) ----------------------
// The 1280x720 frame and its depth buffer are drawn into multisampled images instead of their own. Those get the
// resolved picture (and sample 0 of depth and stencil) whenever anything reads them as a texture or copy source
// (g_before_image_read) and when the targets change. Whenever the frame is bound again after something else, the
// multisampled images are filled from them first (colour and depth; stencil starts cleared).
struct MsFrame {
    Image *color = nullptr, *depth = nullptr;
    u32 samples = 0;
    Image *ctex = nullptr, *ztex = nullptr;  // the images they stand in for
    bool live = false;
    bool dirty = false;
};
static MsFrame g_ms;
static float g_zq_ms = 1.0f;  // occlusion counts: samples per pixel while drawing into them, as a side length
static u32 ms_samples() {
    const int a = aa_setting();
    if ((a != 2 && a != 4 && a != 8) || g_aa_ab_off) return 0;
    static u32 most;
    if (!most) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(g_phys, &p);
        const VkSampleCountFlags f = p.limits.framebufferColorSampleCounts & p.limits.framebufferDepthSampleCounts & p.limits.framebufferStencilSampleCounts;
        most = f & VK_SAMPLE_COUNT_8_BIT ? 8 : f & VK_SAMPLE_COUNT_4_BIT ? 4 : f & VK_SAMPLE_COUNT_2_BIT ? 2 : 1;
        LOGI("anti-aliasing: MSAA %dx asked, %u the most this GPU does", a, most);
    }
    return std::min((u32)a, most);
}
static const char* const kMsFillFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D ctex;\n"
    "layout(set = 1, binding = 14) uniform sampler2D ztex;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() { ivec2 c = ivec2(gl_FragCoord.xy); o = texelFetch(ctex, c, 0); gl_FragDepth = texelFetch(ztex, c, 0).r; }\n";
// The multisampled images into theirs, by a pass that does nothing but resolve.
static void ms_resolve() {
    if (!g_ms.live || !g_ms.dirty) return;
    g_ms.dirty = false;  // (first: the barriers below must not come back here)
    const Targets saved = current_targets();
    end_rendering();
    const VkPipelineStageFlags2 zst = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    const VkAccessFlags2 zacc = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    const VkAccessFlags2 cacc = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    (void)cacc;
    static const bool shader_resolve = true;  // (false: the resolve command, which lost the smoothing on the RX 9070 XT)
    if (!shader_resolve) {  // colour: a resolve command
        image_use(g_ms.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        image_use(g_ms.ctex, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageResolve2 rr{VK_STRUCTURE_TYPE_IMAGE_RESOLVE_2};
        rr.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rr.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        rr.extent = {g_ms.color->w, g_ms.color->h, 1};
        VkResolveImageInfo2 ri2{VK_STRUCTURE_TYPE_RESOLVE_IMAGE_INFO_2};
        ri2.srcImage = g_ms.color->img;
        ri2.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        ri2.dstImage = g_ms.ctex->img;
        ri2.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ri2.regionCount = 1;
        ri2.pRegions = &rr;
        vkCmdResolveImage2(cmd(), &ri2);
    }
    image_use(g_ms.depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, zst, zacc);
    image_use(g_ms.ztex, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, zst, zacc);
    // depth and stencil: a pass that does nothing but resolve them
    VkRenderingAttachmentInfo dep{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    dep.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    dep.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    dep.imageView = image_view(g_ms.depth, kIdentity);
    dep.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    dep.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    dep.resolveImageView = image_view(g_ms.ztex, kIdentity);
    dep.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {g_ms.color->w, g_ms.color->h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 0;
    ri.pDepthAttachment = &dep;
    if (g_ms.depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &dep;
    VkCommandBuffer c = cmd();
    vkCmdBeginRendering(c, &ri);
    vkCmdEndRendering(c);
    if (shader_resolve) {  // colour: the average of the samples, by a shader (see the README: the resolve command gave sample 0's look)
        static const char* fs =
            "#version 450\nlayout(set = 1, binding = 13) uniform sampler2DMS ms;\nlayout(push_constant) uniform P { vec4 n; };\nlayout(location = 0) out vec4 o;\n"
            "void main() { ivec2 c = ivec2(gl_FragCoord.xy); vec4 s = vec4(0.0); int k = int(n.x); for (int i = 0; i < k; i++) s += texelFetch(ms, c, i); o = s / float(k); }\n";
        image_use(g_ms.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        Targets rt;
        rt.color[0] = g_ms.ctex;
        rt.n = 1;
        set_targets(rt);
        g_render_internal = true;
        begin_rendering();
        VkCommandBuffer rc = cmd();
        draw_clear_state(0, 0, g_ms.ctex->w, g_ms.ctex->h, g_ms.ctex->w, g_ms.ctex->h, 0xF, false, 0, 0);
        vkCmdBindPipeline(rc, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, fs, g_ms.ctex->fmt, 1, 0));
        VkDescriptorImageInfo di{nearest_sampler(), image_view(g_ms.color, kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkWriteDescriptorSet dw{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        dw.dstBinding = 13;
        dw.descriptorCount = 1;
        dw.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        dw.pImageInfo = &di;
        vkCmdPushDescriptorSetKHR(rc, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 1, &dw);
        const float pc[8] = {(float)g_ms.samples, 0, 0, 0, 0, 0, 0, 0};
        vkCmdPushConstants(rc, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
        vkCmdDraw(rc, 3, 1, 0, 0);
        end_rendering();
        g_render_internal = false;
    }
    image_written_all(g_ms.ctex);
    image_written_all(g_ms.ztex);
    set_targets(saved);
    draw_state_lost();
}
// Before an image is read: if it is one the multisampled images stand in for, it gets their picture first.
static void ms_before_image_read(Image* im) {
    if (g_ms.live && g_ms.dirty && im && (im == g_ms.ctex || im == g_ms.ztex)) ms_resolve();
}
static void ms_forget(Image* im) {
    if (!g_ms.live || (im != g_ms.ctex && im != g_ms.ztex)) return;
    ms_resolve();
    g_ms.live = false;
    g_ms.ctex = g_ms.ztex = nullptr;
    g_surf_changes++;  // (bind_render_targets' shortcut would bind them again)
}
// Theirs into the multisampled images: a full-screen draw writing colour and depth to every sample.
static void ms_fill() {
    image_use_sampled(g_ms.ctex);
    image_use_sampled(g_ms.ztex);
    Targets t;
    t.color[0] = g_ms.color;
    t.n = 1;
    t.depth = g_ms.depth;
    set_targets(t);
    g_render_internal = true;
    begin_rendering();
    VkCommandBuffer c = cmd();
    draw_clear_state(0, 0, g_ms.color->w, g_ms.color->h, g_ms.color->w, g_ms.color->h, 0xF, true, 0xFF, 0);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, kMsFillFs, g_ms.color->fmt, 1, g_ms.depth->fmt, g_ms.samples));
    VkDescriptorImageInfo ii[2] = {{nearest_sampler(), image_view(g_ms.ctex, kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                   {nearest_sampler(), image_view(g_ms.ztex, kIdentity, VK_IMAGE_ASPECT_DEPTH_BIT), VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL}};
    VkWriteDescriptorSet w[2];
    for (int i = 0; i < 2; i++) {
        w[i] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstBinding = 13 + i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &ii[i];
    }
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 2, w);
    vkCmdDraw(c, 3, 1, 0, 0);
    end_rendering();
    g_render_internal = false;
    draw_state_lost();
}
// The multisampled images for these (made again when the size, a format or the sample count changes).
static bool ms_prepare(Image* ctex, Image* ztex, u32 samples) {
    if (!g_ms.color || g_ms.color->w != ctex->w || g_ms.color->h != ctex->h || g_ms.color->fmt != ctex->fmt || g_ms.depth->fmt != ztex->fmt ||
        g_ms.samples != samples) {
        image_destroy(g_ms.color);
        image_destroy(g_ms.depth);
        g_ms.color = image_create_ms(ctex->fmt, ctex->w, ctex->h, samples, IMG_COLOR_TARGET, "MSAA colour");
        g_ms.depth = image_create_ms(ztex->fmt, ztex->w, ztex->h, samples, IMG_DEPTH_TARGET, "MSAA depth");
        g_ms.samples = samples;
        LOGI("anti-aliasing: MSAA %ux images %ux%u, formats %d and %d (samples %u %u)", samples, ctex->w, ctex->h, (int)ctex->fmt, (int)ztex->fmt, g_ms.color->samples, g_ms.depth->samples);
    }
    g_ms.ctex = ctex;
    g_ms.ztex = ztex;
    return true;
}

// ---- phone dashboard video (core/phone.cpp) --------------------------------------------------------------------
// A picture is scaled into a small image, copied into a host buffer and handed over a frame or two later, once the
// GPU has done it: nothing waits. Source: the rear-view mirror as its pass ends (default), or the whole frame
// (GT6_PHONE_VIDEO_SOURCE=frame, a test source).
struct PhoneShot {
    Alloc mem;
    u64 value = 0;
    u32 w = 0, h = 0;
    bool busy = false;
};
static PhoneShot g_phone_shots[3];
u32 g_phone_vp[4] = {~0u, ~0u, 0, 0};  // the mirror pass's drawn rectangle in guest pixels (vk_draw.cpp fills it)
static Image* g_phone_img;
static void phone_poll() {
    for (PhoneShot& p : g_phone_shots) {
        if (!p.busy || !value_done(p.value)) continue;
        phone_video_submit((const u8*)p.mem.ptr, (int)p.w, (int)p.h, (int)p.w * 4);
        mem_free(p.mem);
        p.busy = false;
    }
}
static void phone_capture(Image* src, u32 x, u32 y, u32 w, u32 h) {
    if (!src || !w || !h) return;
    x = std::min(x, src->w), y = std::min(y, src->h);
    w = std::min(w, src->w - x), h = std::min(h, src->h - y);
    if (w < 8 || h < 8) return;
    PhoneShot* slot = nullptr;
    for (PhoneShot& p : g_phone_shots)
        if (!p.busy) slot = &p;
    if (!slot) return;  // (the GPU is behind: skip this picture)
    const u32 dw = std::min<u32>(w, (u32)phone_video_width()), dh = std::max<u32>(8, (u32)((u64)h * dw / w));
    if (!g_phone_img || g_phone_img->w < dw || g_phone_img->h < dh) {
        image_destroy(g_phone_img);
        g_phone_img = image_create(VK_FORMAT_B8G8R8A8_UNORM, std::max<u32>(dw, 640), std::max<u32>(dh, 160), 1, 1, false, IMG_TEXTURE, "phone video");
    }
    end_rendering();
    blit_image(src, (s32)x, (s32)y, (s32)(x + w), (s32)(y + h), g_phone_img, 0, 0, (s32)dw, (s32)dh, true);
    slot->mem = mem_alloc_buffer(VMEM_READBACK, (u64)dw * dh * 4, 16);
    image_use_transfer_src(g_phone_img);
    VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
    r.bufferOffset = slot->mem.off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {dw, dh, 1};
    VkCopyImageToBufferInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2};
    ci.srcImage = g_phone_img->img;
    ci.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ci.dstBuffer = slot->mem.buffer;
    ci.regionCount = 1;
    ci.pRegions = &r;
    VkCommandBuffer c = cmd();
    vkCmdCopyImageToBuffer2(c, &ci);
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(c, &di);
    slot->value = current_value();
    slot->w = dw, slot->h = dh;
    slot->busy = true;
    phone_video_note_capture();
    static int said;
    if (said++ < 3) LOGI("phone: video picture %ux%u from %ux%u at %u,%u", dw, dh, w, h, x, y);
}
static bool phone_source_frame() {
    static const bool v = [] {
        const char* e = getenv("GT6_PHONE_VIDEO_SOURCE");
        return e && !strcmp(e, "frame");
    }();
    return v;
}

static bool g_clearing_zs;  // do_clear is about to clear depth or stencil
bool bind_render_targets() {
    // The same targets as the last draw, as most draws have: nothing to look up again. (It took about 2 us a draw, 1.5 ms of a laptop's frame.)
    static const u32 kRegs[20] = {0x0208, 0x0200, 0x0204, 0x0220, 0x02B8, 0x0210, 0x0218, 0x0288, 0x028C, 0x020C, 0x021C, 0x0280, 0x0284, 0x0194, 0x018C, 0x01B4, 0x01B8, 0x022C, 0x0198, 0x0214};
    static u32 last_regs[22];
    static Surface* last_color[4];
    static Targets last_t;
    static State last_state;
    static u64 last_epoch, last_changes, bound_count;
    static bool last_valid, last_result;
    u32 now_regs[22];
    for (int i = 0; i < 20; i++) now_regs[i] = reg(kRegs[i]);
    now_regs[20] = reg(0x0A74);
    now_regs[21] = reg(0x0328);
    if (last_valid && !g_clearing_zs && !g_up_clear_mv && last_epoch == g_rt_epoch && last_changes == g_surf_changes && !memcmp(last_regs, now_regs, sizeof(now_regs))) {
        for (int i = 0; i < last_t.n; i++) {
            last_color[i]->bound = ++bound_count;
            last_color[i]->dirty_gpu = true;
            last_color[i]->gen++;
        }
        if (g_ms.live && last_t.color[0] == g_ms.color) g_ms.dirty = true;
        set_targets(last_t);
        g_state.surface_w = last_state.surface_w;
        g_state.surface_h = last_state.surface_h;
        g_state.color_targets = last_state.color_targets;
        g_state.depth_fmt = last_state.depth_fmt;
        g_state.depth_surface = last_state.depth_surface;
        g_state.scale = last_state.scale;
        return last_result;
    }
    last_valid = false;
    u32 fmtreg = reg(0x0208);
    u32 cfmt = fmtreg & 0x1F, zfmt = (fmtreg >> 5) & 7;
    u32 clip_w = reg(0x0200) >> 16, clip_h = reg(0x0204) >> 16;
    u32 clip_x = reg(0x0200) & 0xFFFF, clip_y = reg(0x0204) & 0xFFFF;
    u32 w = clip_x + clip_w, h = clip_y + clip_h;
    if (!w || !h) return false;
    u32 target = reg(0x0220);
    static const u32 off_reg[4] = {0x0210, 0x0218, 0x0288, 0x028C}, pitch_reg[4] = {0x020C, 0x021C, 0x0280, 0x0284}, dma_reg[4] = {0x0194, 0x018C, 0x01B4, 0x01B8};
    int list[4], n = 0;
    switch (target) {
    case 0x01: list[n++] = 0; break;
    case 0x02: list[n++] = 1; break;
    case 0x13: list[n++] = 0; list[n++] = 1; break;
    case 0x17: list[n++] = 0; list[n++] = 1; list[n++] = 2; break;
    case 0x1F: list[n++] = 0; list[n++] = 1; list[n++] = 2; list[n++] = 3; break;
    default: break;
    }
    Targets t;
    const u32 wox = reg(0x02B8) & 0xFFFF, woy = reg(0x02B8) >> 16;
    static u32 last_target[4];
    float pass_scale = 0;  // all the targets of a pass draw at the scale of the first
    // The mirror's pass is ending (its targets are about to change): its picture is complete, so the phone can have it.
    // Only the rectangle its draws covered (the rest of this memory is the glare's), and only a mirror-sized pass (the
    // glare's small passes use the same memory and depth buffer).
    if (g_mirror_pass && last_color[0] && !phone_source_frame() && g_phone_vp[2] > g_phone_vp[0] + 200 && g_phone_vp[3] > g_phone_vp[1] + 40 && phone_video_due()) {
        phone_poll();
        const float sc = last_state.scale > 0 ? last_state.scale : 1.0f;
        phone_capture(last_color[0]->tex, res_px(sc, g_phone_vp[0]), res_px(sc, g_phone_vp[1]), res_px(sc, g_phone_vp[2] - g_phone_vp[0]), res_px(sc, g_phone_vp[3] - g_phone_vp[1]));
    }
    g_phone_vp[0] = g_phone_vp[1] = ~0u, g_phone_vp[2] = g_phone_vp[3] = 0;
    g_mirror_pass = false;
    for (int i = 0; i < n; i++) {
        int k = list[i];
        u32 pitch = reg(pitch_reg[k]);
        u32 ea = surface_ea(reg(dma_reg[k]), reg(off_reg[k])) + woy * pitch + wox * surface_bpp(cfmt, false);
        if (ea != last_target[i]) g_rt_epoch++;
        last_target[i] = ea;
        float scale = pass_scale;
        if (!i) {
            g_target_ea = ea;
            const u32 pass_z = surface_ea(reg(0x0198), reg(0x0214)) + woy * reg(0x022C) + wox * surface_bpp(zfmt, true);
            scale = res_atlas_scale(ea, cfmt, pass_z, w);
            g_mirror_pass = res_is_mirror_pass(ea, cfmt, pass_z, w);
        }
        Surface* s = get_surface(ea, cfmt, false, w, h, pitch, scale);
        pass_scale = s->scale;
        s->bound = ++bound_count;
        last_color[i] = s;
        sync_surface_from_memory(s);
        if (!i) aa_apply_pending(s);  // (the SPUs' picture, before the HUD goes over it)
        s->dirty_gpu = true;
        s->gen++;
        t.color[i] = s->tex;
    }
    t.n = n;
    if (!n) {
        pass_scale = res_depth_only_scale(zfmt);
        if (pass_scale == 1.0f) pass_scale = surface_scale(0, w, h);
    }
    u32 zpitch = reg(0x022C);
    g_state.depth_surface = nullptr;
    bool use_z = zfmt && zpitch >= 64;
    const u32 z_ea = use_z ? surface_ea(reg(0x0198), reg(0x0214)) + woy * zpitch + wox * surface_bpp(zfmt, true) : 0;
    if (use_z && !reg(0x0A74) && !reg(0x0328) && !g_clearing_zs) {
        // GT6 leaves its one depth buffer set during passes of other sizes that do not use it, then samples what the
        // 3D view drew there: a pass at another scale that does not use it must not replace it.
        Surface* cur = find_surface(z_ea);
        if (cur && cur->depth && cur->scale != pass_scale) use_z = false;
    }
    if (use_z) {
        Surface* z = get_surface(z_ea, zfmt, true, w, h, zpitch, pass_scale);
        t.depth = z->tex;
        g_state.depth_surface = z;
    }
    if (upscale_wanted() && n == 1 && t.depth) {
        // The 3D frame: motion vectors drawn along with it.
        const u32 ea0 = surface_ea(reg(dma_reg[list[0]]), reg(off_reg[list[0]])) + woy * reg(pitch_reg[list[0]]) + wox * surface_bpp(cfmt, false);
        Surface* f = find_surface(ea0);
        if (f && res_is_frame(f) && !res_is_display(f->addr)) {
            if (!g_up_mv || g_up_mv->w != f->tex->w || g_up_mv->h != f->tex->h) {
                image_destroy(g_up_mv);
                g_up_mv = image_create(VK_FORMAT_R16G16_SFLOAT, f->tex->w, f->tex->h, 1, 1, false, IMG_COLOR_TARGET, "motion vectors");
                g_up_clear_mv = true;
            }
            if (g_up_clear_mv) {
                end_rendering();
                clear_new_image(g_up_mv, false);
                g_up_clear_mv = false;
            }
            t.mv = g_up_mv;
            g_up_depth = t.depth;
        }
    }
    {  // anti-aliasing: the race's 3D view into the multisampled images (see above)
        g_before_image_read = ms_before_image_read;
        const u32 ns = ms_samples();
        const bool want = ns > 1 && n == 1 && t.depth && zfmt == 2 && w == 1280 && h == 720;
        const bool same = want && g_ms.live && g_ms.ctex == t.color[0] && g_ms.ztex == t.depth && g_ms.samples == ns;
        if (g_ms.live && !same) {
            ms_resolve();
            g_ms.live = false;
        }
        if (want && !same && ms_prepare(t.color[0], t.depth, ns)) {
            ms_fill();
            g_ms.live = true;
        }
        const float zq = g_ms.live ? sqrtf((float)g_ms.samples) : 1.0f;
        if (zq != g_zq_ms) g_zq_ms = zq;  // (the query restarts with the new pass anyway: see g_on_render_begin)
        if (g_ms.live) {
            t.color[0] = g_ms.color;
            t.depth = g_ms.depth;
            g_ms.dirty = true;
        }
    }
    set_targets(t);
    g_state.surface_w = w;
    g_state.surface_h = h;
    g_state.color_targets = n;
    g_state.depth_fmt = use_z ? zfmt : 0;
    g_state.scale = pass_scale;  // (a pass of another scale has other images, so a new query: the count goes by guest pixels)
    last_result = n > 0 || g_state.depth_fmt;
    if (!g_clearing_zs) {
        memcpy(last_regs, now_regs, sizeof(now_regs));
        last_t = t;
        last_state = g_state;
        last_epoch = g_rt_epoch;
        last_changes = g_surf_changes;
        last_valid = true;
    }
    return last_result;
}

static const char* const kClearVs =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 color; float depth; };\n"
    "void main() { gl_Position = vec4(float((gl_VertexIndex & 1) * 4 - 1), float((gl_VertexIndex >> 1) * 4 - 1), depth, 1.0); }\n";
static const char* const kClearFs =
    "#version 450\n"
    "layout(push_constant) uniform P { vec4 color; float depth; };\n"
    "layout(location = 0) out vec4 o0; layout(location = 1) out vec4 o1; layout(location = 2) out vec4 o2; layout(location = 3) out vec4 o3;\n"
    "void main() { o0 = color; o1 = color; o2 = color; o3 = color; }\n";

static void do_clear(u32 mask) {
    g_clearing_zs = (mask & 3) != 0;
    const bool bound = bind_render_targets();
    g_clearing_zs = false;
    if (!bound) return;
    g_clears++;
    const Targets& t = current_targets();
    u32 area_w = ~0u, area_h = ~0u;
    for (int i = 0; i < t.n; i++) {
        area_w = std::min(area_w, t.color[i]->w);
        area_h = std::min(area_h, t.color[i]->h);
    }
    if (t.depth) {
        area_w = std::min(area_w, t.depth->w);
        area_h = std::min(area_h, t.depth->h);
    }
    u32 cx = reg(0x1D98) & 0xFFFF, cw = reg(0x1D98) >> 16, cy = reg(0x1D9C) & 0xFFFF, ch = reg(0x1D9C) >> 16;
    if (!cw || !ch) cx = cy = 0, cw = g_state.surface_w, ch = g_state.surface_h;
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
    {  // in the target's pixels
        const float rs = g_state.scale;
        u32 x1 = std::min<u32>(res_px(rs, cx + cw), area_w), y1 = std::min<u32>(res_px(rs, cy + ch), area_h);
        cx = res_px(rs, cx);
        cy = res_px(rs, cy);
        cw = x1 > cx ? x1 - cx : 0;
        ch = y1 > cy ? y1 - cy : 0;
    }
    if (!cw || !ch) return;
    u32 cc = reg(0x1D90);
    const float col[4] = {((cc >> 16) & 0xFF) / 255.0f, ((cc >> 8) & 0xFF) / 255.0f, (cc & 0xFF) / 255.0f, (cc >> 24) / 255.0f};
    const u32 cbits = (mask >> 4) & 0xF;  // R, G, B, A
    const bool clear_col = cbits && t.n;
    const bool has_z = (mask & 3) && g_state.depth_fmt;
    u32 zs = reg(0x1D8C);
    const float depth = g_state.depth_fmt == 1 ? (zs & 0xFFFF) / 65535.0f : (zs >> 8) / 16777215.0f;
    const bool clear_depth = has_z && (mask & 1);
    const u32 stencil_write = has_z && (mask & 2) && g_state.depth_fmt == 2 ? reg(0x032C) & 0xFF : 0;
    if (!clear_col && !clear_depth && !stencil_write) return;
    if ((!clear_col || cbits == 0xF) && (!stencil_write || stencil_write == 0xFF)) {
        // whole channels and whole stencil: the fast way, which no occlusion count sees
        begin_rendering();
        VkClearAttachment atts[5];
        u32 na = 0;
        if (clear_col)
            for (int i = 0; i < t.n; i++) {
                VkClearAttachment a{};
                a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                a.colorAttachment = (u32)i;
                memcpy(a.clearValue.color.float32, col, sizeof(col));
                atts[na++] = a;
            }
        if (clear_depth || stencil_write) {
            VkClearAttachment a{};
            a.aspectMask = (clear_depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil_write ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            a.clearValue.depthStencil = {depth, zs & 0xFF};
            atts[na++] = a;
        }
        // (true triple screens: the same rectangle in each screen's third of a three-wide frame)
        const u32 slots = triple_slots(t), slot_w = res_px(g_state.scale, g_state.surface_w);
        VkClearRect rects[3];
        for (u32 i = 0; i < slots; i++) rects[i] = VkClearRect{{{(s32)(cx + i * slot_w), (s32)cy}, {cw, ch}}, 0, 1};
        const u32 wx1 = cx + (slots - 1) * slot_w + cw;
        for (int i = 0; i < t.n && clear_col; i++) image_written(t.color[i], (s32)cx, (s32)cy, (s32)wx1, (s32)(cy + ch));
        if (t.depth && (clear_depth || stencil_write)) image_written(t.depth, (s32)cx, (s32)cy, (s32)wx1, (s32)(cy + ch));
        vkCmdClearAttachments(cmd(), na, atts, slots, rects);
    } else {
        // part of the channels: a draw, which writes through the masks as the RSX's clear does
        if (t.mv) {  // (its pipeline has no motion vectors; the next draw brings them back)
            Targets plain = t;
            plain.mv = nullptr;
            set_targets(plain);
        }
        end_rendering();
        g_render_internal = true;
        begin_rendering();
        VkCommandBuffer c = cmd();
        const u32 slots = triple_slots(t), slot_w = res_px(g_state.scale, g_state.surface_w);  // (true triple screens: each third)
        for (u32 i = 0; i < slots; i++) {
            draw_clear_state(cx + i * slot_w, cy, cw, ch, slot_w * slots, res_px(g_state.scale, g_state.surface_h), clear_col ? cbits : 0, clear_depth, stencil_write, zs & 0xFF);
            vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              internal_pipeline(kClearVs, kClearFs, t.n ? (u32)t.color[0]->fmt : 0, (u32)t.n, t.depth ? (u32)t.depth->fmt : 0));
            struct {
                float color[4];
                float depth;
            } pc;
            memcpy(pc.color, col, sizeof(col));
            pc.depth = depth;
            vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
            vkCmdDraw(c, 3, 1, 0, 0);
        }
        end_rendering();
        g_render_internal = false;
        draw_state_lost();
    }
    if (has_z && g_state.depth_surface) g_state.depth_surface->gen++;
}

static void write_back_rows(Surface* s, u32 first, u32 last);

static void nv0039_transfer() {
    u32 base = 0x2000;
    u32 in = reg(base + 0x30C), out = reg(base + 0x310);
    s32 pin = (s32)reg(base + 0x314), pout = (s32)reg(base + 0x318);
    u32 len = reg(base + 0x31C), lines = reg(base + 0x320);
    u32 dma_in = reg(base + 0x184), dma_out = reg(base + 0x188);
    u32 src = surface_ea(dma_in, in), dst = surface_ea(dma_out, out);
    if (!src || !dst) return;
    complete_readbacks();
    flush_commands();
    // A copy out of a render target reads what was drawn, which so far only the GPU holds.
    {
        u32 ox = 0, oy = 0;
        Surface* s = find_surface_at(src, &ox, &oy);
        if (s && !s->depth && s->dirty_gpu && surface_bpp(s->fmt, false) == 4 && s->pitch >= 4 && lines) {
            u32 last = (src + (lines - 1) * (u32)std::abs(pin) + len - 1 - s->addr) / s->pitch + 1;
            write_back_rows(s, oy, std::min(last, s->h));
        }
    }
    if (!g_tee)  // (side by side, OpenGL has done it)
        for (u32 y = 0; y < lines; y++) memmove(vm_ptr(dst + y * pout), vm_ptr(src + y * pin), len);
    invalidate_range(dst, (lines ? (lines - 1) * (u32)std::abs(pout) : 0) + len);
}

void invalidate_range(u32 addr, u32 size) { texture_invalidate(addr, size); }

// ---- copies into main memory ---------------------------------------------------------------------------------
// Each lands in guest memory when completed: at the next point the CPU/SPUs could look.
struct Readback {
    Alloc mem;
    u64 value;
    u32 dst_ea, dst_pitch, dx0, dy0, w, h;
    bool forget;  // the result is also the surface's contents: memory is not "written" for it
    bool glare;   // the glare image, for the SPUs (see bloom_copy)
};
static std::vector<Readback> g_readbacks;
// GT6_RENDERER=both: what this back end would have written, compared with what OpenGL did write
static u64 g_tee_rb, g_tee_rb_bad, g_tee_rb_bad_px;
static int g_tee_rb_maxdiff;
static void tee_compare_readback(const Readback& rb, const u32* px) {
    g_tee_rb++;
    u64 bad = 0;
    int maxd = 0;
    u32 fx = 0, fy = 0, a = 0, b = 0;
    for (u32 y = 0; y < rb.h; y++) {
        const u32* gl = (const u32*)vm_ptr(rb.dst_ea + (rb.dy0 + y) * rb.dst_pitch + rb.dx0 * 4);
        const u32* in = px + (size_t)y * rb.w;
        for (u32 x = 0; x < rb.w; x++) {
            const u32 v = __builtin_bswap32(in[x]);
            if (v == gl[x]) continue;
            if (!bad) fx = x, fy = y, a = v, b = gl[x];
            bad++;
            for (int k = 0; k < 4; k++) maxd = std::max(maxd, std::abs((int)((v >> (8 * k)) & 255) - (int)((gl[x] >> (8 * k)) & 255)));
        }
    }
    if (bad) {
        g_tee_rb_bad++;
        g_tee_rb_bad_px += bad;
        g_tee_rb_maxdiff = std::max(g_tee_rb_maxdiff, maxd);
        static int logged;
        if (logged++ < 40)
            LOGW("tee: copy to %08x %ux%u: %llu pixels differ, largest %d; first at %u,%u: vulkan %08x gl %08x", rb.dst_ea, rb.w, rb.h, (unsigned long long)bad, maxd, fx, fy, a, b);
    }
}

static void copy_to_readback(Image* src, u32 x, u32 y, u32 w, u32 h, Readback* rb) {
    rb->mem = mem_alloc_buffer(VMEM_READBACK, (u64)w * h * 4, 16);
    image_use_transfer_src(src);
    VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
    r.bufferOffset = rb->mem.off;
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageOffset = {(s32)x, (s32)y, 0};
    r.imageExtent = {w, h, 1};
    VkCopyImageToBufferInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2};
    ci.srcImage = src->img;
    ci.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ci.dstBuffer = rb->mem.buffer;
    ci.regionCount = 1;
    ci.pRegions = &r;
    VkCommandBuffer c = cmd();
    vkCmdCopyImageToBuffer2(c, &ci);
    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &mb;
    vkCmdPipelineBarrier2(c, &di);
    rb->value = current_value();
}

// Rows [first, last) of a 32-bit colour surface, from the GPU into guest memory ([A R G B] texels).
static void write_back_rows(Surface* s, u32 first, u32 last) {
    u32 row_px = std::min(s->w, s->pitch / 4);
    if (first >= last || !vm::is_committed(s->addr + first * s->pitch, (last - first) * s->pitch)) return;
    Image* src = s->tex;
    if (s->scale != 1.0f) {  // memory has the guest's size: scaled down first
        static Image* down;
        if (!down || down->w < row_px || down->h < last) {
            const u32 dw = down ? std::max(down->w, row_px) : row_px, dh = down ? std::max(down->h, last) : last;
            image_destroy(down);
            down = image_create(VK_FORMAT_B8G8R8A8_UNORM, dw, dh, 1, 1, false, IMG_TEXTURE, "rows for memory");
        }
        blit_image(s->tex, 0, res_px(s->scale, first), res_px(s->scale, row_px), res_px(s->scale, last), down, 0, first, row_px, last, true);
        src = down;
    }
    Readback rb{};
    copy_to_readback(src, 0, first, row_px, last - first, &rb);
    submit();
    wait_value(rb.value);
    if (!g_tee) {  // (side by side, OpenGL has written them)
        for (u32 y = first; y < last; y++) {
            u32* out = (u32*)vm_ptr(s->addr + y * s->pitch);
            const u32* in = (const u32*)rb.mem.ptr + (size_t)(y - first) * row_px;
            for (u32 x = 0; x < row_px; x++) out[x] = __builtin_bswap32(in[x]);
        }
        vm::forget_writes(s->addr + first * s->pitch, (last - first) * s->pitch);
    } else {
        vm::watch2_forget(s->addr + first * s->pitch, (last - first) * s->pitch);
    }
    mem_free(rb.mem);
    if (s->row_hash.size() == s->h) note_memory_rows(s, first, last);
}

void complete_readbacks() {
    if (g_readbacks.empty()) return;
    if (g_readbacks.back().value > submitted_value()) submit();
    for (Readback& rb : g_readbacks) {
        wait_value(rb.value);
        const u32* px = (const u32*)rb.mem.ptr;
        const bool mapped = vm::is_committed(rb.dst_ea + rb.dy0 * rb.dst_pitch + rb.dx0 * 4, (rb.h - 1) * rb.dst_pitch + rb.w * 4);
        if (g_tee) {
            if (mapped) tee_compare_readback(rb, px);
            mem_free(rb.mem);
            continue;
        }
        if (mapped)
            for (u32 y = 0; y < rb.h; y++) {
                u32* out = (u32*)vm_ptr(rb.dst_ea + (rb.dy0 + y) * rb.dst_pitch + rb.dx0 * 4);
                const u32* in = px + (size_t)y * rb.w;
                for (u32 x = 0; x < rb.w; x++) out[x] = __builtin_bswap32(in[x]);
                if (rb.glare && bloom_strength() != 1.0f) bloom_copy(out, rb.w, bloom_strength());
            }
        mem_free(rb.mem);
        if (rb.forget) {
            vm::forget_writes(rb.dst_ea + rb.dy0 * rb.dst_pitch, rb.h * rb.dst_pitch);
            Surface* d = find_surface(rb.dst_ea);
            if (d && d->row_hash.size() == d->h) note_memory_rows(d, rb.dy0, std::min(rb.dy0 + rb.h, d->h));
        } else invalidate_range(rb.dst_ea + rb.dy0 * rb.dst_pitch, rb.h * rb.dst_pitch);
    }
    g_readbacks.clear();
}

bool readback_overlaps(u32 ea, u32 size) {
    for (const Readback& rb : g_readbacks) {
        const u64 lo = (u64)rb.dst_ea + (u64)rb.dy0 * rb.dst_pitch, hi = lo + (u64)rb.h * rb.dst_pitch;
        if (lo < (u64)ea + size && ea < hi) return true;
    }
    return false;
}

// Vulkan wants blit rectangles inside the images. GL's blit writes nothing where the source rectangle lies outside
// its image: both rectangles are cut in proportion.
void blit_image(Image* src, s32 sx0, s32 sy0, s32 sx1, s32 sy1, Image* dst, s32 dx0, s32 dy0, s32 dx1, s32 dy1, bool linear, u32 dst_mip, u32 dst_layer) {
    const double kx = (double)(dx1 - dx0) / (sx1 - sx0), ky = (double)(dy1 - dy0) / (sy1 - sy0);
    if (sx0 < 0) dx0 += (s32)std::ceil(-sx0 * kx), sx0 = 0;
    if (sy0 < 0) dy0 += (s32)std::ceil(-sy0 * ky), sy0 = 0;
    if (sx1 > (s32)src->w) dx1 -= (s32)std::ceil((sx1 - (s32)src->w) * kx), sx1 = (s32)src->w;
    if (sy1 > (s32)src->h) dy1 -= (s32)std::ceil((sy1 - (s32)src->h) * ky), sy1 = (s32)src->h;
    if (sx0 >= sx1 || sy0 >= sy1 || dx0 >= dx1 || dy0 >= dy1) return;
    image_use_transfer_src(src);
    image_use_transfer_dst(dst);
    VkImageBlit2 r{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
    r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.srcOffsets[0] = {sx0, sy0, 0};
    r.srcOffsets[1] = {sx1, sy1, 1};
    r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst_mip, dst_layer, 1};
    r.dstOffsets[0] = {dx0, dy0, 0};
    r.dstOffsets[1] = {dx1, dy1, 1};
    VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
    bi.srcImage = src->img;
    bi.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    bi.dstImage = dst->img;
    bi.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    bi.regionCount = 1;
    bi.pRegions = &r;
    bi.filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
    vkCmdBlitImage2(cmd(), &bi);
}

// NV3089 scaled image (subchannel 6), see gl_renderer.cpp.
static void scaled_image() {
    u32 in_fmt = reg(0xC404), in_size = reg(0xC400), in_pt = reg(0xC40C);
    u32 out = reg(0xC310), out_size = reg(0xC314), clip = reg(0xC308), clip_size = reg(0xC30C);
    double sx = (s32)reg(0xC318) / 1048576.0, sy = (s32)reg(0xC31C) / 1048576.0;
    u32 in_w = in_size & 0xFFFF, in_h = in_size >> 16, in_pitch = in_fmt & 0xFFFF;
    bool corner = ((in_fmt >> 16) & 0xFF) == 2, linear = (in_fmt >> 24) == 1;
    u32 src_fmt = reg(0xC300), op = reg(0xC304), dst_fmt = reg(0x6300);
    static int warned;
    if ((src_fmt != 3 && src_fmt != 4) || (dst_fmt != 0x0A && dst_fmt != 0x0B) || (op != 3 && op != 0) || reg(0xC198) != 0x313371C3) {
        if (warned++ < 8) LOGW("RSX: NV3089 copy not supported (src fmt %u, dst fmt %u, op %u, surface %08x)", src_fmt, dst_fmt, op, reg(0xC198));
        return;
    }
    s32 dx0 = std::max(out & 0xFFFF, clip & 0xFFFF), dy0 = std::max(out >> 16, clip >> 16);
    s32 dx1 = std::min((out & 0xFFFF) + (out_size & 0xFFFF), (clip & 0xFFFF) + (clip_size & 0xFFFF));
    s32 dy1 = std::min((out >> 16) + (out_size >> 16), (clip >> 16) + (clip_size >> 16));
    if (dx0 >= dx1 || dy0 >= dy1 || !in_w || !in_h) return;
    double u0 = (in_pt & 0xFFFF) / 16.0, v0 = (in_pt >> 16) / 16.0;
    double half_x = corner ? 0.5 * sx : 0, half_y = corner ? 0.5 * sy : 0;
    double fx0 = u0 + (dx0 - (s32)(out & 0xFFFF)) * sx - half_x, fy0 = v0 + (dy0 - (s32)(out >> 16)) * sy - half_y;
    double fx1 = fx0 + (dx1 - dx0) * sx, fy1 = fy0 + (dy1 - dy0) * sy;
    auto rnd = [](double v) { return (s32)std::floor(v + 0.5); };
    s32 sx0 = rnd(fx0), sy0 = rnd(fy0), sx1 = rnd(fx1), sy1 = rnd(fy1);

    u32 src_ea = surface_ea(reg(0xC184), reg(0xC408));
    Image* src_tex = nullptr;
    u32 ox = 0, oy = 0;
    Surface* s = find_surface_at(src_ea, &ox, &oy);
    if (s && surface_bpp(s->fmt, false) == 4) {
        sync_surface_from_memory(s, true);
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
        complete_readbacks();
        src_tex = image_create(VK_FORMAT_B8G8R8A8_UNORM, in_w, sy1 - sy0, 1, 1, false, IMG_TEXTURE, "copy source");
        upload_guest_rows(src_tex, 0, in_w, sy1 - sy0, src_ea + sy0 * in_pitch, in_pitch);
        image_destroy(src_tex);  // (when this copy has run)
        sy1 -= sy0;
        sy0 = 0;
    }
    const float ss = s ? s->scale : 1.0f;  // source pixels per guest pixel
    u32 dst_ea = surface_ea(reg(0x6188), reg(0x630C)), dst_pitch = reg(0x6304) >> 16;
    if (!dst_ea) return;
    Surface* d = find_surface(dst_ea);
    if (!d && dst_ea < rsx::LOCAL_BASE && dst_pitch) {
        // Into main memory, for the CPU or SPUs (GT6's SPUs post-process the 3D frame there).
        static Image* scratch;
        u32 w = dx1 - dx0, h = dy1 - dy0;
        Readback rb{};
        rb.dst_ea = dst_ea;
        rb.dst_pitch = dst_pitch;
        rb.dx0 = dx0;
        rb.dy0 = dy0;
        rb.w = w;
        rb.h = h;
        rb.glare = s && s->addr == RES_ATLAS && s->fmt == 8 && w == 480 && h == 270 && sx0 == 0 && sy0 == 0;
        if (s && sy0 == 0 && res_is_frame(s)) {
            note_frame_copy(s, sx0, w, h, dx0);
            aa_note_frame_readback(rsx::g_gcm.flips);
            if (sx0 == 0) triple_side_snapshot(s);  // (true triple screens: the side views, as the SPUs get the centre)
        }
        if (s && (s->scale != 1.0f || upscale_on()) && sx0 == 0 && sy0 == 0) {
            if (res_is_frame(s)) res_snapshot(s, !g_part_w);
            else if (s->addr == RES_ATLAS && s->fmt == 8 && w == 480 && h == 270 && g_settings.res_scale != 1.0f) res_glare_snapshot(s, w, h);
        }
        const bool one_to_one = ss == 1.0f && (u32)(sx1 - sx0) == w && (u32)(sy1 - sy0) == h && sx0 >= 0 && sy0 >= 0 && (u32)sx1 <= src_tex->w && (u32)sy1 <= src_tex->h;
        if (one_to_one && src_tex->fmt == VK_FORMAT_B8G8R8A8_UNORM) {
            copy_to_readback(src_tex, sx0, sy0, w, h, &rb);  // (the same texels a filter would give at their centres)
        } else {
            if (!scratch || scratch->w < w || scratch->h < h) {
                u32 sw = scratch ? std::max(scratch->w, w) : w, sh = scratch ? std::max(scratch->h, h) : h;
                image_destroy(scratch);
                scratch = image_create(VK_FORMAT_B8G8R8A8_UNORM, sw, sh, 1, 1, false, IMG_TEXTURE, "copy scratch");
            }
            // (scaled down, the SPUs always get a filtered picture)
            blit_image(src_tex, res_px(ss, sx0), res_px(ss, sy0), res_px(ss, sx1), res_px(ss, sy1), scratch, 0, 0, w, h, linear || ss != 1.0f);
            copy_to_readback(scratch, 0, 0, w, h, &rb);
        }
        g_readbacks.push_back(rb);
        rsx::g_gcm.readback_us = host_time_us();
        static int logged_mem;
        if (logged_mem++ < 8)
            LOGI("RSX: NV3089 %08x (%d,%d)-(%d,%d) -> memory %08x (%d,%d)-(%d,%d) (src fmt %u, dst fmt %u, op %u)", src_ea, sx0, sy0, sx1, sy1, dst_ea, dx0, dy0, dx1, dy1, src_fmt, dst_fmt, op);
        return;
    }
    u32 fmt = d && !d->depth && surface_bpp(d->fmt, false) == 4 ? d->fmt : 8;
    d = get_surface(dst_ea, fmt, false, dx1, dy1, dst_pitch);
    if (d->tex == src_tex) {  // within one image: through a copy
        Image* tmp = image_create(src_tex->fmt, src_tex->w, src_tex->h, 1, 1, false, IMG_TEXTURE, "copy source");
        image_copy(src_tex, 0, 0, tmp, 0, 0, src_tex->w, src_tex->h);
        image_destroy(tmp);
        src_tex = tmp;
    }
    blit_image(src_tex, res_px(ss, sx0), res_px(ss, sy0), res_px(ss, sx1), res_px(ss, sy1), d->tex, res_px(d->scale, dx0), res_px(d->scale, dy0), res_px(d->scale, dx1), res_px(d->scale, dy1), linear || ss != d->scale);
    if ((u32)(dx1 - dx0) * (u32)(dy1 - dy0) <= 4096 && dst_pitch && d->scale == 1.0f && d->tex->fmt == VK_FORMAT_B8G8R8A8_UNORM) {
        // small results (GT6's luminance reductions) are also put in memory, where the CPU/SPUs read them
        Readback rb{};
        rb.dst_ea = dst_ea;
        rb.dst_pitch = dst_pitch;
        rb.dx0 = dx0;
        rb.dy0 = dy0;
        rb.w = dx1 - dx0;
        rb.h = dy1 - dy0;
        rb.forget = true;
        copy_to_readback(d->tex, dx0, dy0, rb.w, rb.h, &rb);
        g_readbacks.push_back(rb);
    }
    d->dirty_gpu = true;
    d->gen++;
    static int logged;
    if (logged++ < 8) LOGI("RSX: NV3089 %08x (%d,%d)-(%d,%d) -> %08x (%d,%d)-(%d,%d)", src_ea, sx0, sy0, sx1, sy1, dst_ea, dx0, dy0, dx1, dy1);
}

// ---- occlusion counting ---------------------------------------------------------------------------------------
// While counting is on, passes run inside queries; a query can only live inside one pass, so each pass is one
// or more of them. A report waits for the queries before it, without holding up the FIFO.
static constexpr u32 kQueries = 16384;
static VkQueryPool g_qpool;
static std::vector<u32> g_zq_free;
struct DoneQuery {
    u32 slot;
    u64 value;
    float scale;  // the internal-resolution scale it ran at
};
static u32 g_zq_active = ~0u;
static float g_zq_scale = 1.0f;
static std::deque<DoneQuery> g_zq_done;
static u64 g_zq_count;
static u64 g_zq_ended, g_zq_summed;
static bool g_zq_on;
struct ZReport {
    u32 ea;
    u64 ts, upto;
    bool fixed = false;
    u32 value = 0;
};
static std::deque<ZReport> g_zq_reports;
static bool g_zq_drawn;
static u64 g_zq_last_flush;

static bool zq_sum_to(u64 upto, bool wait);
static void fv_count_all();

static void zq_begin() {
    g_zq_drawn = false;
    g_zq_scale = g_state.scale * g_zq_ms;
    if (g_zq_free.empty()) {  // (every slot waiting: can only be many reports behind)
        fv_count_all();
        zq_sum_to(g_zq_ended, true);
    }
    g_zq_active = g_zq_free.back();
    g_zq_free.pop_back();
    vkResetQueryPool(g_dev, g_qpool, g_zq_active, 1);
    vkCmdBeginQuery(cmd(), g_qpool, g_zq_active, VK_QUERY_CONTROL_PRECISE_BIT);
}
static void zq_end() {
    if (g_zq_active == ~0u) return;
    vkCmdEndQuery(cmd(), g_qpool, g_zq_active);
    g_zq_done.push_back({g_zq_active, current_value(), g_zq_scale});
    g_zq_ended++;
    g_zq_active = ~0u;
}

static void zq_on_pass_begin() {
    if (g_zq_on) zq_begin();
}
static void zq_on_pass_end() { zq_end(); }

static bool zq_sum_to(u64 upto, bool wait) {
    while (g_zq_summed < upto) {
        const DoneQuery q = g_zq_done.front();
        if (q.value > submitted_value()) {
            if (!wait) return false;
            submit();
        }
        if (wait) wait_value(q.value);
        else if (!value_done(q.value)) return false;
        u64 v = 0;
        vkGetQueryPoolResults(g_dev, g_qpool, q.slot, 1, sizeof(v), &v, sizeof(v), VK_QUERY_RESULT_64_BIT);
        // (the game compares these with pixel counts at its own resolution: GT6's sun glare)
        g_zq_count += q.scale == 1.0f ? v : (u64)(v / (q.scale * q.scale) + 0.5f);
        g_zq_free.push_back(q.slot);
        g_zq_done.pop_front();
        g_zq_summed++;
    }
    return true;
}

static void zq_write_reports(bool wait) {
    while (!g_zq_reports.empty()) {
        const ZReport& r = g_zq_reports.front();
        if (!zq_sum_to(r.upto, wait)) return;
        u32 v = r.fixed ? r.value : (u32)std::min<u64>(g_zq_count, 0xFFFFFFFFu);
        if (g_tee) {  // (OpenGL has landed it: every path here first completes the OpenGL side)
            if (!r.fixed) {
                // the counts add up from one report to the next: what each object added is what matters
                static u64 same, diff;
                static u32 last_v, last_g;
                static s64 worst;
                const u32 gl = vm_r32(r.ea + 8);
                const s64 dv = (s64)v - last_v, dg = (s64)gl - last_g;
                last_v = v;
                last_g = gl;
                if (dv == dg) {
                    same++;
                } else {
                    worst = std::max<s64>(worst, std::llabs(dv - dg));
                    if (diff++ < 30) LOGW("tee: report %08x added: vulkan %lld, gl %lld (%llu matched so far)", r.ea, (long long)dv, (long long)dg, (unsigned long long)same);
                }
                if (((same + diff) & 0xFFF) == 0) LOGI("tee: reports %llu same, %llu different, largest difference %lld samples", (unsigned long long)same, (unsigned long long)diff, (long long)worst);
            }
        } else {
            rsx::land_report(r.ea, r.ts, v);
        }
        g_zq_reports.pop_front();
    }
}

// ---- visibility counts at once (the fast_visibility option) -------------------------------------------------------
// GT6 asks for a pixel count after every object it draws (about 55 a frame, each followed by the same count written
// to the SPURS doorbell), and its SPU jobs wait for each answer before they write the next commands. Every answer is
// a trip to the GPU and back, one after another through the frame, and in busy scenes that is what a frame waits for.
// With the option on, a count asked for after an object (a stretch of draws of which at least one has the depth test
// and depth writes on; a car's glass and decals come without) lands the moment it is asked for, as "visible": the
// running total plus kFvVisible. What was really hidden is still hidden by the depth test when the game goes on to
// draw it. A count after draws that write no depth at all (GT6's glare tests are such) is the GPU's own, as before,
// and the reports behind it wait for it, so everything still lands in the order it was asked for. The GPU goes on counting everything: a real count is how far its running total moved
// across the stretch. With the option off none of this runs.
static constexpr u32 kFvVisible = 65536;
struct FvReport {
    u32 ea;
    u64 ts, upto;  // (upto: the queries that make up the GPU's running total at this report)
    u8 kind;       // 0: `add` at once; 1: what the GPU counted; 2: a fixed value (`add`), not a count
    u32 add;
    bool landed = false, counted = false;
    u64 real = 0;  // what the GPU counted for the stretch
};
static std::deque<FvReport> g_fv;
static u64 g_fv_told, g_fv_real;    // the running total the game has been given; the GPU's at the last report counted
static bool g_fv_drawn, g_fv_hard;  // since the last report: something was counted; some of it with the depth test and depth writes on
static u64 g_fv_stat[3];            // reports answered at once, with the GPU's count, with nothing drawn

// 0: off (reports go the way they always did). 1: on. 2: through this code with every count the GPU's own.
// GT6_FV_AB=<seconds>,<seconds>,... goes from 0 to 2 to 1 and round again at those times, for the same paused picture
// all three ways in one run (a test aid: going back from 1 hands the game a running total that starts again).
static int fv_mode_now() {
    static const std::vector<u64> ab = [] {
        std::vector<u64> t;
        if (const char* e = getenv("GT6_FV_AB"))
            for (const char* p = e; *p;) {
                t.push_back((u64)(atof(p) * 1e6));
                while (*p && *p != ',') p++;
                if (*p) p++;
            }
        return t;
    }();
    static const bool env = getenv("GT6_FAST_VISIBILITY") != nullptr;
    const bool on = g_settings.fast_visibility || env;  // (can change while the game runs: fv_mode carries the totals over)
    if (g_tee) return 0;
    if (ab.empty()) return on ? 1 : 0;
    static size_t passed;
    const u64 now = host_time_us();
    while (passed < ab.size() && now >= ab[passed]) passed++;
    static const int turn[3] = {0, 2, 1};
    return turn[passed % 3];
}

// The GPU's counts for the reports in order, as far as it has them (waiting for it as far as `need` reports in).
static void fv_count(size_t need) {
    for (size_t i = 0; i < g_fv.size(); i++) {
        FvReport& r = g_fv[i];
        if (r.kind == 2 || r.counted) continue;
        if (!zq_sum_to(r.upto, i < need)) break;
        r.real = g_zq_count >= g_fv_real ? g_zq_count - g_fv_real : g_zq_count;
        g_fv_real = g_zq_count;
        r.counted = true;
    }
}
static void fv_count_all() { fv_count(g_fv.size()); }
// The reports that can land, in order; `wait`: every one of them, the GPU's own counts waited for.
static void fv_land(bool wait) {
    size_t need = 0;
    if (wait)
        for (size_t i = 0; i < g_fv.size(); i++)
            if (!g_fv[i].landed && g_fv[i].kind == 1) need = i + 1;
    fv_count(need);
    for (FvReport& r : g_fv) {
        if (r.landed) continue;
        if (r.kind == 1 && !r.counted) break;
        if (r.kind != 2) g_fv_told += r.kind == 1 ? r.real : r.add;
        rsx::land_report(r.ea, r.ts, r.kind == 2 ? r.add : (u32)std::min<u64>(g_fv_told, 0xFFFFFFFFu));
        r.landed = true;
    }
    while (!g_fv.empty() && g_fv.front().landed && (g_fv.front().kind == 2 || g_fv.front().counted)) g_fv.pop_front();
}
// The mode to go by; on a change, everything asked for the old way lands first and the totals carry over.
static int fv_mode() {
    static int last;
    const int m = fv_mode_now();
    if (m == last) return m;
    if (last) {
        fv_count_all();
        fv_land(true);
    } else {
        zq_write_reports(true);
    }
    g_fv_told = g_fv_real = g_zq_count;
    g_fv_drawn = g_fv_hard = false;
    if (last || m != 1 || getenv("GT6_FV_AB")) LOGI("visibility counts: %s from here on", m == 1 ? "at once" : m == 2 ? "the GPU's own, through the new code" : "the GPU's own, as always");
    last = m;
    return m;
}
static void fv_report(u32 ea, u64 ts, int mode) {
    FvReport r{ea, ts, 0, 0, 0};
    if (g_fv_drawn) {
        const bool running = g_zq_active != ~0u;
        zq_end();
        if (running && g_zq_on) zq_begin();
        r.kind = mode == 2 || !g_fv_hard ? 1 : 0;
        r.add = kFvVisible;
        g_fv_stat[r.kind]++;
    } else {
        g_fv_stat[2]++;
    }
    r.upto = g_zq_ended;
    g_fv_drawn = g_fv_hard = false;
    g_fv.push_back(r);
    fv_land(false);
}
static void fv_stats_line() {
    static const bool stats = getenv("GT6_FPS") != nullptr;
    static u64 last;
    if (!stats || host_time_us() - last < 5000000) return;
    last = host_time_us();
    LOGI("visibility counts in 5 s: %llu answered at once, %llu with the GPU's count, %llu with nothing drawn; %zu waiting", (unsigned long long)g_fv_stat[0],
         (unsigned long long)g_fv_stat[1], (unsigned long long)g_fv_stat[2], g_fv.size());
    g_fv_stat[0] = g_fv_stat[1] = g_fv_stat[2] = 0;
}

void count_draw() {
    g_draws++;
    g_zq_drawn = true;
    if (g_zq_active != ~0u) {  // (for fv_report: what the count that is running has seen)
        g_fv_drawn = true;
        if (reg(0x0A70) && reg(0x0A74)) g_fv_hard = true;  // SET_DEPTH_MASK, SET_DEPTH_TEST_ENABLE
    }
}

void zq_pause(bool) {}

static bool g_started;

static void present_frame(u32 id);

}  // namespace vkr

using namespace vkr;

// ---- entry points -------------------------------------------------------------------------------------------
bool vk_renderer_start() {
    if (g_started) return g_ready;
    g_started = true;
    if (!core_init()) return false;
    shaders_init();
    draw_init();
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_OCCLUSION;
    qi.queryCount = kQueries;
    if (vkCreateQueryPool(g_dev, &qi, nullptr, &g_qpool) != VK_SUCCESS) return false;
    vkResetQueryPool(g_dev, g_qpool, 0, kQueries);
    for (u32 i = 0; i < kQueries; i++) g_zq_free.push_back(i);
    g_on_render_begin = zq_on_pass_begin;
    g_on_render_end = zq_on_pass_end;
    g_ready = true;
    return true;
}

void vk_renderer_scaled_image() { scaled_image(); }
void vk_renderer_debug_stats() {
    if (g_ready) draw_debug_stats();
}

bool vk_renderer_method(u32 reg_, u32 arg) {
    switch (reg_) {
    case 0x1D94:
        do_clear(arg);
        return true;
    case 0x2000 + 0x328:
        nv0039_transfer();
        return true;
    default:
        return draw_method(reg_, arg);
    }
}

void vk_renderer_sync() {
    if (!g_ready) return;
    complete_readbacks();
    flush_commands();
}

void vk_renderer_zpass_enable(bool on) {
    if (!g_ready || on == g_zq_on) return;
    g_zq_on = on;
    if (in_rendering() && !g_render_internal) {
        if (on) zq_begin();
        else zq_end();
    }
}

void vk_renderer_zpass_clear() {
    if (!g_ready) return;
    bool active = g_zq_active != ~0u;
    zq_end();
    zq_write_reports(true);
    if (fv_mode()) {  // (everything asked for so far lands with the old total)
        fv_count_all();
        fv_land(true);
        g_fv_told = g_fv_real = 0;
        g_fv_drawn = g_fv_hard = false;
    }
    // results not needed, but they must have finished before their slots are used again
    if (!g_zq_done.empty()) zq_sum_to(g_zq_ended, true);
    g_zq_summed = g_zq_ended;
    g_zq_count = 0;
    if (active && g_zq_on && in_rendering()) zq_begin();
}

void vk_renderer_zpass_report(u32 ea, u64 timestamp) {
    if (!g_ready) {
        rsx::land_report(ea, timestamp, 0);
        return;
    }
    static const bool async = getenv("GT6_ZPASS_SYNC") == nullptr;
    if (const int mode = fv_mode()) {
        fv_report(ea, timestamp, mode);
        return;
    }
    if (!g_zq_drawn && g_zq_done.empty() && g_zq_reports.empty() && !g_tee) {
        rsx::land_report(ea, timestamp, (u32)std::min<u64>(g_zq_count, 0xFFFFFFFFu));
        return;
    }
    const bool running = g_zq_active != ~0u;
    zq_end();
    g_zq_reports.push_back({ea, timestamp, g_zq_ended});
    if (running && g_zq_on) zq_begin();
    if (!g_tee) zq_write_reports(!async);  // (side by side, only where OpenGL has landed everything)
}

void vk_renderer_fixed_report(u32 ea, u64 timestamp, u32 value) {
    if (g_tee) return;
    if (fv_mode()) {
        g_fv.push_back({ea, timestamp, g_zq_ended, 2, value});
        fv_land(false);
        return;
    }
    if (g_zq_reports.empty()) rsx::land_report(ea, timestamp, value);
    else g_zq_reports.push_back({ea, timestamp, g_zq_ended, true, value});
}

void vk_renderer_complete_reports() {
    if (!g_ready) return;
    if (!g_fv.empty()) fv_land(true);
    zq_write_reports(true);
}

void vk_renderer_method_run(u32 reg, const u8* be_words, u32 n) { draw_method_run(reg, be_words, n); }

void vk_renderer_poll_reports(u32 calls) {
    if ((g_zq_reports.empty() && g_fv.empty()) || !g_ready || g_tee) return;
    static u32 n;
    const u32 before = n;
    n += calls;
    if ((before >> 8) == (n >> 8)) return;  // (every 256th call)
    // the counts only come once their commands are on their way; about once a millisecond while any is asked for
    const u64 now = host_time_us();
    if (!g_zq_done.empty() && g_zq_done.back().value > submitted_value() && now - g_zq_last_flush >= 1000) {
        g_zq_last_flush = now;
        submit();
    }
    if (!g_fv.empty()) fv_land(false);
    zq_write_reports(false);
}

void vk_renderer_complete_readbacks() {
    if (g_ready) complete_readbacks();
}

void vk_renderer_invalidate(u32 addr, u32 size) { invalidate_range(addr, size); }

namespace vkr {

// Save an image's B8G8R8A8 pixels as a top-down 32-bit BMP (the commands so far have to finish first).
static void save_bmp(const char* name, Image* im, u32 w, u32 h) {
    Readback rb{};
    copy_to_readback(im, 0, 0, w, h, &rb);
    submit();
    wait_value(rb.value);
    CreateDirectoryA("shots", nullptr);
    if (FILE* f = fopen(name, "wb")) {
        BITMAPFILEHEADER fh{};
        BITMAPINFOHEADER ih{};
        const u64 bytes = (u64)w * h * 4;
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + (DWORD)bytes;
        ih.biSize = sizeof(ih);
        ih.biWidth = (LONG)w;
        ih.biHeight = -(LONG)h;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&ih, sizeof(ih), 1, f);
        fwrite(rb.mem.ptr, 1, bytes, f);
        fclose(f);
        LOGI("RSX: saved %s", name);
    }
    mem_free(rb.mem);
}

static void save_screenshot(Image* frame, u32 w, u32 h, bool surfaces) {
    static int n;
    char name[96];
    snprintf(name, sizeof(name), "shots\\frame_%03d.bmp", n);
    if (frame->fmt == VK_FORMAT_B8G8R8A8_UNORM) save_bmp(name, frame, w, h);
    for (auto& kv : g_surfaces) {
        if (!surfaces) break;
        const Surface& s = kv.second;
        if (s.depth || s.tex->fmt != VK_FORMAT_B8G8R8A8_UNORM) continue;
        snprintf(name, sizeof(name), "shots\\frame_%03d_surf_%08x_%ux%u_f%u.bmp", n, s.addr, s.w, s.h, s.fmt);
        save_bmp(name, s.tex, s.tex->w, s.tex->h);
    }
    n++;
}

// A colour for the window, from a display value: as the present pass makes it (HDR only).
static void hdr_encode(float* rgb, int hdr) {
    float n[3];
    const float paper = (float)g_settings.hdr_paper_white, lift = (g_settings.hdr_black / 100.0f) / paper;
    for (int i = 0; i < 3; i++) n[i] = (lift + (1.0f - lift) * powf(rgb[i], 2.2f)) * paper;
    if (hdr == 2) {
        for (int i = 0; i < 3; i++) rgb[i] = n[i] / 80.0f;
        return;
    }
    const float l[3] = {0.6274f * n[0] + 0.3293f * n[1] + 0.0433f * n[2], 0.0691f * n[0] + 0.9195f * n[1] + 0.0114f * n[2], 0.0164f * n[0] + 0.0880f * n[1] + 0.8956f * n[2]};
    for (int i = 0; i < 3; i++) {
        const float y = powf(std::min(l[i] / 10000.0f, 1.0f), 0.1593017578125f);
        rgb[i] = powf((0.8359375f + 18.8515625f * y) / (1.0f + 18.6875f * y), 78.84375f);
    }
}

static int g_present_hdr;  // the frame being presented's SwapFrame::hdr

static void draw_fps_counter(const SwapFrame& f) {
    static const u16 font[11] = {0x7B6F, 0x2C97, 0x73E7, 0x73CF, 0x5BC9, 0x79CF, 0x79EF, 0x7249, 0x7BEF, 0x7BCF, 0x0002};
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
    int win_h = (int)f.h, px = std::max(2, win_h / 200), n = (int)strlen(text);
    int x0 = px * 3, top0 = px * 3;  // rows here count from the top
    VkCommandBuffer c = cmd();
    VkRenderingAttachmentInfo col{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    col.imageView = f.view;
    col.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    col.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    col.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {f.w, f.h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &col;
    vkCmdBeginRendering(c, &ri);
    auto rect = [&](int x, int y, int w, int h, float r, float g, float b, float a) {
        VkClearAttachment at{};
        at.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        at.clearValue.color.float32[0] = r;
        at.clearValue.color.float32[1] = g;
        at.clearValue.color.float32[2] = b;
        at.clearValue.color.float32[3] = a;
        if (f.hdr) hdr_encode(at.clearValue.color.float32, f.hdr);
        VkClearRect cr{{{x, y}, {(u32)w, (u32)h}}, 0, 1};
        vkCmdClearAttachments(c, 1, &at, 1, &cr);
    };
    rect(x0 - px, top0 - px + px, (n * 4 + 1) * px, px * 7, 0, 0, 0, 0.6f);
    for (int i = 0; i < n; i++) {
        u16 g = text[i] == '.' ? font[10] : font[text[i] - '0'];
        for (int r = 0; r < 5; r++)
            for (int cl = 0; cl < 3; cl++)
                if (g & (1 << (14 - r * 3 - cl))) rect(x0 + (i * 4 + cl) * px, top0 + r * px, px, px, 0.3f, 1.0f, 0.4f, 1);
    }
    vkCmdEndRendering(c);
}

// The in-race overlay (core/hud.cpp): its picture blended over the frame. Only what changed is uploaded.
static const char* const kHudVs =
    "#version 450\n"
    "void main() { gl_Position = vec4(float((gl_VertexIndex & 1) * 4 - 1), float((gl_VertexIndex >> 1) * 4 - 1), 0.0, 1.0); }\n";
static const char* const kHudFs =
    "#version 450\n"
    "layout(set = 1, binding = 13) uniform sampler2D hud;\n"
    "layout(location = 0) out vec4 o;\n"
    "void main() { o = texelFetch(hud, ivec2(gl_FragCoord.xy), 0); }\n";
// Panorama (core/triple.cpp): the overlay belongs to the centre screen, as if that were the window
static TripleRect hud_area(const SwapFrame& f) {
    return triple_panorama() || triple_true() ? triple_screen(1) : TripleRect{0, 0, (int)f.w, (int)f.h};
}
// The overlay's picture into its texture: run BEFORE the frame-rate wait, so that its CPU work (the changed rectangles
// copied into the upload ring) never delays the picture. draw_hud, after the wait, only blends it over the frame.
static Image* g_hud_tex;
static bool g_hud_ready;  // the texture holds this frame's overlay
static void hud_upload(const SwapFrame& f, int pic_x, int pic_y, int pic_w, int pic_h) {
    g_hud_ready = false;
    if (f.hdr) return;  // (the overlay is drawn in SDR values; HDR would need them converted)
    const TripleRect area = hud_area(f);
    if (triple_panorama() || triple_true()) pic_x = pic_y = 0, pic_w = area.w, pic_h = area.h;
    const HudImage* img = hud_frame_async(area.w, area.h, pic_x, pic_y, pic_w, pic_h);
    if (!img) return;
    Image*& tex = g_hud_tex;
    static u64 uploaded = ~0ull;
    if (!tex || tex->w != (u32)img->w || tex->h != (u32)img->h) {
        image_destroy(tex);
        tex = image_create(VK_FORMAT_B8G8R8A8_UNORM, img->w, img->h, 1, 1, false, IMG_TEXTURE, "HUD overlay");
        image_use_transfer_dst(tex);
        VkClearColorValue zero{};
        VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cmd(), tex->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &whole);
        uploaded = ~0ull;
    }
    if (uploaded != img->version) {
        uploaded = img->version;
        VkBufferImageCopy2 regions[HudImage::MAX_RECTS];
        u32 n = 0;
        for (int i = 0; i < img->n; i++) {
            const HudImage::R& r = img->r[i];
            const u64 bytes = (u64)r.w * r.h * 4, off = g_ring_upload.alloc(bytes, 16);
            u8* dst = g_ring_upload.at(off);
            for (int y = 0; y < r.h; y++) memcpy(dst + (u64)y * r.w * 4, img->px + (size_t)(r.y + y) * img->w + r.x, (size_t)r.w * 4);
            VkBufferImageCopy2& g = regions[n++];
            g = {VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
            g.bufferOffset = off;
            g.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            g.imageOffset = {r.x, r.y, 0};
            g.imageExtent = {(u32)r.w, (u32)r.h, 1};
        }
        if (n) {
            image_use_transfer_dst(tex);
            VkCopyBufferToImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_BUFFER_TO_IMAGE_INFO_2};
            ci.srcBuffer = g_ring_upload.buffer();
            ci.dstImage = tex->img;
            ci.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            ci.regionCount = n;
            ci.pRegions = regions;
            vkCmdCopyBufferToImage2(cmd(), &ci);
        }
    }
    image_use_sampled(tex);
    g_hud_ready = true;
}
static void draw_hud(const SwapFrame& f) {
    if (!g_hud_ready || !g_hud_tex) return;
    g_hud_ready = false;
    Image* tex = g_hud_tex;
    const TripleRect area = hud_area(f);
    VkCommandBuffer c = cmd();
    VkRenderingAttachmentInfo col{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    col.imageView = f.view;
    col.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    col.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    col.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {f.w, f.h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &col;
    vkCmdBeginRendering(c, &ri);
    draw_clear_state((u32)area.x, (u32)area.y, (u32)area.w, (u32)area.h, f.w, f.h, 0xF, false, 0, 0);
    if (area.x || area.y || area.w != (int)f.w || area.h != (int)f.h) {  // (the full-screen triangle over that area only)
        VkViewport v{(float)area.x, (float)area.y, (float)area.w, (float)area.h, 0.0f, 1.0f};
        vkCmdSetViewport(c, 0, 1, &v);
    }
    // premultiplied: one, one minus source alpha
    VkBool32 on = VK_TRUE;
    VkColorBlendEquationEXT eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD};
    vkCmdSetColorBlendEnableEXT(c, 0, 1, &on);
    vkCmdSetColorBlendEquationEXT(c, 0, 1, &eq);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kHudVs, kHudFs, f.format, 1, 0));
    VkDescriptorImageInfo ii{nearest_sampler(), image_view(tex, kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet wr{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    wr.dstBinding = 13;
    wr.descriptorCount = 1;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    wr.pImageInfo = &ii;
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 1, &wr);
    vkCmdDraw(c, 3, 1, 0, 0);
    vkCmdEndRendering(c);
    draw_state_lost();
}
static void wait_fps_cap() {
    if (g_settings.fps_cap <= 0) return;
    static u64 next;
    u64 period = 1000000 / g_settings.fps_cap, now = host_time_us();
    if (next > now && next - now <= period) {
        if (next - now > 2000) Sleep((DWORD)((next - now - 1000) / 1000));
        while (host_time_us() < next) YieldProcessor();
        next += period;
    } else {
        next = now + period;
    }
}

static void swap_barrier(VkCommandBuffer c, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                         VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(c, &di);
}

// The display surface into a window image in HDR (hdr: SwapFrame::hdr), in the picture's rectangle.
static void hdr_present_draw(VkImageView view, u32 format, int hdr, u32 fw, u32 fh, int dx, int dy, int dw, int dh, Image* tex, u32 tex_w, u32 tex_h, u32 ea) {
    const bool highlights = g_hdr_excess && g_hdr_addr == ea && rsx::g_gcm.flips - g_hdr_flip <= 2 && g_hdr_excess->w == tex->w && g_hdr_excess->h == tex->h;
    Image* const src[3] = {tex, highlights ? g_hdr_excess : tex, highlights ? g_hdr_base : tex};
    for (Image* im : src) image_use_sampled(im);
    VkCommandBuffer c = cmd();
    VkRenderingAttachmentInfo col{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    col.imageView = view;
    col.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    col.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    col.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {fw, fh}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &col;
    vkCmdBeginRendering(c, &ri);
    draw_clear_state((u32)dx, (u32)dy, (u32)dw, (u32)dh, fw, fh, 0xF, false, 0, 0);
    vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, internal_pipeline(kComposeVs, kHdrPresentFs, format, 1, 0));
    static const u32 bindings[3] = {13, 14, 15};
    VkDescriptorImageInfo ii[3];
    VkWriteDescriptorSet w[3];
    for (int i = 0; i < 3; i++) {
        ii[i] = {nearest_sampler(), image_view(src[i], kIdentity), VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        w[i] = VkWriteDescriptorSet{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstBinding = bindings[i];
        w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[i].pImageInfo = &ii[i];
    }
    vkCmdPushDescriptorSetKHR(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, 3, w);
    const float paper = (float)g_settings.hdr_paper_white;
    const float pc[8] = {paper, (float)g_settings.hdr_peak / paper, (float)hdr, (highlights ? 1.0f : 0.0f) + (g_settings.filter == 1 ? 2.0f : 0.0f) + (g_settings.hdr_black / 100.0f) / paper,
                         (float)tex_w / dw, (float)tex_h / dh, (float)dx, (float)dy};
    vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), pc);
    vkCmdDraw(c, 3, 1, 0, 0);
    vkCmdEndRendering(c);
    draw_state_lost();
}



static void present_frame(u32 id) {
    const rsx::DisplayBuffer& b = rsx::g_gcm.display[id & 7];
    if (!b.width || !b.height) return;
    u32 ea = rsx::LOCAL_BASE + b.offset;
    Surface* s = find_surface(ea);
    u32 w = b.width, h = b.height;
    static Image* cpu_tex;
    Image* tex;
    aa_ab_tick();
    if (s && !s->depth) {
        aa_apply_pending(s);  // (a picture with nothing drawn over it)
        tex = s->tex;
    } else {
        if (!cpu_tex || cpu_tex->w != w || cpu_tex->h != h) {
            image_destroy(cpu_tex);
            cpu_tex = image_create(VK_FORMAT_B8G8R8A8_UNORM, w, h, 1, 1, false, IMG_TEXTURE, "display buffer");
        }
        upload_guest_rows(cpu_tex, 0, w, h, ea, b.pitch);
        tex = cpu_tex;
    }
    const float tex_scale = s && !s->depth ? s->scale : 1.0f;
    const u32 tex_w = res_px(tex_scale, w), tex_h = res_px(tex_scale, h);  // the frame in the image's pixels
    if (phone_on()) {
        phone_poll();
        if (phone_source_frame() && phone_video_due()) phone_capture(tex, 0, 0, tex_w, tex_h);
        static u64 said_us;  // what the stream cost, every 20 s while pictures are sent
        u64 enc, enc_us, cap;
        phone_video_stats(enc, enc_us, cap);
        static u64 last_enc, last_enc_us, last_cap;
        if (host_time_us() - said_us > 20000000) {
            said_us = host_time_us();
            if (cap != last_cap)
                LOGI("phone: %llu pictures read back, %llu encoded in 20 s, %.2f ms each to encode (worker thread)", (unsigned long long)(cap - last_cap),
                     (unsigned long long)(enc - last_enc), enc != last_enc ? (enc_us - last_enc_us) / 1000.0 / (enc - last_enc) : 0.0);
            last_enc = enc, last_enc_us = enc_us, last_cap = cap;
        }
    }
    g_wide_hud = 1.0f;
    g_hud_phase = false;
    static const char* shots = getenv("GT6_SHOTS");
    static u64 shot_us = shots && atof(shots) > 1 ? (u64)(atof(shots) * 1e6) : 4000000;
    static const char* surf = shots ? strstr(shots, "surf") : nullptr;
    static u64 surf_after = surf && surf[4] == '@' ? (u64)(atof(surf + 5) * 1e6) : 0;
    static u64 start = host_time_us();
    static u64 last_shot;
    if (shots && host_time_us() - last_shot > shot_us) {
        last_shot = host_time_us();
        save_screenshot(tex, std::min(tex_w, tex->w), std::min(tex_h, tex->h), surf && host_time_us() - start >= surf_after);
    }
    end_rendering();
    SwapFrame f;
    const bool have = swap_acquire(&f);
    g_hdr_sidecar = have && f.hdr;
    g_present_hdr = have ? f.hdr : 0;
    if (rsx::flip_trace_on()) {
        extern u64 g_gpu_wait_us;
        void draw_frame_trace();
        static u64 last_gpu;
        draw_frame_trace();
        rsx::flip_trace('g', (u32)(g_gpu_wait_us - last_gpu));
        last_gpu = g_gpu_wait_us;
    }
    // keep aspect ratio (launcher: or stretch, or whole-number scaling; smooth or sharp filter)
    float shape = 0;
    TripleRect fit{};
    int dw = 0, dh = 0, dx = 0, dy = 0;
    if (have) {
        shape = camera_view_present_aspect();
        const float shown_w = shape > 16.0f / 9.0f ? (float)h * shape : (float)w;  // (a wide screen, see core/camera_view.cpp)
        // (true triple screens: the game's own picture fits the centre screen, as if that were the window)
        fit = triple_true() ? triple_screen(1) : TripleRect{0, 0, (int)f.w, (int)f.h};
        float sx = (float)fit.w / shown_w, sy = (float)fit.h / h, sc = sx < sy ? sx : sy;
        if (g_settings.aspect == 2 && sc >= 1) sc = floorf(sc);
        dw = (int)(shown_w * sc), dh = (int)(h * sc), dx = fit.x + (fit.w - dw) / 2, dy = fit.y + (fit.h - dh) / 2;
        if (g_settings.aspect == 1) dw = fit.w, dh = fit.h, dx = fit.x, dy = fit.y;
    }
    const bool hud = have && hud_visible();
    if (hud) hud_upload(f, dx, dy, dw, dh);  // (before the frame-rate wait: its CPU work must not delay the picture)
    rsx::flip_trace('a', have);
    wait_fps_cap();
    rsx::flip_trace('c', 0);
    if (have) {
        image_use_transfer_src(tex);
        VkCommandBuffer c = cmd();
        swap_barrier(c, f.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                     VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue black{};
        black.float32[3] = 1.0f;
        if (f.hdr) hdr_encode(black.float32, f.hdr);  // (the bars at the game's black)
        VkImageSubresourceRange whole{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(c, f.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &whole);
        swap_barrier(c, f.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkImageBlit2 r{VK_STRUCTURE_TYPE_IMAGE_BLIT_2};
        r.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.srcOffsets[1] = {(s32)std::min(tex_w, tex->w), (s32)std::min(tex_h, tex->h), 1};
        // true triple: the picture ends inside a wider texture, and the smooth filter's last column would blend in the
        // texel past it (a 1-pixel line at the right join, 5 Dec shots): stop one texel short, a 0.04% stretch
        if (triple_true() && tex_w < tex->w && tex_w > 2) r.srcOffsets[1].x -= 1;
        r.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.dstOffsets[0] = {dx, dy, 0};
        r.dstOffsets[1] = {dx + dw, dy + dh, 1};
        VkBlitImageInfo2 bi{VK_STRUCTURE_TYPE_BLIT_IMAGE_INFO_2};
        bi.srcImage = tex->img;
        bi.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        bi.dstImage = f.image;
        bi.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        bi.regionCount = 1;
        bi.pRegions = &r;
        bi.filter = g_settings.filter == 1 ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
        // Panorama across three screens (core/triple.cpp): in a race each screen gets its part of the picture, the
        // columns behind the bezels left out. (HDR presents the whole picture over the window: no bezel gap there.)
        TripleBlit tb[3];
        VkImageBlit2 tr[3];
        const int tn = shape > 16.0f / 9.0f + 1e-3f && !f.hdr ? triple_present_blits((float)r.srcOffsets[1].x, dx, dy, dw, dh, tb) : 0;
        for (int i = 0; i < tn; i++) {
            tr[i] = r;
            tr[i].srcOffsets[0].x = (s32)(tb[i].src_x0 + 0.5f);
            tr[i].srcOffsets[1].x = (s32)(tb[i].src_x1 + 0.5f);
            tr[i].dstOffsets[0] = {tb[i].dst.x, tb[i].dst.y, 0};
            tr[i].dstOffsets[1] = {tb[i].dst.x + tb[i].dst.w, tb[i].dst.y + tb[i].dst.h, 1};
        }
        if (tn) {
            bi.regionCount = (u32)tn;
            bi.pRegions = tr;
        }
        if (f.hdr) {
            swap_barrier(c, f.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                         VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            hdr_present_draw(f.view, f.format, f.hdr, f.w, f.h, dx, dy, dw, dh, tex, std::min(tex_w, tex->w), std::min(tex_h, tex->h), ea);
        } else {
            vkCmdBlitImage2(c, &bi);
            // True triple screens: in a race the side views go to the side screens (in HDR they stay black for now)
            if (triple_true() && g_side_valid && camera_view_triple_live() && rsx::g_gcm.flips - g_side_flip <= 2) {
                image_use_transfer_src(g_side_pic);
                c = cmd();
                VkImageBlit2 sr[2];
                const u32 half = g_side_pic->w / 2;
                for (int i = 0; i < 2; i++) {
                    const TripleRect d = triple_screen(i == 0 ? 0 : 2);
                    sr[i] = r;
                    sr[i].srcOffsets[0] = {(s32)(i * half), 0, 0};
                    sr[i].srcOffsets[1] = {(s32)((i + 1) * half), (s32)g_side_pic->h, 1};
                    sr[i].dstOffsets[0] = {d.x, d.y, 0};
                    sr[i].dstOffsets[1] = {d.x + d.w, d.y + d.h, 1};
                }
                VkBlitImageInfo2 sb = bi;
                sb.srcImage = g_side_pic->img;
                sb.regionCount = 2;
                sb.pRegions = sr;
                vkCmdBlitImage2(c, &sb);
            }
        }
        VkImageLayout last = f.hdr ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        VkPipelineStageFlags2 last_stage = f.hdr ? VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT : VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        VkAccessFlags2 last_access = f.hdr ? VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT : VK_ACCESS_2_TRANSFER_WRITE_BIT;
        if (g_settings.fps_overlay || hud) {
            swap_barrier(c, f.image, last, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, last_stage, last_access, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            if (g_settings.fps_overlay) draw_fps_counter(f);
            if (hud) draw_hud(f);
            last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            last_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
            last_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        }
        if (swap_shot_due() && f.format == VK_FORMAT_B8G8R8A8_UNORM) {  // (GT6_TRIPLE_SHOT, measuring only)
            c = cmd();
            swap_barrier(c, f.image, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_access, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            swap_shot_record(c, f);
            last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            last_stage = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
            last_access = 0;
        }
        swap_barrier(c, f.image, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, last_stage, last_access, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0);
        swap_present(f);
        swap_shot_write();
    } else {
        submit();
    }
    rsx_count_present();
    texture_new_frame();
    if (!g_fv.empty()) fv_land(false);  // (these take their counts in order)
    if (g_fv.empty()) zq_sum_to(g_zq_ended, false);  // (query slots come back even with no report asked for)
    if (fv_mode()) fv_stats_line();
    // a frame or two of commands in flight at most
    static u64 flip_values[2];
    const u64 v = submitted_value();
    rsx::flip_trace('s', 0);
    wait_value(flip_values[0]);
    rsx::flip_trace('w', 0);
    flip_values[0] = flip_values[1];
    flip_values[1] = v;
    static u64 last_log;
    if (host_time_us() - last_log > 5000000) {
        last_log = host_time_us();
        LOGI("RSX: flip %u (%ux%u from %s), %llu draws, %llu clears so far", id, w, h, s ? "GPU surface" : "memory", (unsigned long long)g_draws, (unsigned long long)g_clears);
    }
}

}  // namespace vkr

void vk_renderer_flip(u32 id) { vkr::present_frame(id); }

// ---- comparison with OpenGL (GT6_RENDERER=both) -----------------------------------------------------------
bool gl_debug_read_surface(u32 addr, u32 w, u32 h, u8* bgra);

void vk_tee_start() { vkr::g_tee = true; }

bool gl_debug_read_rect(u32 addr, u32 x, u32 y, u32 w, u32 h, u8* bgra, float* depth);

// GT6_TEE_RECT=<x>,<y>,<w>,<h>[,<surface w>x<surface h>] with GT6_TEE_DRAW_FLIP=<flip>: after each draw of that
// frame into a surface of that size, the rectangle in both back ends: which draw makes them differ, colour and depth.
void vk_tee_after_draw() {
    using namespace vkr;
    static const char* rect = getenv("GT6_TEE_RECT");
    static const u64 at = getenv("GT6_TEE_DRAW_FLIP") ? strtoull(getenv("GT6_TEE_DRAW_FLIP"), nullptr, 10) : ~0ull;
    if (!rect || rsx::g_gcm.flips < at) return;
    static u32 x, y, w, h, sw = 1280, sh = 720;
    if (!w) sscanf(rect, "%u,%u,%u,%u,%ux%u", &x, &y, &w, &h, &sw, &sh);
    const Targets t = current_targets();
    if (g_state.surface_w != sw || g_state.surface_h != sh || !t.n || t.color[0]->fmt != VK_FORMAT_B8G8R8A8_UNORM) return;
    static int reported;  // (it stops after this many lines: every draw is compared until then)
    if (reported >= 60) return;
    static u32 n;
    const u32 draw_no = n++;
    const u32 wo = reg(0x02B8), pitch = reg(0x020C);
    const u32 ea = surface_ea(reg(0x0194), reg(0x0210)) + (wo >> 16) * pitch + (wo & 0xFFFF) * 4;
    std::vector<u8> gl_c((size_t)w * h * 4);
    if (!gl_debug_read_rect(ea, x, y, w, h, gl_c.data(), nullptr)) return;
    Readback rb{};
    copy_to_readback(t.color[0], x, y, w, h, &rb);
    // depth: this back end's D32F or D16 as floats
    std::vector<float> gl_z, vk_z;
    Alloc zmem;
    const u64 zpitch = reg(0x022C);
    const u32 zea = g_state.depth_surface ? g_state.depth_surface->addr : 0;
    if (t.depth && t.depth->fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        gl_z.resize((size_t)w * h);
        if (gl_debug_read_rect(zea, x, y, w, h, nullptr, gl_z.data())) {
            zmem = mem_alloc_buffer(VMEM_READBACK, (u64)w * h * 4, 16);
            image_use_transfer_src(t.depth);
            VkBufferImageCopy2 r{VK_STRUCTURE_TYPE_BUFFER_IMAGE_COPY_2};
            r.bufferOffset = zmem.off;
            r.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
            r.imageOffset = {(s32)x, (s32)y, 0};
            r.imageExtent = {w, h, 1};
            VkCopyImageToBufferInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_TO_BUFFER_INFO_2};
            ci.srcImage = t.depth->img;
            ci.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ci.dstBuffer = zmem.buffer;
            ci.regionCount = 1;
            ci.pRegions = &r;
            vkCmdCopyImageToBuffer2(cmd(), &ci);
        }
    }
    (void)zpitch;
    submit();
    wait_value(rb.value);
    u32 cbad = 0, cbig = 0, zbad = 0, fx = 0, fy = 0;
    int maxd = 0;
    double zmax = 0;
    for (u32 i = 0; i < w * h; i++) {
        const u8* a = rb.mem.ptr + (size_t)i * 4;
        const u8* b = gl_c.data() + (size_t)i * 4;
        if (memcmp(a, b, 4)) {
            int d = 0;
            for (int k = 0; k < 4; k++) d = std::max(d, std::abs((int)a[k] - (int)b[k]));
            if (!cbad) fx = x + i % w, fy = y + i / w;
            cbad++;
            if (d > 2) cbig++;
            maxd = std::max(maxd, d);
        }
    }
    float zv = 0, zg = 0;
    if (zmem.block) {
        const float* vz = (const float*)zmem.ptr;
        for (u32 i = 0; i < w * h; i++)
            if (vz[i] != gl_z[i]) {
                const double dz = std::fabs((double)vz[i] - gl_z[i]);
                if (dz > zmax) zmax = dz, zv = vz[i], zg = gl_z[i];
                zbad++;
            }
    }
    static u32 last_c, last_z;
    static std::vector<u8> before_v, before_g;
    if (cbad > last_c || (zbad != last_z && draw_no % 1 == 0)) {
        // the program whose draw added differences, with the values of a pixel it changed
        char name[64];
        snprintf(name, sizeof(name), "teedraw_%u_%08x.txt", draw_no, reg(0x08E4));
        tee_describe_draw(name);
        if (FILE* f = fopen(name, "a")) {
            int shown = 0;
            for (u32 i = 0; i < w * h && shown < 12; i++) {
                const u8* a = rb.mem.ptr + (size_t)i * 4;
                const u8* b = gl_c.data() + (size_t)i * 4;
                if (!memcmp(a, b, 4)) continue;
                const bool newly = before_v.empty() || !memcmp(before_v.data() + (size_t)i * 4, before_g.data() + (size_t)i * 4, 4);
                if (!newly) continue;
                fprintf(f, "// pixel %u,%u (B G R A): vulkan %u %u %u %u, gl %u %u %u %u\n", x + i % w, y + i / w, a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]);
                shown++;
            }
            fclose(f);
        }
    }
    if (cbad != last_c || (zbad != last_z && draw_no % 1 == 0))
        reported++, LOGI("teedraw %u: fp %08x vp %u prim? colour %u differ (%u big, largest %d, first %u,%u) depth %u differ (largest %g: vk %.9g gl %.9g) | z test %u func %x write %u | offset %u %g %g | blend %u %08x %08x | clamp %08x | clip %08x %08x | scissor %08x %08x | flip %llu", draw_no, reg(0x08E4), reg(0x1EA0),
             cbad, cbig, maxd, fx, fy, zbad, zmax, zv, zg, reg(0x0A74), reg(0x0A6C), reg(0x0A70), reg(0x0A68), regf(0x0A78), regf(0x0A7C), reg(0x0310), reg(0x0314), reg(0x0318), reg(0x1D78), reg(0x0394), reg(0x0398), reg(0x08C0), reg(0x08C4), (unsigned long long)rsx::g_gcm.flips);
    last_c = cbad;
    before_v.assign(rb.mem.ptr, rb.mem.ptr + (size_t)w * h * 4);
    before_g = gl_c;
    last_z = zbad;
    mem_free(rb.mem);
    if (zmem.block) mem_free(zmem);
}
void vk_shader_test(const char* manifest) { vkr::shader_test(manifest); }
bool vk_renderer_precompile() { return vkr::precompile(); }

// Every 32-bit colour surface both back ends have, pixel by pixel; images of the first differences go to GT6_DUMP_DIR.
void vk_tee_compare(u64 flip) {
    using namespace vkr;
    static const int every = getenv("GT6_TEE_EVERY") ? atoi(getenv("GT6_TEE_EVERY")) : 60;
    static u64 frames_same, frames_diff;
    if (flip % every) return;
    u64 total_bad = 0;
    int surfaces = 0, worst = 0;
    std::vector<u8> gl;
    for (auto& kv : g_surfaces) {
        const Surface& s = kv.second;
        if (s.depth || s.scale != 1.0f || s.tex->fmt != VK_FORMAT_B8G8R8A8_UNORM) continue;
        gl.resize((size_t)s.w * s.h * 4);
        if (!gl_debug_read_surface(s.addr, s.w, s.h, gl.data())) continue;
        Readback rb{};
        copy_to_readback(s.tex, 0, 0, s.w, s.h, &rb);
        submit();
        wait_value(rb.value);
        const u8* vk = rb.mem.ptr;
        u64 bad = 0;
        int maxd = 0;
        u32 fx = 0, fy = 0;
        u64 big = 0;
        for (u32 y = 0; y < s.h; y++) {
            const u8* a = vk + (size_t)y * s.w * 4;
            const u8* b = gl.data() + (size_t)y * s.w * 4;
            if (!memcmp(a, b, (size_t)s.w * 4)) continue;
            for (u32 x = 0; x < s.w; x++)
                if (memcmp(a + x * 4, b + x * 4, 4)) {
                    int d = 0;
                    for (int k = 0; k < 4; k++) d = std::max(d, std::abs((int)a[x * 4 + k] - (int)b[x * 4 + k]));
                    if (!bad) fx = x, fy = y;
                    bad++;
                    if (d > 2) big++;
                    maxd = std::max(maxd, d);
                }
        }
        surfaces++;
        total_bad += bad;
        worst = std::max(worst, maxd);
        if (bad) {
            static std::map<u32, int> dumped;
            static int logged;
            if (logged++ < 200)
                LOGW("tee: flip %llu surface %08x %ux%u fmt %x: %llu pixels differ (%llu by more than 2), largest %d; first at %u,%u", (unsigned long long)flip, s.addr, s.w, s.h, s.fmt, (unsigned long long)bad, (unsigned long long)big, maxd, fx, fy);
            if (big && dumped[s.addr]++ < 3) {
                char stem[96];
                snprintf(stem, sizeof(stem), "tee_%06llu_%08x_vk", (unsigned long long)flip, s.addr);
                glr::write_png_bgra(glr::dump_path(stem), s.w, s.h, vk, true);
                snprintf(stem, sizeof(stem), "tee_%06llu_%08x_gl", (unsigned long long)flip, s.addr);
                glr::write_png_bgra(glr::dump_path(stem), s.w, s.h, gl.data(), true);
            }
        }
        mem_free(rb.mem);
    }
    if (total_bad) frames_diff++;
    else frames_same++;
    LOGI("tee: flip %llu: %d surfaces, %llu pixels differ, largest %d; frames all the same %llu, with differences %llu; copies %llu (%llu differ, %llu pixels, largest %d)", (unsigned long long)flip, surfaces, (unsigned long long)total_bad, worst, (unsigned long long)frames_same,
         (unsigned long long)frames_diff, (unsigned long long)g_tee_rb, (unsigned long long)g_tee_rb_bad, (unsigned long long)g_tee_rb_bad_px, g_tee_rb_maxdiff);
}
