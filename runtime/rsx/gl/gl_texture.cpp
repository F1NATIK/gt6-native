// RSX texture fetch: render-target reuse, CPU texture decode/upload with a content-hash cache,
// and sampler state.
#include <map>
#include <tuple>
#include <unordered_map>

#include "core/btnicons.h"
#include "core/memory.h"
#include "core/settings.h"
#include "rsx/gl/gl_renderer.h"
#include "rsx/rsx.h"

namespace glr {

namespace {

struct TexEntry {
    GLuint tex = 0;
    u64 hash = 0;
    u32 w = 0, h = 0, fmt = 0, mips = 0, faces = 0;
    u32 bytes = 0;
    u64 checked_frame = ~0ull;
    u64 checked_gen = 0;  // g_dirty_gen when last hashed
    u64 page_gen = 0;     // newest page write generation its memory had when last hashed
    u32 remap = ~0u;      // swizzle set on the GL texture
};
// Write generations of 4 KB pages. The write watch is reset once a texture has looked at its pages,
// so another texture over the same memory (GT6 streams textures through shared memory and views it
// with several formats) would miss those writes: whoever sees them first records them here.
std::unordered_map<u32, u64> g_page_gen;
u64 g_page_counter;
u64 pages_newest(u32 ea, u32 size) {
    u64 m = 0;
    for (u32 p = ea >> 12, e = (ea + size - 1) >> 12; p <= e; p++) {
        auto it = g_page_gen.find(p);
        if (it != g_page_gen.end() && it->second > m) m = it->second;
    }
    return m;
}
void pages_written(u32 ea, u32 size) {
    ++g_page_counter;
    for (u32 p = ea >> 12, e = (ea + size - 1) >> 12; p <= e; p++) g_page_gen[p] = g_page_counter;
}
std::unordered_map<u64, TexEntry> g_tex;
struct SamplerKey {
    u64 a, b;
    bool operator==(const SamplerKey& o) const { return a == o.a && b == o.b; }
};
struct SamplerKeyHash {
    size_t operator()(const SamplerKey& k) const { return (size_t)((k.a ^ k.a >> 32) * 0x100000001b3ull ^ k.b); }
};
std::unordered_map<SamplerKey, GLuint, SamplerKeyHash> g_sampler_cache;
GLuint g_bound_sampler[16];
u64 g_frame;
struct Dirty {
    u32 lo, hi;
    u64 gen;
};
std::vector<Dirty> g_dirty;  // written this frame
u64 g_dirty_gen;

bool dirty_since(u32 lo, u32 hi, u64 gen) {
    for (const Dirty& d : g_dirty)
        if (d.gen > gen && d.lo < hi && lo < d.hi) return true;
    return false;
}

// Content hash of texture memory (only compared with itself within a run). Four independent lanes
// over 32-byte steps: one lane's multiply chain capped it near 2.5 GB/s, and GT6 re-hashes ~150 MB/s
// of streamed textures in a race.
u64 fnv(const u8* p, size_t n) {
    u64 h = 0xcbf29ce484222325ull;
    size_t i = 0;
    if (n >= 64) {
        u64 a = h, b = h ^ 1, c = h ^ 2, d = h ^ 3;
        for (; i + 32 <= n; i += 32) {
            u64 v[4];
            memcpy(v, p + i, 32);
            a = (a ^ v[0]) * 0x100000001b3ull;
            b = (b ^ v[1]) * 0x100000001b3ull;
            c = (c ^ v[2]) * 0x100000001b3ull;
            d = (d ^ v[3]) * 0x100000001b3ull;
        }
        h = ((a * 31 + b) * 31 + c) * 31 + d;
    }
    for (; i + 8 <= n; i += 8) {
        u64 v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001b3ull;
    }
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// Morton (swizzled) address of texel (x, y) in a w x h power-of-two texture.
u32 swizzle_index(u32 x, u32 y, u32 log2w, u32 log2h) {
    u32 idx = 0, bit = 0;
    u32 m = log2w < log2h ? log2w : log2h;
    for (u32 i = 0; i < m; i++) {
        idx |= ((x >> i) & 1) << bit++;
        idx |= ((y >> i) & 1) << bit++;
    }
    if (log2w > log2h) idx |= (x >> m) << bit;
    else idx |= (y >> m) << bit;
    return idx;
}

u32 log2u(u32 v) {
    u32 r = 0;
    while ((1u << r) < v) r++;
    return r;
}

struct FmtInfo {
    u32 bpp;  // bytes per texel (or per 4x4 block for compressed)
    bool compressed;
    GLenum ifmt, fmt, type;
    u32 swap;  // 0 none, 2 = swap 16-bit units, 4 = swap 32-bit units
};

bool fmt_info(u32 f, FmtInfo* fi) {
    switch (f) {
    case 0x81: *fi = {1, false, GL_R8, GL_RED, GL_UNSIGNED_BYTE, 0}; return true;
    case 0x82: *fi = {2, false, GL_RGB5_A1, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV, 2}; return true;
    case 0x83: *fi = {2, false, GL_RGBA4, GL_BGRA, 0x8365 /*4_4_4_4_REV*/, 2}; return true;
    case 0x84: *fi = {2, false, GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, 2}; return true;
    case 0x85: case 0x9E: *fi = {4, false, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, 0}; return true;
    case 0x86: *fi = {8, true, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, 0, 0, 0}; return true;
    case 0x87: *fi = {16, true, GL_COMPRESSED_RGBA_S3TC_DXT3_EXT, 0, 0, 0}; return true;
    case 0x88: *fi = {16, true, GL_COMPRESSED_RGBA_S3TC_DXT5_EXT, 0, 0, 0}; return true;
    case 0x8B: *fi = {2, false, GL_RG8, GL_RG, GL_UNSIGNED_BYTE, 0}; return true;
    case 0x94: *fi = {2, false, 0x822A /*R16*/, GL_RED, GL_UNSIGNED_SHORT, 2}; return true;
    case 0x95: *fi = {4, false, 0x822C /*RG16*/, GL_RG, GL_UNSIGNED_SHORT, 2}; return true;
    case 0x9A: *fi = {8, false, GL_RGBA16F, GL_RGBA, GL_HALF_FLOAT, 2}; return true;
    case 0x9B: *fi = {16, false, GL_RGBA32F, GL_RGBA, GL_FLOAT, 4}; return true;
    case 0x9C: *fi = {4, false, GL_R32F, GL_RED, GL_FLOAT, 4}; return true;
    case 0x9F: *fi = {4, false, GL_RG16F, GL_RG, GL_HALF_FLOAT, 2}; return true;
    case 0x90: case 0x91: *fi = {4, false, GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8, 0}; return true;
    case 0x92: case 0x93: *fi = {2, false, 0x822A, GL_RED, GL_UNSIGNED_SHORT, 2}; return true;
    case 0x97: *fi = {2, false, GL_RGB5_A1, GL_RGBA, GL_UNSIGNED_SHORT_5_5_5_1, 2}; return true;
    default: return false;
    }
}

u32 next_pow2(u32 v) { return 1u << log2u(v); }

// Copy one mip level from guest memory into `out` in linear row order (host byte order fixed up).
// bt: border texels stored around each level (texture format bit 3 clear): these are left out.
void read_level(u32 ea, u32 w, u32 h, u32 pitch, bool linear, const FmtInfo& fi, std::vector<u8>& out, u32 bt) {
    if (fi.compressed) {
        u32 bw = (w + 3) / 4, bh = (h + 3) / 4;
        out.resize((size_t)bw * bh * fi.bpp);
        u32 row = bw * fi.bpp;
        u32 src_pitch = linear && pitch ? pitch : row;
        for (u32 y = 0; y < bh; y++) memcpy(&out[(size_t)y * row], vm_ptr(ea + y * src_pitch), row);
        return;
    }
    out.resize((size_t)w * h * fi.bpp);
    if (linear) {
        u32 row = w * fi.bpp, src_pitch = pitch ? pitch : row;
        for (u32 y = 0; y < h; y++) memcpy(&out[(size_t)y * row], vm_ptr(ea + (y + bt) * src_pitch + bt * fi.bpp), row);
    } else if (bt) {
        // The block is the next power of two around the image. GT6's only such textures, its 8x8 FP16
        // irradiance cubes written by an SPU job, have t on the low Morton bit: only then does every
        // stored border texel equal the edge of the neighbouring face.
        u32 lw = log2u(w + 2 * bt), lh = log2u(h + 2 * bt);
        const u8* src = vm_ptr(ea);
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++)
                memcpy(&out[((size_t)y * w + x) * fi.bpp], src + (size_t)swizzle_index(y + bt, x + bt, lh, lw) * fi.bpp, fi.bpp);
    } else {
        u32 lw = log2u(w), lh = log2u(h);
        const u8* src = vm_ptr(ea);
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++)
                memcpy(&out[((size_t)y * w + x) * fi.bpp], src + (size_t)swizzle_index(x, y, lw, lh) * fi.bpp, fi.bpp);
    }
    if (fi.swap == 2)
        for (size_t i = 0; i + 1 < out.size(); i += 2) std::swap(out[i], out[i + 1]);
    else if (fi.swap == 4)
        for (size_t i = 0; i + 3 < out.size(); i += 4) {
            std::swap(out[i], out[i + 3]);
            std::swap(out[i + 1], out[i + 2]);
        }
}

// Morton address in a volume: x, y, z bits in turn, dropping an axis when it runs out of bits.
u32 swizzle_index_3d(u32 x, u32 y, u32 z, u32 lx, u32 ly, u32 lz) {
    u32 idx = 0, bit = 0;
    for (u32 i = 0; i < 16; i++) {
        if (i < lx) idx |= ((x >> i) & 1) << bit++;
        if (i < ly) idx |= ((y >> i) & 1) << bit++;
        if (i < lz) idx |= ((z >> i) & 1) << bit++;
    }
    return idx;
}

// One 4x4 DXT block as RGBA8 (row by row).
void decode_dxt_block(const u8* block, u32 fmt, u8* out) {
    const u8* cb = fmt == 0x86 ? block : block + 8;
    const u32 c0 = cb[0] | cb[1] << 8, c1 = cb[2] | cb[3] << 8;
    u8 pal[4][4];
    auto rgb565 = [](u32 c, u8* o) {
        o[0] = (u8)(((c >> 11) & 31) * 255 / 31);
        o[1] = (u8)(((c >> 5) & 63) * 255 / 63);
        o[2] = (u8)((c & 31) * 255 / 31);
        o[3] = 255;
    };
    rgb565(c0, pal[0]);
    rgb565(c1, pal[1]);
    for (int k = 0; k < 3; k++) {
        if (fmt != 0x86 || c0 > c1) {
            pal[2][k] = (u8)((2 * pal[0][k] + pal[1][k]) / 3);
            pal[3][k] = (u8)((pal[0][k] + 2 * pal[1][k]) / 3);
        } else {
            pal[2][k] = (u8)((pal[0][k] + pal[1][k]) / 2);
            pal[3][k] = 0;
        }
    }
    pal[2][3] = 255;
    pal[3][3] = (fmt != 0x86 || c0 > c1) ? 255 : 0;
    const u32 bits = cb[4] | cb[5] << 8 | cb[6] << 16 | (u32)cb[7] << 24;
    u64 abits = 0;
    u8 apal[8] = {};
    if (fmt == 0x88) {
        for (int k = 0; k < 6; k++) abits |= (u64)block[2 + k] << (8 * k);
        apal[0] = block[0];
        apal[1] = block[1];
        if (apal[0] > apal[1]) {
            for (int k = 1; k < 7; k++) apal[k + 1] = (u8)(((7 - k) * apal[0] + k * apal[1]) / 7);
        } else {
            for (int k = 1; k < 5; k++) apal[k + 1] = (u8)(((5 - k) * apal[0] + k * apal[1]) / 5);
            apal[6] = 0;
            apal[7] = 255;
        }
    }
    for (int i = 0; i < 16; i++) {
        const u8* p = pal[(bits >> (2 * i)) & 3];
        out[4 * i] = p[0];
        out[4 * i + 1] = p[1];
        out[4 * i + 2] = p[2];
        out[4 * i + 3] = fmt == 0x86 ? p[3]
                         : fmt == 0x87 ? (u8)(((block[i / 2] >> (4 * (i & 1))) & 15) * 17)
                                       : apal[(abits >> (3 * i)) & 7];
    }
}

// One level of a volume into `out`, ready for glTexSubImage3D. Compressed volumes are stored as NVIDIA's VTC:
// groups of 4 slices, with the blocks of one position in the 4 slices next to each other. GL has no such
// format, so they are decoded to RGBA8. Returns the bytes the level takes in guest memory.
u32 read_volume_level(u32 ea, u32 w, u32 h, u32 d, const FmtInfo& fi, u32 base_fmt, std::vector<u8>& out) {
    const u8* src = vm_ptr(ea);
    if (fi.compressed) {
        const u32 bw = (w + 3) / 4, bh = (h + 3) / 4;
        out.assign((size_t)w * h * d * 4, 0);
        u32 base = 0;
        for (u32 z0 = 0; z0 < d; z0 += 4) {
            const u32 slices = std::min(4u, d - z0);
            for (u32 by = 0; by < bh; by++)
                for (u32 bx = 0; bx < bw; bx++)
                    for (u32 j = 0; j < slices; j++) {
                        u8 px[64];
                        decode_dxt_block(src + base + ((by * bw + bx) * slices + j) * fi.bpp, base_fmt, px);
                        for (u32 y = 0; y < 4 && by * 4 + y < h; y++)
                            for (u32 x = 0; x < 4 && bx * 4 + x < w; x++)
                                memcpy(&out[((size_t)(z0 + j) * h * w + (size_t)(by * 4 + y) * w + bx * 4 + x) * 4], &px[(y * 4 + x) * 4], 4);
                    }
            base += bw * bh * slices * fi.bpp;
        }
        return base;
    }
    const u32 lx = log2u(w), ly = log2u(h), lz = log2u(d);
    out.resize((size_t)w * h * d * fi.bpp);
    for (u32 z = 0; z < d; z++)
        for (u32 y = 0; y < h; y++)
            for (u32 x = 0; x < w; x++)
                memcpy(&out[((size_t)z * h * w + (size_t)y * w + x) * fi.bpp], src + (size_t)swizzle_index_3d(x, y, z, lx, ly, lz) * fi.bpp, fi.bpp);
    if (fi.swap == 2)
        for (size_t i = 0; i + 1 < out.size(); i += 2) std::swap(out[i], out[i + 1]);
    else if (fi.swap == 4)
        for (size_t i = 0; i + 3 < out.size(); i += 4) {
            std::swap(out[i], out[i + 3]);
            std::swap(out[i + 1], out[i + 2]);
        }
    return (u32)out.size();
}

u32 level_size(u32 w, u32 h, const FmtInfo& fi, u32 pitch, bool linear, u32 bt) {
    if (fi.compressed) return ((w + 3) / 4) * ((h + 3) / 4) * fi.bpp;
    if (linear) return (pitch ? pitch : (w + 2 * bt) * fi.bpp) * (h + 2 * bt);
    return next_pow2(w + 2 * bt) * next_pow2(h + 2 * bt) * fi.bpp;
}

GLint gl_wrap(u32 w) {
    switch (w) {
    case 1: return GL_REPEAT;
    case 2: return GL_MIRRORED_REPEAT;
    case 3: return GL_CLAMP_TO_EDGE;
    case 4: return GL_CLAMP_TO_BORDER;
    case 5: return GL_CLAMP_TO_EDGE;
    case 6: return GL_MIRROR_CLAMP_TO_EDGE;
    case 7: case 8: return GL_MIRROR_CLAMP_TO_EDGE;
    default: return GL_REPEAT;
    }
}

GLint swz(u32 op, u32 sel, GLint argb_to_gl[4]) {
    if (op == 0) return GL_ZERO;
    if (op == 1) return GL_ONE;
    return argb_to_gl[sel & 3];
}

}  // namespace

// ---- depth surfaces read as 32-bit color ----------------------------------------------------------
// GT6 reads its depth buffer memory back through an A8R8G8B8 texture. In RSX memory a D24S8 texel
// is depth << 8 | stencil, so as ARGB: A = depth bits 23-16, R = bits 15-8, G = bits 7-0, B = stencil.
// Its text is drawn this way: glyph outlines are filled into the stencil (INVERT of bit 7), then
// quads read the stencil back through such a texture for coverage.
static GLuint g_conv_depth_prog, g_conv_stencil_prog, g_conv_fbo, g_conv_vao, g_conv_sampler;
u64 g_depth_view_flip = ~0ull;  // flip count at the first conversion (debug: GT6_DRAWLOG)
float g_tex_scale[16][4];
float g_tex_clamp[16][4];
u64 g_tex_hashed, g_tex_uploaded;
u64 g_tex_watch_ticks, g_tex_watch_calls;  // write-watch queries (diagnostics)

static GLuint conv_link(const char* fs) {
    const char* vs =
        "#version 450\n"
        "void main() { gl_Position = vec4(float((gl_VertexID & 1) * 4 - 1), float((gl_VertexID >> 1) * 4 - 1), 0.0, 1.0); }\n";
    GLuint p = glCreateProgram();
    for (int i = 0; i < 2; i++) {
        GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        const char* src = i ? fs : vs;
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        glAttachShader(p, s);
    }
    glLinkProgram(p);
    return p;
}

static void conv_init() {
    if (g_conv_depth_prog) return;
    g_conv_depth_prog = conv_link(
        "#version 450\n"
        "layout(binding = 15) uniform sampler2D depth_tex;\n"
        "layout(location = 0) out vec4 o;\n"
        "void main() {\n"
        "  uint z = uint(clamp(texelFetch(depth_tex, ivec2(gl_FragCoord.xy), 0).r, 0.0, 1.0) * 16777215.0 + 0.5);\n"
        "  o = vec4(float((z >> 8) & 255u), float(z & 255u), 0.0, float(z >> 16)) / 255.0;\n"
        "}\n");
    g_conv_stencil_prog = conv_link(
        "#version 450\n"
        "layout(binding = 15) uniform usampler2D stencil_tex;\n"
        "layout(location = 0) out vec4 o;\n"
        "void main() {\n"
        "  o = vec4(0.0, 0.0, float(texelFetch(stencil_tex, ivec2(gl_FragCoord.xy), 0).r & 255u) / 255.0, 0.0);\n"
        "}\n");
    glGenFramebuffers(1, &g_conv_fbo);
    glGenVertexArrays(1, &g_conv_vao);
    // stencil reads are integer fetches: the texture must not be linearly filtered
    glGenSamplers(1, &g_conv_sampler);
    glSamplerParameteri(g_conv_sampler, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glSamplerParameteri(g_conv_sampler, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
}

static void depth_to_color(Surface* s, u32 w, u32 h) {
    w = std::min(w, s->w);
    h = std::min(h, s->h);
    // one view per surface, as big as the surface; only the part read since the last write is converted
    if (s->color_view && s->view_w == s->w && s->view_h == s->h) {
        if (s->view_gen == s->gen && s->conv_w >= w && s->conv_h >= h) return;
    } else {
        if (s->color_view) glDeleteTextures(1, &s->color_view);
        glGenTextures(1, &s->color_view);
        glBindTexture(GL_TEXTURE_2D, s->color_view);
        glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, res_px(s->scale, s->w), res_px(s->scale, s->h));
        s->view_w = s->w;
        s->view_h = s->h;
        s->view_gen = ~0ull;
    }
    if (s->view_gen == s->gen) {
        w = std::max(w, s->conv_w);
        h = std::max(h, s->conv_h);
    }
    s->conv_w = w;
    s->conv_h = h;
    conv_init();
    // on the RSX this is a plain memory read: it adds nothing to the occlusion count
    zq_pause(true);
    glBindFramebuffer(GL_FRAMEBUFFER, g_conv_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s->color_view, 0);
    GLenum buf = GL_COLOR_ATTACHMENT0;
    glDrawBuffers(1, &buf);
    glViewport(0, 0, res_px(s->scale, w), res_px(s->scale, h));
    glDisable(GL_SCISSOR_TEST);
    glDisablei(GL_BLEND, 0);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE);
    glActiveTexture(GL_TEXTURE0 + 15);
    glBindTexture(GL_TEXTURE_2D, s->tex);
    glBindSampler(15, g_conv_sampler);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_NONE);
    glBindVertexArray(g_conv_vao);
    // depth into A, R, G
    glColorMaski(0, 1, 1, s->fmt == 2 ? 0 : 1, 1);
    glUseProgram(g_conv_depth_prog);
    glTexParameteri(GL_TEXTURE_2D, 0x90EA /*DEPTH_STENCIL_TEXTURE_MODE*/, 0x1902 /*DEPTH_COMPONENT*/);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (s->fmt == 2) {  // D24S8: stencil into B
        glColorMaski(0, 0, 0, 1, 0);
        glUseProgram(g_conv_stencil_prog);
        glTexParameteri(GL_TEXTURE_2D, 0x90EA, 0x1901 /*STENCIL_INDEX*/);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glTexParameteri(GL_TEXTURE_2D, 0x90EA, 0x1902);
    }
    glBindSampler(15, 0);
    g_bound_sampler[15] = 0;
    glColorMaski(0, 1, 1, 1, 1);
    glActiveTexture(GL_TEXTURE0);
    g_bound_program = 0;
    zq_pause(false);
    s->view_gen = s->gen;
    if (g_depth_view_flip == ~0ull) {
        g_depth_view_flip = rsx::g_gcm.flips;
        rsx::g_gcm.first_text_us = host_time_us();
    }
    static int logged;
    if (logged++ < 5) LOGI("RSX: depth surface %08x read as color (%ux%u, gen %llu)", s->addr, w, h, (unsigned long long)s->gen);
}

// Wide and quick (rows and vertex data, several MB a frame): 64 bytes a step in four lanes of 64-bit products, as
// XXH3 does, then folded. Only ever compared with itself.
u64 mem_hash(const u8* p, size_t n) {
    if (n < 128) return fnv(p, n);
    const __m256i k0 = _mm256_set_epi64x(0x1cad21f72c81017cull, 0xdb979083e96dd4deull, 0x78e5c0cc4ee679cbull, 0xbe4ba423396cfeb8ull);
    const __m256i k1 = _mm256_set_epi64x(0x7c01812cf721ad1cull, 0xded46de9839097dbull, 0xcb79e64eccc0e578ull, 0xb8fe6c3923a44bbeull);
    __m256i a0 = _mm256_set1_epi64x((long long)(0x9E3779B185EBCA87ull ^ n)), a1 = _mm256_set1_epi64x((long long)0xC2B2AE3D27D4EB4Full);
    size_t i = 0;
    for (; i + 64 <= n; i += 64) {
        const __m256i d0 = _mm256_loadu_si256((const __m256i*)(p + i)), d1 = _mm256_loadu_si256((const __m256i*)(p + i + 32));
        const __m256i x0 = _mm256_xor_si256(d0, k0), x1 = _mm256_xor_si256(d1, k1);
        a0 = _mm256_add_epi64(_mm256_add_epi64(a0, _mm256_shuffle_epi32(d0, 0x4E)), _mm256_mul_epu32(x0, _mm256_srli_epi64(x0, 32)));
        a1 = _mm256_add_epi64(_mm256_add_epi64(a1, _mm256_shuffle_epi32(d1, 0x4E)), _mm256_mul_epu32(x1, _mm256_srli_epi64(x1, 32)));
    }
    alignas(32) u64 l[8];
    _mm256_store_si256((__m256i*)l, a0);
    _mm256_store_si256((__m256i*)(l + 4), a1);
    u64 h = fnv(p + i, n - i);
    for (int k = 0; k < 8; k++) h = (h ^ l[k]) * 0x100000001b3ull ^ (h >> 29);
    return h;
}

void textures_prepare(u32 units) {
    for (int u = 0; u < 16; u++) {
        u32 b = 0x1A00 + u * 32;
        if (!(units >> u & 1) || !(reg(b + 12) >> 31)) continue;
        u32 fmtreg = reg(b + 4), code = (fmtreg >> 8) & 0xFF, base_fmt = code & 0x9F;
        if (base_fmt >= 0x90 && base_fmt <= 0x94) continue;  // depth formats, and X16 (read directly)
        u32 ea = (fmtreg & 3) == 2 ? rsx::io_to_ea(reg(b)) : rsx::LOCAL_BASE + reg(b);
        Surface* s = find_surface(ea);
        if (s && s->depth) {
            ms_before_read(s);
            depth_to_color(s, reg(b + 24) >> 16, reg(b + 24) & 0xFFFF);
        }
    }
}

// Guest memory written by the GPU front end (2D engines, copies): textures overlapping it are
// re-hashed on their next use. Ranges written one after another merge, so streams of small writes
// stay one entry. (CPU writes are caught by hashing every texture once per frame.)
void texture_invalidate(u32 addr, u32 size) {
    if (!size) size = 1;
    g_dirty_gen++;
    if (!g_dirty.empty()) {
        Dirty& d = g_dirty.back();
        if (addr <= d.hi && addr + size >= d.lo) {
            d.lo = std::min(d.lo, addr);
            d.hi = std::max(d.hi, addr + size);
            d.gen = g_dirty_gen;
            return;
        }
    }
    if (g_dirty.size() >= 4096) {  // too many separate ranges: re-hash everything instead
        g_dirty.clear();
        g_frame++;
        return;
    }
    g_dirty.push_back({addr, addr + size, g_dirty_gen});
}

// The GL swizzle for a texture's component remap (SET_TEXTURE_CONTROL1), on the bound texture.
static void set_remap(GLenum target, u32 remap, u32 base_fmt) {
    GLint argb_to_gl[4] = {GL_ALPHA, GL_RED, GL_GREEN, GL_BLUE};
    if (base_fmt == 0x81) argb_to_gl[0] = argb_to_gl[1] = argb_to_gl[2] = argb_to_gl[3] = GL_RED;
    if (base_fmt == 0x8B) { argb_to_gl[2] = GL_RED; argb_to_gl[3] = GL_GREEN; argb_to_gl[0] = GL_ONE; argb_to_gl[1] = GL_ONE; }
    if (base_fmt == 0x94) argb_to_gl[1] = argb_to_gl[2] = argb_to_gl[3] = GL_RED;
    if (base_fmt == 0x9E) argb_to_gl[0] = GL_ONE;
    GLint sw[4] = {swz((remap >> 10) & 3, (remap >> 2) & 3, argb_to_gl), swz((remap >> 12) & 3, (remap >> 4) & 3, argb_to_gl),
                   swz((remap >> 14) & 3, (remap >> 6) & 3, argb_to_gl), swz((remap >> 8) & 3, remap & 3, argb_to_gl)};
    glTexParameteriv(target, GL_TEXTURE_SWIZZLE_RGBA, sw);
}

// A guest texture over render-target memory that the surface's GL texture cannot stand for: a cube, mip
// levels stacked below each other in memory, or a part starting inside the surface. GT6 renders all of
// these itself (its environment cube, the crowd's atlas, the planar reflection). Each is a GL texture of its
// own, copied again whenever the surface has been drawn to.
struct RtView {
    GLuint tex = 0, src = 0;
    u64 src_gen = ~0ull;
    u32 remap = ~0u;
};
static std::map<std::tuple<u32, u32, u32, u32, bool>, RtView> g_rt_views;

// Leaves the view bound and returns it, or 0 if its rows do not all lie inside the surface.
static GLuint rt_view(Surface* s, u32 ea, u32 ox, u32 oy, u32 w, u32 h, u32 mips, bool cube, u32 bt, u32 remap, u32 base_fmt) {
    u32 face_rows = 0;
    for (u32 l = 0; l < mips; l++) face_rows += std::max(1u, h >> l) + 2 * bt;
    const u32 faces = cube ? 6 : 1;
    if (ox + w + 2 * bt > s->w || (u64)oy + (u64)faces * face_rows > s->h) return 0;
    compose_subsurfaces(s);
    RtView& v = g_rt_views[std::make_tuple(ea, w, h, mips, cube)];
    const GLenum target = cube ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    if (!v.tex) {
        glGenTextures(1, &v.tex);
        glBindTexture(target, v.tex);
        glTexStorage2D(target, mips, surface_gl_format(s), w, h);
        glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, mips - 1);
    }
    glBindTexture(target, v.tex);
    if (v.src != s->tex || v.src_gen != s->gen) {
        for (u32 f = 0; f < faces; f++) {
            u32 row = oy + f * face_rows;
            for (u32 l = 0; l < mips; l++) {
                const u32 lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
                if (s->scale == 1.0f)
                    glCopyImageSubData(s->tex, GL_TEXTURE_2D, 0, ox + bt, row + bt, 0, v.tex, target, l, 0, 0, f, lw, lh, 1);
                else
                    scaled_blit(s->tex, res_px(s->scale, ox + bt), res_px(s->scale, row + bt), res_px(s->scale, ox + bt + lw),
                                res_px(s->scale, row + bt + lh), v.tex, cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D, l,
                                0, 0, lw, lh);
                row += lh + 2 * bt;
            }
        }
        v.src = s->tex;
        v.src_gen = s->gen;
    }
    if (v.remap != remap) {
        set_remap(target, remap, base_fmt);
        v.remap = remap;
    }
    return v.tex;
}

GLuint texture_bind(int unit, bool vertex_texture, int* dim_out, bool* shadow_out) {
    (void)vertex_texture;
    u32 b = 0x1A00 + unit * 32;
    u32 offset = reg(b), fmtreg = reg(b + 4), addr = reg(b + 8), ctrl0 = reg(b + 12), remap = reg(b + 16),
        filter = reg(b + 20), rect = reg(b + 24);
    u32 ctrl3 = reg(0x1840 + 4 * unit);
    u32 loc = fmtreg & 3;
    u32 ea = loc == 2 ? rsx::io_to_ea(offset) : rsx::LOCAL_BASE + offset;
    bool cube = (fmtreg >> 2) & 1;
    u32 code = (fmtreg >> 8) & 0xFF;
    bool linear = (code & 0x20) != 0;
    u32 base_fmt = code & 0x9F;
    u32 mips = std::max<u32>(1, fmtreg >> 16);
    u32 w = rect >> 16, h = rect & 0xFFFF;
    u32 pitch = ctrl3 & 0xFFFFF;
    if (dim_out) *dim_out = cube ? 1 : 0;
    if (shadow_out) *shadow_out = false;
    if (!ea || !w || !h) return 0;
    if (loc == 2 && readbacks_pending()) complete_readbacks();  // it may read an earlier copy's result

    GLuint tex = 0;
    const bool volume = !cube && ((fmtreg >> 4) & 0xF) == 3;
    const u32 vol_d = volume ? std::max(1u, ctrl3 >> 20) : 1;
    GLenum target = cube ? GL_TEXTURE_CUBE_MAP : volume ? GL_TEXTURE_3D : GL_TEXTURE_2D;
    // A render surface is used directly only when it is read as the same kind of data: memory
    // that served as a depth buffer can later hold something else the CPU/SPU wrote (GT6 keeps
    // its glyph cache there), which only guest memory has.
    bool depth_tex = base_fmt >= 0x90 && base_fmt <= 0x93;
    {  // debug: GT6_WHITE_TEX=<ea hex>[,<ea>...]: those textures read as opaque white
        static const char* wt = getenv("GT6_WHITE_TEX");
        if (wt && strstr(wt, [&] { static char b[16]; snprintf(b, sizeof(b), "%08x", ea); return b; }())) {
            static GLuint white;
            if (!white) {
                u32 px = 0xFFFFFFFF;
                glGenTextures(1, &white);
                glBindTexture(GL_TEXTURE_2D, white);
                glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 1, 1);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &px);
            }
            glBindTexture(GL_TEXTURE_2D, white);
            g_tex_scale[unit][0] = g_tex_scale[unit][1] = 1.0f;
            return white;
        }
    }
    Surface* s = find_surface(ea);
    // Render targets are all linear (SET_SURFACE_FORMAT type 1): a swizzled texture at one's address only
    // shares the memory. (GT6's "no shadow" dummy is a 1x1 swizzled texture at offset 0 whose remap makes
    // it constant 1; taken for the display buffer it put shadows on the mirror's road.)
    if (s && (!linear || volume)) s = nullptr;
    if (s && !s->depth && !depth_tex) {  // color targets of several formats here: the one this texture's texels fit
        FmtInfo tfi;
        if (fmt_info(base_fmt, &tfi) && !tfi.compressed) {
            s = find_surface_for(ea, tfi.bpp, false);
            // None fits: read the memory as the texture says. (GT6's "no shadow" is a 1x1 X16 texture at
            // local offset 0, the display buffer: as raw bytes it reads ~1.0, lit; sampling the A8R8G8B8
            // surface instead gave near-black patches on the road.)
            if (s && surface_bpp(s->fmt, false) != tfi.bpp) s = nullptr;
        }
        // A texture wider than the copy that made this surface: GT6 copies 1024 columns at a time, so the rest is a
        // surface of its own at +1024. Grown, the next sync copies that part in. (Sampled as it was, the car pictures
        // repeated column 1023 to their right edge.)
        if (s && s == find_surface(ea) && !s->depth && !cube && mips == 1 && w > s->w && s->pitch == pitch && (u64)w * surface_bpp(s->fmt, false) <= pitch &&
            !texture_is_attached(s->tex))
            s = get_surface(ea, s->fmt, false, w, std::max(h, s->h), s->pitch);
    }
    // Cubes and mip chains the game renders, and parts starting inside a surface (see RtView)
    GLuint view = 0;
    if (linear && !volume && !depth_tex && base_fmt != 0x94) {
        FmtInfo tfi;
        const u32 bt = (fmtreg & 8) ? 0 : 1;
        if (s && !s->depth) {
            if ((cube || mips > 1) && s->pitch == pitch) {
                ms_before_read(s);
                sync_surface_from_memory(s);
                view = rt_view(s, ea, 0, 0, w, h, mips, cube, bt, remap, base_fmt);
                if (!view) s = nullptr;  // not all of it was rendered: read the memory
            } else if (cube) {
                s = nullptr;
            }
        } else if (!s && fmt_info(base_fmt, &tfi) && !tfi.compressed) {
            u32 ix = 0, iy = 0;
            Surface* c = find_surface_at(ea, &ix, &iy);
            if (c && ix == 0 && c->pitch == pitch && surface_bpp(c->fmt, false) == tfi.bpp) {
                ms_before_read(c);
                sync_surface_from_memory(c);
                view = rt_view(c, ea, 0, iy, w, h, mips, cube, bt, remap, base_fmt);
            }
        }
    }
    // A 16-bit depth buffer read as X16 (GT6's shadow maps, filtered in the shader): sampling the depth
    // texture without comparison gives the same normalized value.
    bool depth_as_x16 = s && s->depth && base_fmt == 0x94;
    static const char* x16v = getenv("GT6_X16_CONST");  // debug: X16 depth reads give this value instead
    if (depth_as_x16 && x16v) {
        static GLuint one;
        if (!one) {
            float v = (float)atof(x16v);
            glGenTextures(1, &one);
            glBindTexture(GL_TEXTURE_2D, one);
            glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32F, 1, 1);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RED, GL_FLOAT, &v);
        }
        glBindTexture(GL_TEXTURE_2D, one);
        g_tex_scale[unit][0] = g_tex_scale[unit][1] = 1.0f;
        return one;
    }
    if (view) {
        tex = view;
    } else if (s && (s->depth == depth_tex || depth_as_x16)) {
        ms_before_read(s);
        sync_surface_from_memory(s);  // (and copies in targets drawn inside it)
        tex = s->tex;  // render-to-texture
        target = GL_TEXTURE_2D;
        glBindTexture(GL_TEXTURE_2D, tex);
        if (!s->depth && s->remap != remap) {  // (drawing to it and copying from it ignore the swizzle)
            set_remap(GL_TEXTURE_2D, remap, base_fmt);
            s->remap = remap;
        }
        g_tex_scale[unit][0] = (float)w / s->w;
        g_tex_scale[unit][1] = (float)h / s->h;
        g_tex_scale[unit][3] = s->scale;
        // A clamping texture over part of a bigger target stops at its own edge, not the target's
        // (GT6's glare blurs read past their area otherwise). Wrap 3 clamp to edge, 4 border, 5 clamp.
        u32 ws = addr & 0xF, wt = (addr >> 8) & 0xF;
        if (ws >= 3 && ws <= 5 && w < s->w) {
            g_tex_clamp[unit][0] = 0.5f / s->w;
            g_tex_clamp[unit][2] = (w - 0.5f) / s->w;
        }
        if (wt >= 3 && wt <= 5 && h < s->h) {
            g_tex_clamp[unit][1] = 0.5f / s->h;
            g_tex_clamp[unit][3] = (h - 0.5f) / s->h;
        }
    } else if (s && s->depth && s->color_view && s->view_w == s->w && s->view_h == s->h) {
        tex = s->color_view;  // depth buffer read as color (prepared by textures_prepare)
        target = GL_TEXTURE_2D;
        glBindTexture(GL_TEXTURE_2D, tex);
        g_tex_scale[unit][0] = (float)w / s->view_w;
        g_tex_scale[unit][1] = (float)h / s->view_h;
        g_tex_scale[unit][3] = s->scale;
        GLint sw[4] = {GL_RED, GL_GREEN, GL_BLUE, GL_ALPHA};
        GLint argb_to_gl[4] = {GL_ALPHA, GL_RED, GL_GREEN, GL_BLUE};
        sw[0] = swz((remap >> 10) & 3, (remap >> 2) & 3, argb_to_gl);
        sw[1] = swz((remap >> 12) & 3, (remap >> 4) & 3, argb_to_gl);
        sw[2] = swz((remap >> 14) & 3, (remap >> 6) & 3, argb_to_gl);
        sw[3] = swz((remap >> 8) & 3, remap & 3, argb_to_gl);
        glTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_RGBA, sw);
    } else {
        FmtInfo fi;
        if (!fmt_info(base_fmt, &fi)) {
            static u32 warned[256];
            if (!warned[base_fmt]++) LOGW("RSX: texture format 0x%02x not supported", base_fmt);
            return 0;
        }
        u32 faces = cube ? 6 : 1;
        u32 total = 0;
        const u32 bt = (fmtreg & 8) ? 0 : (linear ? 1 : 4);
        for (u32 f = 0; f < faces; f++) {
            for (u32 l = 0; l < mips; l++)
                total += level_size(std::max(1u, w >> l), std::max(1u, h >> l), fi, pitch, linear, bt);
            if (cube && !linear) total = (total + 127) & ~127u;
        }
        if (volume) {
            total = 0;
            for (u32 l = 0; l < mips; l++)
                total += level_size(std::max(1u, w >> l), std::max(1u, h >> l), fi, pitch, false, 0) * std::max(1u, vol_d >> l);
        }
        u64 key = (u64)ea << 32 ^ (u64)code << 24 ^ (u64)w << 12 ^ h ^ ((u64)mips << 56) ^ ((u64)cube << 62) ^
                  (volume ? (u64)vol_d * 0x9E3779B97F4A7C15ull : 0);
        TexEntry& e = g_tex[key];
        bool upload = !e.tex;
        bool invalidated = e.checked_gen != g_dirty_gen && dirty_since(ea, ea + total, e.checked_gen);
        if (e.checked_frame != g_frame || upload || invalidated) {
            // hashed again only when its pages were written since (write watch): most textures never change
            LARGE_INTEGER q0, q1;
            QueryPerformanceCounter(&q0);
            bool watched = vm::any_written(ea, total);
            if (watched) {
                pages_written(ea, total);  // (for other textures over these pages)
                vm::forget_writes(ea, total);
            }
            bool written = upload || invalidated || watched || pages_newest(ea, total) > e.page_gen;
            QueryPerformanceCounter(&q1);
            g_tex_watch_ticks += q1.QuadPart - q0.QuadPart;
            g_tex_watch_calls++;
            if (written) {
                btnicons_prepare(ea, w, h, base_fmt, mips, pitch, total);
                u64 hsh = fnv(vm_ptr(ea), std::min<u32>(total, 64u << 20));
                g_tex_hashed += std::min<u32>(total, 64u << 20);
                if (hsh != e.hash) upload = true;
                e.hash = hsh;
                e.page_gen = g_page_counter;
            }
            e.checked_frame = g_frame;
        }
        e.checked_gen = g_dirty_gen;
        if (!e.tex) {
            glGenTextures(1, &e.tex);
            glBindTexture(target, e.tex);
            if (volume) glTexStorage3D(target, mips, fi.compressed ? GL_RGBA8 : fi.ifmt, w, h, vol_d);
            else glTexStorage2D(target, mips, fi.ifmt, w, h);
        }
        glBindTexture(target, e.tex);
        if (upload && volume) {
            g_tex_uploaded += total;
            std::vector<u8> buf;
            u32 a = ea;
            for (u32 l = 0; l < mips; l++) {
                const u32 lw = std::max(1u, w >> l), lh = std::max(1u, h >> l), ld = std::max(1u, vol_d >> l);
                a += read_volume_level(a, lw, lh, ld, fi, base_fmt, buf);
                glTexSubImage3D(target, l, 0, 0, 0, lw, lh, ld, fi.compressed ? GL_RGBA : fi.fmt,
                                fi.compressed ? GL_UNSIGNED_BYTE : fi.type, buf.data());
            }
        } else if (upload) {
            g_tex_uploaded += total;
            std::vector<u8> buf;
            u32 a = ea;
            for (u32 f = 0; f < faces; f++) {
                for (u32 l = 0; l < mips; l++) {
                    u32 lw = std::max(1u, w >> l), lh = std::max(1u, h >> l);
                    read_level(a, lw, lh, pitch, linear, fi, buf, bt);
                    GLenum t = cube ? GL_TEXTURE_CUBE_MAP_POSITIVE_X + f : GL_TEXTURE_2D;
                    if (fi.compressed)
                        glCompressedTexSubImage2D(t, l, 0, 0, lw, lh, fi.ifmt, (GLsizei)buf.size(), buf.data());
                    else
                        glTexSubImage2D(t, l, 0, 0, lw, lh, fi.fmt, fi.type, buf.data());
                    a += level_size(lw, lh, fi, pitch, linear, bt);
                }
                if (cube && !linear) a = (a + 127) & ~127u;
            }
        }
        tex = e.tex;
        if (e.remap != remap) {  // component remap (ARGB selectors) -> GL swizzle, set when it changes
            e.remap = remap;
            set_remap(target, remap, base_fmt);
            glTexParameteri(target, GL_TEXTURE_MAX_LEVEL, mips - 1);
        }
    }
    // sampler state: one sampler object per distinct state, so a bind is a single glBindSampler
    u32 minf = (filter >> 16) & 7, magf = (filter >> 24) & 7;
    u32 zf = depth_tex ? addr >> 28 : 0;  // depth comparison only for depth formats
    // The texture's LOD range and bias (min and max in control0, 4.8 fixed point; bias in the filter
    // register, signed 1.4.8) and its maximum anisotropy. GT6 relies on the range: its track-line atlas
    // has yellow paint next to white and stops at LOD 3, before the two mix (without it, white lines
    // turned yellow in the distance). A single level has no levels to choose from.
    const u32 lod_range = mips > 1 ? (ctrl0 >> 7) & 0xFFFFFF : 0, lod_bias = mips > 1 ? filter & 0x1FFF : 0;
    // (raised to the player's anisotropic filtering setting for mipmapped colour textures)
    const u32 aniso = aniso_index((ctrl0 >> 4) & 7, mips > 1 && minf >= 3 && minf <= 6, zf != 0);
    // SET_TEXTURE_BORDER_COLOR (A8R8G8B8) is what border-clamped reads past the edge return. GT6's shadow
    // map has a white border: everything beyond the map's reach is lit. (GL's default, transparent
    // black, put hard-edged shadows on the road beyond the map's near and far edges.)
    // A cube that stores border texels holds what the neighbouring faces have at their edges, which is
    // what seamless filtering reads.
    const bool stored_border = !(fmtreg & 8);
    bool border = !stored_border && ((addr & 0xF) == 4 || ((addr >> 8) & 0xF) == 4 || ((addr >> 16) & 0xF) == 4);
    u32 border_color = border ? reg(0x1A1C + unit * 32) : 0;
    SamplerKey skey;
    skey.a = minf | (mips <= 1) << 3 | (magf == 1) << 4 | (addr & 0xF) << 5 | ((addr >> 8) & 0xF) << 9 |
             ((addr >> 16) & 0xF) << 13 | zf << 17 | (u64)border << 21 | (u64)aniso << 22 | (u64)(stored_border && cube) << 25 |
             (u64)border_color << 32;
    skey.b = lod_range | (u64)lod_bias << 24;
    GLuint& smp = g_sampler_cache[skey];
    if (!smp) {
        glGenSamplers(1, &smp);
        static const GLint min_tab[] = {GL_LINEAR, GL_NEAREST, GL_LINEAR, GL_NEAREST_MIPMAP_NEAREST, GL_LINEAR_MIPMAP_NEAREST,
                                        GL_NEAREST_MIPMAP_LINEAR, GL_LINEAR_MIPMAP_LINEAR, GL_LINEAR};
        GLint mn = min_tab[minf];
        glSamplerParameteri(smp, GL_TEXTURE_MIN_FILTER, mn);
        glSamplerParameteri(smp, GL_TEXTURE_MAG_FILTER, magf == 1 ? GL_NEAREST : GL_LINEAR);
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_S, gl_wrap(addr & 0xF));
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_T, gl_wrap((addr >> 8) & 0xF));
        glSamplerParameteri(smp, GL_TEXTURE_WRAP_R, gl_wrap((addr >> 16) & 0xF));
        if (mips > 1) {
            glSamplerParameterf(smp, GL_TEXTURE_MIN_LOD, (lod_range >> 12) / 256.0f);
            glSamplerParameterf(smp, GL_TEXTURE_MAX_LOD, (lod_range & 0xFFF) / 256.0f);
            glSamplerParameterf(smp, GL_TEXTURE_LOD_BIAS, ((s32)(lod_bias << 19) >> 19) / 256.0f);
        }
        if (stored_border && cube) glSamplerParameteri(smp, GL_TEXTURE_CUBE_MAP_SEAMLESS, GL_TRUE);
        static const GLfloat max_aniso[8] = {1, 2, 4, 6, 8, 10, 12, 16};
        glSamplerParameterf(smp, GL_TEXTURE_MAX_ANISOTROPY, max_aniso[aniso]);
        static const bool no_border = getenv("GT6_NO_BORDER_COLOR") != nullptr;  // debug: GL's default border
        if (border && !no_border) {
            const GLfloat bc[4] = {((border_color >> 16) & 0xFF) / 255.0f, ((border_color >> 8) & 0xFF) / 255.0f,
                                   (border_color & 0xFF) / 255.0f, (border_color >> 24) / 255.0f};
            glSamplerParameterfv(smp, GL_TEXTURE_BORDER_COLOR, bc);
        }
        if (zf) {
            static const bool no_shadow = getenv("GT6_NO_SHADOWMAP") != nullptr;  // debug: every compare passes
            glSamplerParameteri(smp, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
            // The RSX compares the texel with the reference (texel GEQUAL r: GT6's light glows, drawn with the depth test
            // off, are kept where the depth buffer is at or behind the light), OpenGL the reference with the texel: the
            // same function with its operands swapped. (Taken as it was, every glow behind a wall showed and every one in
            // plain view was hidden.) The functions are in the same order in both.
            static const GLenum swapped[8] = {GL_NEVER, GL_GREATER, GL_EQUAL, GL_GEQUAL, GL_LESS, GL_NOTEQUAL, GL_LEQUAL, GL_ALWAYS};
            glSamplerParameteri(smp, GL_TEXTURE_COMPARE_FUNC, no_shadow ? GL_ALWAYS : swapped[zf & 7]);
        }
    }
    if (g_bound_sampler[unit] != smp) {
        glBindSampler(unit, smp);
        g_bound_sampler[unit] = smp;
    }
    return tex;
}

void texture_new_frame() {
    g_frame++;  // every texture is re-hashed on its first use in a frame
    g_dirty.clear();
}

}  // namespace glr
