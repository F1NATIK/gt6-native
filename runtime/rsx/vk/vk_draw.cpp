// NV4097 draw path for Vulkan: transform program/constant uploads, vertex fetch, state, draws. Follows gl_draw.cpp
// function by function; the vertex decode and its cache are the same.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>

#include <immintrin.h>

#include "core/memory.h"
#include "rsx/res_passes.h"
#include "rsx/rsx.h"
#include "rsx/vk/vk_renderer.h"

namespace vkr {
extern u32 g_phone_vp[4];  // vk_renderer.cpp: the mirror pass's drawn rectangle (x0, y0, x1, y1), for the phone

static u32 g_vp_ucode[512 * 4];
static u32 g_vp_cursor;
static u32 g_vp_consts[468 * 4];
static u32 g_vc_cursor;
static u32 g_prim;
struct Range {
    u32 first, count;
};
static std::vector<Range> g_ranges;
static bool g_indexed;
static std::vector<u32> g_inline;
static std::vector<u32> g_immediate_idx;
static float g_attr_cur[16][4];
static std::vector<float> g_imm_verts;
static bool g_in_begin_end;

static void clear_draw() {
    g_ranges.clear();
    g_inline.clear();
    g_immediate_idx.clear();
    g_imm_verts.clear();
}

static bool vertex_data_method(u32 r, u32 arg) {
    int a, n;   // attribute, components of the format
    int c0, nc;  // components this write sets
    float v[4];
    if (r >= 0x1C00 && r < 0x1D00) {  // 4F
        a = (r - 0x1C00) >> 4, n = 4, c0 = (r >> 2) & 3, nc = 1;
    } else if (r >= 0x1880 && r < 0x1900) {  // 2F
        a = (r - 0x1880) >> 3, n = 2, c0 = (r >> 2) & 1, nc = 1;
    } else if (r >= 0x1500 && r < 0x1600 && (r & 0xC) != 0xC) {  // 3F: 16 bytes per attribute, the fourth word unused
        a = (r - 0x1500) >> 4, n = 3, c0 = (r >> 2) & 3, nc = 1;
    } else if (r >= 0x1E40 && r < 0x1E80) {  // 1F
        a = (r - 0x1E40) >> 2, n = 1, c0 = 0, nc = 1;
    } else if (r >= 0x1900 && r < 0x1940) {  // 2S
        a = (r - 0x1900) >> 2, n = 2, c0 = 0, nc = 2;
        v[0] = (float)(s16)(arg & 0xFFFF), v[1] = (float)(s16)(arg >> 16);
    } else if (r >= 0x1940 && r < 0x1980) {  // 4UB, normalized
        a = (r - 0x1940) >> 2, n = 4, c0 = 0, nc = 4;
        for (int c = 0; c < 4; c++) v[c] = ((arg >> (8 * c)) & 0xFF) / 255.0f;
    } else if (r >= 0x1980 && r < 0x1A00) {  // 4S
        a = (r - 0x1980) >> 3, n = 4, c0 = 2 * ((r >> 2) & 1), nc = 2;
        v[c0] = (float)(s16)(arg & 0xFFFF), v[c0 + 1] = (float)(s16)(arg >> 16);
    } else {
        return false;
    }
    if (nc == 1) memcpy(&v[c0], &arg, 4);
    float* cur = g_attr_cur[a];
    for (int c = c0; c < c0 + nc; c++) cur[c] = v[c];
    for (int c = n; c < 4; c++) cur[c] = c == 3 ? 1.0f : 0.0f;
    if (a == 0 && c0 + nc == n && g_in_begin_end) g_imm_verts.insert(g_imm_verts.end(), &g_attr_cur[0][0], &g_attr_cur[0][0] + 64);
    return true;
}

void draw_init() {}

bool draw_logging() { return false; }

// ---- programs ---------------------------------------------------------------------------------------
static u64 fnv(const void* p, size_t n, u64 h = 0xcbf29ce484222325ull) {
    const u8* b = (const u8*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

static std::unordered_map<u64, ProgramInfo> g_prog_cache;
struct VpSource {
    std::string glsl;
    u32 outputs = 0, inputs = 0;
};
static std::unordered_map<u64, VpSource> g_vp_sources;
static u64 g_cur_ph;
static const ProgramInfo* g_cur_prog;
static u32 g_cur_vp_outputs, g_cur_fp_addr;
static u32 g_cur_fp_units = 0xFFFF;
static u32 g_cur_vp_inputs = 0xFFFF;
static glr::FpKey g_cur_fp_key;
static bool g_zminmax_written;
static u32 zminmax_control() { return g_zminmax_written ? reg(0x1D78) : 1; }

static const ProgramInfo* get_program() {
    u32 start = reg(0x1EA0);
    u32 n = 0;
    while (start + n < 512) {
        n++;
        if (g_vp_ucode[(start + n - 1) * 4 + 3] & 1) break;
    }
    u64 vh = fnv(&g_vp_ucode[start * 4], n * 16, start);
    u32 sp = reg(0x08E4);
    u32 fp_addr = (sp & 3) == 2 ? rsx::io_to_ea(sp & ~3u) : rsx::LOCAL_BASE + (sp & ~3u);
    glr::FpKey key;
    key.addr = fp_addr;
    key.control = reg(0x1D60);
    for (int u = 0; u < 16; u++) {
        u32 fmt = reg(0x1A04 + u * 32);
        u32 dim = (fmt >> 4) & 0xF;
        bool cube = (fmt >> 2) & 1;
        u32 code = cube ? 1 : dim == 3 ? 2 : dim == 1 ? 3 : 0;
        key.tex_dims |= code << (u * 2);
        u32 tf = (fmt >> 8) & 0x9F;
        bool depth_fmt = tf == 0x90 || tf == 0x91 || tf == 0x92 || tf == 0x93;
        u32 zfunc = reg(0x1A08 + u * 32) >> 28;
        if (depth_fmt && zfunc) key.tex_shadow |= 1u << u;
        if ((fmt >> 8) & 0x40) key.tex_unnorm |= 1u << u;
    }
    u32 units = 0;
    u64 fh = glr::fp_ucode_hash(vm_ptr(fp_addr), 0xcbf29ce484222325ull ^ key.control, nullptr, &units);
    u32 dims_mask = 0;
    for (int u = 0; u < 16; u++)
        if (units >> u & 1) dims_mask |= 3u << (u * 2);
    key.tex_dims &= dims_mask;
    key.tex_shadow &= units;
    key.tex_unnorm &= units;
    fh = (fh ^ ((u64)key.tex_dims << 32) ^ key.tex_shadow ^ ((u64)key.tex_unnorm << 48)) * 0x100000001b3ull;
    if (g_prim == 1 && (reg(0x1EE8) & 1)) {
        key.sprite = reg(0x1EE8);
        fh = (fh ^ key.sprite) * 0x100000001b3ull;
    }
    g_cur_fp_addr = fp_addr;
    g_cur_fp_units = units;
    g_cur_fp_key = key;
    u64 ph = vh * 31 + fh;
    g_cur_ph = ph;
    auto it = g_prog_cache.find(ph);
    if (it == g_prog_cache.end()) {
        auto vi = g_vp_sources.find(vh);
        if (vi == g_vp_sources.end()) {
            glr::VpInfo info;
            std::string src = glr::vp_to_glsl(g_vp_ucode, start, &info);
            vi = g_vp_sources.emplace(vh, VpSource{vk_vertex_glsl(std::move(src), info.inputs_read), info.outputs_written, info.inputs_read}).first;
        }
        ProgramInfo p;
        p.vs = vi->second.glsl;
        p.vp_outputs = vi->second.outputs;
        p.vp_inputs = vi->second.inputs;
        u32 fp_size = 0;
        p.fs = vk_fragment_glsl(glr::fp_to_glsl(vm_ptr(fp_addr), key, &fp_size));
        pipeline_record(ph, start, n * 4, &g_vp_ucode[start * 4], fp_size, vm_ptr(fp_addr), key, p.vp_outputs, p.vp_inputs);
        it = g_prog_cache.emplace(ph, std::move(p)).first;
    }
    g_cur_vp_outputs = it->second.vp_outputs;
    g_cur_vp_inputs = it->second.vp_inputs;
    g_cur_prog = &it->second;
    return g_cur_prog;
}

// ---- vertex fetch (as gl_draw.cpp) ---------------------------------------------------------------------
static inline float half_to_float(u16 h) {
    u32 s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    u32 f;
    if (e == 0) {
        if (m == 0) f = s << 31;
        else {
            while (!(m & 0x400)) {
                m <<= 1;
                e--;
            }
            e++;
            m &= ~0x400u;
            f = (s << 31) | ((e + 112) << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | 0x7F800000 | (m << 13);
    } else {
        f = (s << 31) | ((e + 112) << 23) | (m << 13);
    }
    float r;
    memcpy(&r, &f, 4);
    return r;
}

static inline u32 attr_index(u32 v, u32 fmt, int a) {
    u32 f = fmt >> 16;
    if (f <= 1) return v;
    return (reg(0x1FC0) >> a & 1) ? v % f : v / f;
}

static u32 attr_elem_size(u32 type) {
    switch (type) {
    case 1: case 3: case 5: return 2;
    case 2: return 4;
    case 4: case 7: return 1;
    case 6: return 4;
    default: return 4;
    }
}

static void decode_attr(const u8* p, u32 type, u32 size, float* out) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (type == 6) {
        u32 v = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
        s32 x = (s32)(v << 21) >> 21, y = (s32)(v << 10) >> 21, z = (s32)v >> 22;
        out[0] = x / 1023.0f;
        out[1] = y / 1023.0f;
        out[2] = z / 511.0f;
        return;
    }
    for (u32 c = 0; c < size && c < 4; c++) {
        switch (type) {
        case 1: out[c] = (s16)(p[2 * c] << 8 | p[2 * c + 1]) / 32767.0f; break;
        case 2: {
            u32 v = (u32)p[4 * c] << 24 | (u32)p[4 * c + 1] << 16 | (u32)p[4 * c + 2] << 8 | p[4 * c + 3];
            memcpy(&out[c], &v, 4);
            break;
        }
        case 3: out[c] = half_to_float((u16)(p[2 * c] << 8 | p[2 * c + 1])); break;
        case 4: out[c] = p[c] / 255.0f; break;
        case 5: out[c] = (float)(s16)(p[2 * c] << 8 | p[2 * c + 1]); break;
        case 7: out[c] = (float)p[c]; break;
        }
    }
}

static std::vector<float> g_vdata;
static int g_attr_slot[16];
static u32 g_vstride;

static void layout_attrs() {
    u32 k = 0;
    for (int a = 0; a < 16; a++) g_attr_slot[a] = (g_cur_vp_inputs >> a & 1) ? (int)k++ : -1;
    g_vstride = std::max(1u, k) * 4;
}

static void fetch_vertices(u32 lo, u32 hi) {
    layout_attrs();
    u32 n = hi - lo + 1, vs = g_vstride;
    g_vdata.resize((size_t)n * vs);
    u32 base_off = reg(0x1738);
    for (int a = 0; a < 16; a++) {
        if (g_attr_slot[a] < 0) continue;
        float* dst = &g_vdata[g_attr_slot[a] * 4];
        u32 fmt = reg(0x1740 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
        u32 off = reg(0x1680 + 4 * a);
        u32 ea = !size ? 0 : (off >> 31) ? rsx::io_to_ea((off & 0x7FFFFFFF) + base_off) : rsx::LOCAL_BASE + (off & 0x7FFFFFFF) + base_off;
        if (!ea) {
            for (u32 i = 0; i < n; i++) memcpy(dst + (size_t)i * vs, g_attr_cur[a], 16);
            continue;
        }
        if ((fmt >> 16) > 1 && stride) {
            for (u32 i = 0; i < n; i++) decode_attr(vm_ptr(ea + attr_index(lo + i, fmt, a) * stride), type, size, dst + (size_t)i * vs);
            continue;
        }
        const u8* src = vm_ptr(ea + lo * stride);
        if (type == 2 && size <= 4) {
            for (u32 i = 0; i < n; i++, src += stride) {
                float* o = dst + (size_t)i * vs;
                o[0] = o[1] = o[2] = 0.0f;
                o[3] = 1.0f;
                for (u32 c = 0; c < size; c++) {
                    u32 v;
                    memcpy(&v, src + 4 * c, 4);
                    v = __builtin_bswap32(v);
                    memcpy(&o[c], &v, 4);
                }
            }
            continue;
        }
        if ((type == 1 || type == 4) && size <= 4) {  // (the commonest ones without a choice for each component)
            for (u32 i = 0; i < n; i++, src += stride) {
                float* o = dst + (size_t)i * vs;
                o[0] = o[1] = o[2] = 0.0f;
                o[3] = 1.0f;
                if (type == 4)
                    for (u32 c = 0; c < size; c++) o[c] = src[c] / 255.0f;
                else
                    for (u32 c = 0; c < size; c++) o[c] = (s16)(src[2 * c] << 8 | src[2 * c + 1]) / 32767.0f;
            }
            continue;
        }
        for (u32 i = 0; i < n; i++, src += stride) decode_attr(src, type, size, dst + (size_t)i * vs);
    }
}

// The same vertices, written straight to where the GPU reads them (out: (hi - lo + 1) * g_vstride floats, set by
// layout_attrs). For the draws that are decoded afresh every frame, which is most of them in a race: GT6's SPUs cull
// each mesh into new index and vertex arrays. A block of vertices is decoded attribute by attribute, four components
// at a time, into a small buffer and copied out in one piece, so each byte of the upload is written once and in
// order. Component for component the values are fetch_vertices' own (GT6_VTX_CHECK=1 compares every draw).
static void fetch_vertices_to(u32 lo, u32 hi, float* out) {
    enum { CH = 64 };
    alignas(64) static float buf[CH * 64];
    struct Src {
        const u8* p;       // the first vertex's bytes (null: the attribute's current value)
        u32 type, size, stride, fmt;
        u32 quick;         // vertices from the start that may be read 16 bytes at a time
        int a;
        float* o;          // its place in the first vertex of buf
    };
    Src srcs[16];
    int ns = 0;
    const u32 n = hi - lo + 1, vs = g_vstride, base_off = reg(0x1738);
    for (int a = 0; a < 16; a++) {
        if (g_attr_slot[a] < 0) continue;
        Src& s = srcs[ns++];
        s.a = a;
        s.o = buf + g_attr_slot[a] * 4;
        s.fmt = reg(0x1740 + 4 * a);
        s.type = s.fmt & 0xF, s.size = (s.fmt >> 4) & 0xF, s.stride = (s.fmt >> 8) & 0xFF;
        const u32 off = reg(0x1680 + 4 * a);
        const u32 ea = !s.size ? 0 : (off >> 31) ? rsx::io_to_ea((off & 0x7FFFFFFF) + base_off) : rsx::LOCAL_BASE + (off & 0x7FFFFFFF) + base_off;
        s.p = ea ? vm_ptr(ea) : nullptr;
        const bool divided = (s.fmt >> 16) > 1 && s.stride;
        const bool known = (s.size <= 4 && (s.type == 1 || s.type == 2 || s.type == 4 || s.type == 5 || s.type == 7
#ifdef __F16C__
                                            || s.type == 3
#endif
                                            ))
#ifdef __AVX2__
                           || s.type == 6
#endif
            ;
        // (the last vertices one component at a time: a 16-byte read there could leave the array)
        const u32 tail = s.stride ? 15 / s.stride + 1 : n;
        s.quick = !s.p || divided || !known || n <= tail ? 0 : n - tail;
    }
    const __m128i swap32 = _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12);
    const __m128i swap16 = _mm_setr_epi8(1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14);
    const __m128 dflt = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    for (u32 at = 0; at < n; at += CH) {
        const u32 m = std::min<u32>(CH, n - at);
        for (int k = 0; k < ns; k++) {
            const Src& s = srcs[k];
            float* o = s.o;
            if (!s.p) {
                const __m128 cur = _mm_loadu_ps(g_attr_cur[s.a]);
                for (u32 i = 0; i < m; i++, o += vs) _mm_store_ps(o, cur);
                continue;
            }
            const u32 q = s.quick > at ? std::min(m, s.quick - at) : 0;
            const u8* p = s.p + (size_t)(lo + at) * s.stride;
            // lanes below the attribute's size are its components, the others (0, 0, 0, 1)
            const __m128 keep = _mm_castsi128_ps(_mm_cmpgt_epi32(_mm_set1_epi32((int)s.size), _mm_setr_epi32(0, 1, 2, 3)));
            const __m128 rest = _mm_andnot_ps(keep, dflt);
#define VTX_LOOP(EXPR)                                                \
    for (u32 i = 0; i < q; i++, p += s.stride, o += vs) {             \
        const __m128 v = (EXPR);                                      \
        _mm_store_ps(o, _mm_or_ps(_mm_and_ps(v, keep), rest));        \
    }
            switch (q ? s.type : 0) {
            case 1: VTX_LOOP(_mm_div_ps(_mm_cvtepi32_ps(_mm_cvtepi16_epi32(_mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), swap16))), _mm_set1_ps(32767.0f))) break;
            case 2: VTX_LOOP(_mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), swap32))) break;
#ifdef __F16C__
            case 3: VTX_LOOP(_mm_cvtph_ps(_mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), swap16))) break;
#endif
            case 4: VTX_LOOP(_mm_div_ps(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_loadu_si32(p))), _mm_set1_ps(255.0f))) break;
            case 5: VTX_LOOP(_mm_cvtepi32_ps(_mm_cvtepi16_epi32(_mm_shuffle_epi8(_mm_loadl_epi64((const __m128i*)p), swap16)))) break;
            case 7: VTX_LOOP(_mm_cvtepi32_ps(_mm_cvtepu8_epi32(_mm_loadu_si32(p)))) break;
#ifdef __AVX2__
            case 6:  // 11:11:10 signed in one big-endian word: x the low 11 bits, y the next 11, z the top 10; w is 1
                for (u32 i = 0; i < q; i++, p += s.stride, o += vs) {
                    u32 w;
                    memcpy(&w, p, 4);
                    const __m128i v = _mm_set1_epi32((int)__builtin_bswap32(w));
                    const __m128i f = _mm_srav_epi32(_mm_sllv_epi32(v, _mm_setr_epi32(21, 10, 0, 0)), _mm_setr_epi32(21, 21, 22, 31));
                    const __m128 d = _mm_div_ps(_mm_cvtepi32_ps(f), _mm_setr_ps(1023.0f, 1023.0f, 511.0f, 1.0f));
                    _mm_store_ps(o, _mm_blend_ps(d, dflt, 8));
                }
                break;
#endif
            default: break;
            }
#undef VTX_LOOP
            if ((s.fmt >> 16) > 1 && s.stride) {
                for (u32 i = q; i < m; i++, o += vs) decode_attr(s.p + (size_t)attr_index(lo + at + i, s.fmt, s.a) * s.stride, s.type, s.size, o);
            } else {
                for (u32 i = q; i < m; i++, p += s.stride, o += vs) decode_attr(p, s.type, s.size, o);
            }
        }
        memcpy(out + (size_t)at * vs, buf, (size_t)m * vs * 4);
    }
}
static bool fast_vertices() {
    static const bool off = getenv("GT6_NO_FAST_VERTICES") != nullptr;
    return !off;
}

// ---- decoded vertex cache (see gl_draw.cpp) -----------------------------------------------------------
struct VCacheEntry {
    std::vector<u32> key;
    Alloc vbo, ibo;
    u32 n_idx = 0, lo = 0, hi = 0;
    std::vector<std::pair<u32, std::vector<u8>>> src;
    u64 last_flip = 0, vbo_bytes = 0;
};
static std::unordered_map<u64, VCacheEntry> g_vcache;
static u64 g_vcache_hits, g_vcache_misses, g_vcache_kept, g_vcache_bytes;

static u64 vcache_entry_bytes(const VCacheEntry& e) {
    u64 n = e.vbo_bytes;
    for (auto& s : e.src) n += s.second.size();
    return n;
}

static bool vcache_on() {
    static const bool off = getenv("GT6_NO_VCACHE") != nullptr;
    return !off;
}

static void vcache_key(std::vector<u32>& k, u32 base_index) {
    k.clear();
    k.insert(k.end(), {g_cur_vp_inputs, reg(0x1738), base_index, reg(0x1DAC), reg(0x1DB0), (u32)g_indexed, g_prim, reg(0x1FC0)});
    if (g_indexed) k.insert(k.end(), {reg(0x181C), reg(0x1820)});
    for (int a = 0; a < 16; a++) {
        if (!(g_cur_vp_inputs >> a & 1)) continue;
        u32 fmt = reg(0x1740 + 4 * a);
        k.insert(k.end(), {(u32)a, fmt, reg(0x1680 + 4 * a)});
        if (!((fmt >> 4) & 0xF))
            for (int c = 0; c < 4; c++) {
                u32 v;
                memcpy(&v, &g_attr_cur[a][c], 4);
                k.push_back(v);
            }
    }
    for (auto& r : g_ranges) k.insert(k.end(), {r.first, r.count});
}

static u64 vcache_hash(const std::vector<u32>& k) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 v : k) h = (h ^ v) * 0x100000001b3ull;
    return h;
}

static void vcache_sources(std::vector<std::pair<u32, u32>>& out, u32 lo, u32 hi) {
    out.clear();
    if (g_indexed) {
        u32 ia = reg(0x181C), idma = reg(0x1820);
        u32 ea = (idma & 0xF) ? rsx::io_to_ea(ia) : rsx::LOCAL_BASE + ia;
        u32 isz = (idma >> 4) & 1 ? 2 : 4;
        for (auto& r : g_ranges) out.push_back({ea + r.first * isz, ea + (r.first + r.count) * isz});
    }
    u32 base_off = reg(0x1738);
    for (int a = 0; a < 16; a++) {
        if (g_attr_slot[a] < 0) continue;
        u32 fmt = reg(0x1740 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
        if (!size) continue;
        u32 off = reg(0x1680 + 4 * a);
        u32 ea = (off >> 31) ? rsx::io_to_ea((off & 0x7FFFFFFF) + base_off) : rsx::LOCAL_BASE + (off & 0x7FFFFFFF) + base_off;
        u32 bytes = type == 6 ? 4 : attr_elem_size(type) * size;
        u32 first = lo, last = hi, f = fmt >> 16;
        if (f > 1 && stride) {
            if (!(reg(0x1FC0) >> a & 1)) first = lo / f, last = hi / f;
            else if (hi >= f) first = 0, last = f - 1;
        }
        out.push_back({ea + first * stride, ea + last * stride + bytes});
    }
    std::sort(out.begin(), out.end());
    size_t n = 0;
    for (size_t i = 0; i < out.size(); i++) {
        if (n && out[i].first <= out[n - 1].second) out[n - 1].second = std::max(out[n - 1].second, out[i].second);
        else out[n++] = out[i];
    }
    out.resize(n);
}

static VCacheEntry* vcache_find(const std::vector<u32>& key, u64 h) {
    auto it = g_vcache.find(h);
    if (it == g_vcache.end() || it->second.key != key) return nullptr;
    VCacheEntry& e = it->second;
    // (once a frame is enough: the same mesh comes up for the shadow, the mirror and the view, and comparing it is much of the vertex time)
    bool compare = e.last_flip != rsx::g_gcm.flips;
    if (!compare) return &e;
    for (auto& s : e.src)
        if (!vm::is_committed(s.first, (u32)s.second.size()) || memcmp(vm_ptr(s.first), s.second.data(), s.second.size()) != 0) return nullptr;
    e.last_flip = rsx::g_gcm.flips;
    return &e;
}

// diagnostics: why draws miss the cache: [0] in the back-off, [1] a key not seen before (not hashed), [2] seen once
// before (hashed now), [3] its bytes changed, [4] the same bytes again (stored now)
static u64 g_vc_why[5], g_vc_why_verts[5];
static bool vcache_admit(u64 h, u32 lo, u32 hi) {
    struct Seen {
        u64 key, bytes;
        u32 changed, skip;
        bool hashed;
    };
    static Seen seen[1 << 16];
    // A mesh rewritten every frame never gets in: after a few tries, hashing it is only tried now and then.
    Seen& s = seen[h & 0xFFFF];
    const auto count = [&](int why) {
        g_vc_why[why]++;
        g_vc_why_verts[why] += hi - lo + 1;
    };
    if (s.key == h && s.skip) {
        s.skip--;
        count(0);
        return false;
    }
    // A key met for the first time is only noted. GT6's SPUs cull most meshes every frame into a fresh index list at
    // a fresh address, so such a draw has a new key each frame and can never be stored: hashing its vertices and
    // indices anyway was megabytes a frame for nothing. A draw that does come back the same is hashed from its
    // second time on, and stored at its third.
    if (s.key != h) {
        s.key = h;
        s.bytes = 0;
        s.changed = 0;
        s.skip = 0;
        s.hashed = false;
        count(1);
        return false;
    }
    static std::vector<std::pair<u32, u32>> ranges;
    vcache_sources(ranges, lo, hi);
    u64 bytes = 0xcbf29ce484222325ull;
    for (auto& r : ranges) {
        if (!vm::is_committed(r.first, r.second - r.first)) return false;
        bytes = (bytes ^ glr::mem_hash(vm_ptr(r.first), r.second - r.first)) * 0x100000001b3ull;
    }
    const bool again = s.hashed && s.bytes == bytes;
    count(!s.hashed ? 2 : again ? 4 : 3);
    s.changed = !s.hashed || again ? 0 : s.changed + 1;
    s.skip = s.changed >= 4 ? 15 : 0;
    s.bytes = bytes;
    s.hashed = true;
    return again;
}
static void free_alloc_deferred(void* p, void*) {
    Alloc* a = (Alloc*)p;
    mem_free(*a);
    delete a;
}
static void free_later(const Alloc& a) {
    if (a.block) defer(free_alloc_deferred, new Alloc(a));
}

static void vcache_sweep() {
    static u64 last;
    const u64 flip = rsx::g_gcm.flips;
    if (flip == last) return;
    last = flip;
    static size_t bucket;
    static std::vector<u64> dead;
    dead.clear();
    const size_t buckets = g_vcache.bucket_count();
    if (!buckets) return;
    for (size_t n = buckets / 600 + 1; n; n--, bucket++) {
        if (bucket >= buckets) bucket = 0;
        for (auto it = g_vcache.begin(bucket); it != g_vcache.end(bucket); ++it)
            if (it->second.last_flip + 600 < flip) dead.push_back(it->first);
    }
    for (u64 k : dead) {
        auto it = g_vcache.find(k);
        g_vcache_bytes -= vcache_entry_bytes(it->second);
        free_later(it->second.vbo);
        free_later(it->second.ibo);
        g_vcache.erase(it);
    }
    g_vcache_kept = g_vcache.size();
}

static VCacheEntry* vcache_store(std::vector<u32>&& key, u64 h, u32 lo, u32 hi, const std::vector<u32>& idx) {
    VCacheEntry& e = g_vcache[h];
    g_vcache_bytes -= vcache_entry_bytes(e);
    free_later(e.vbo);
    free_later(e.ibo);
    e.key = std::move(key);
    e.lo = lo;
    e.hi = hi;
    e.n_idx = (u32)idx.size();
    e.last_flip = rsx::g_gcm.flips;
    static std::vector<std::pair<u32, u32>> ranges;
    vcache_sources(ranges, lo, hi);
    e.src.resize(ranges.size());
    for (size_t i = 0; i < ranges.size(); i++) {
        e.src[i].first = ranges[i].first;
        e.src[i].second.assign(vm_ptr(ranges[i].first), vm_ptr(ranges[i].first) + (ranges[i].second - ranges[i].first));
    }
    const u64 vb = (u64)g_vdata.size() * 4, ib = (u64)idx.size() * 4;
    e.vbo = mem_alloc_buffer(VMEM_VRAM_BUF, std::max<u64>(vb, 16), 16);
    e.ibo = mem_alloc_buffer(VMEM_VRAM_BUF, std::max<u64>(ib, 16), 16);
    memcpy(e.vbo.ptr, g_vdata.data(), vb);
    memcpy(e.ibo.ptr, idx.data(), ib);
    e.vbo_bytes = vb + ib;
    g_vcache_bytes += vcache_entry_bytes(e);
    return &e;
}

static u32 fetch_inline() {
    u32 vsize = 0;
    for (int a = 0; a < 16; a++) {
        u32 fmt = reg(0x1740 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF;
        if (size) vsize += (type == 6 ? 4 : attr_elem_size(type) * size + 3) & ~3u;
    }
    if (!vsize) return 0;
    std::vector<u8> bytes(g_inline.size() * 4);
    for (size_t i = 0; i < g_inline.size(); i++) {
        u32 w = g_inline[i];
        bytes[4 * i] = (u8)(w >> 24);
        bytes[4 * i + 1] = (u8)(w >> 16);
        bytes[4 * i + 2] = (u8)(w >> 8);
        bytes[4 * i + 3] = (u8)w;
    }
    u32 n = (u32)(bytes.size() / vsize);
    layout_attrs();
    u32 vs = g_vstride;
    g_vdata.assign((size_t)n * vs, 0.0f);
    for (u32 v = 0; v < n; v++) {
        u32 pos = v * vsize;
        for (int a = 0; a < 16; a++) {
            u32 fmt = reg(0x1740 + 4 * a);
            u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF;
            float* o = g_attr_slot[a] >= 0 ? &g_vdata[(size_t)v * vs + g_attr_slot[a] * 4] : nullptr;
            if (!size) {
                if (o) memcpy(o, g_attr_cur[a], 16);
                continue;
            }
            if (o) decode_attr(&bytes[pos], type, size, o);
            pos += (type == 6 ? 4 : attr_elem_size(type) * size + 3) & ~3u;
        }
    }
    return n;
}

static u32 fetch_immediate() {
    layout_attrs();
    u32 n = (u32)(g_imm_verts.size() / 64), vs = g_vstride;
    g_vdata.assign((size_t)n * vs, 0.0f);
    for (u32 v = 0; v < n; v++)
        for (int a = 0; a < 16; a++)
            if (g_attr_slot[a] >= 0) memcpy(&g_vdata[(size_t)v * vs + g_attr_slot[a] * 4], &g_imm_verts[(size_t)v * 64 + a * 4], 16);
    return n;
}

// ---- uniform blocks --------------------------------------------------------------------------------------
// A block's bytes go into the ring when they change; memory from an earlier command buffer may be reclaimed, so a
// new command buffer starts over.
static constexpr u32 kBlocks = 6;
static u32 g_ubo_off[kBlocks];         // dynamic offsets
static u32 g_ubo_bound[kBlocks];
static bool g_ubo_bound_valid;
static std::vector<u8> g_ubo_last[kBlocks];
static bool g_ubo_valid[kBlocks];
static bool g_vc_dirty = true;

static void ubo_put(u32 block, const void* data, u32 size) {
    cmd();  // (a submission since the last draw: what is kept here from before it is about to be forgotten)
    std::vector<u8>& last = g_ubo_last[block];
    if (g_ubo_valid[block] && last.size() == size && !memcmp(last.data(), data, size)) return;
    last.assign((const u8*)data, (const u8*)data + size);
    const u64 off = g_ring_ubo.alloc(size, g_ubo_align);
    memcpy(g_ring_ubo.at(off), data, size);
    g_ubo_off[block] = (u32)(off - g_ring_ubo.base());
    g_ubo_valid[block] = true;
}

// ---- motion vectors (upscaling): the vertex constants each draw had in the last frame ----------------------
// The game draws the same things in much the same order each frame. A draw is known by its vertices, indices and
// program, and by how many times those were drawn already in the frame (four wheels, the same mesh).
static constexpr u32 kVcWords = 468 * 4;
static std::vector<u32> g_mv_arena[2];  // what the constants were, this frame and the last
static std::unordered_map<u64, u32> g_mv_draws[2];  // a draw to its place in the arena
static std::unordered_map<u64, u32> g_mv_progs[2];  // the same, known only by its program and how many it has drawn (vertices that move in memory)
static std::unordered_map<u64, u32> g_mv_seen, g_mv_prog_seen;
static u32 g_mv_now;
static u32 g_mv_snap = ~0u;  // the constants as they are, in this frame's arena
static const u32* g_mv_src;
static u64 g_mv_total, g_mv_matched, g_mv_by_prog, g_mv_inline, g_mv_frame_total, g_mv_frame_matched, g_mv_last_matched;

static void mv_find(u64 id, u64 prog) {
    g_mv_src = g_vp_consts;
    g_mv_total++;
    g_mv_frame_total++;
    if (!id) {  // (vertices sent in the command stream: not moving)
        g_mv_inline++;
        return;
    }
    std::vector<u32>& arena = g_mv_arena[g_mv_now];
    if (arena.size() > (64u << 20)) return;  // (a frame that never reached the upscaler)
    if (g_mv_snap == ~0u) {
        g_mv_snap = (u32)(arena.size() / kVcWords);
        arena.insert(arena.end(), g_vp_consts, g_vp_consts + kVcWords);
    }
    const u32 nth = g_mv_seen[id]++;
    const u64 key = (id ^ nth) * 0x9e3779b97f4a7c15ull;
    g_mv_draws[g_mv_now][key] = g_mv_snap;
    const u64 pkey = (prog ^ g_mv_prog_seen[prog]++) * 0x9e3779b97f4a7c15ull;
    g_mv_progs[g_mv_now][pkey] = g_mv_snap;
    const std::unordered_map<u64, u32>& last = g_mv_draws[1 - g_mv_now];
    auto it = last.find(key);
    if (it != last.end()) {
        g_mv_src = &g_mv_arena[1 - g_mv_now][(size_t)it->second * kVcWords];
        g_mv_matched++;
        g_mv_frame_matched++;
        return;
    }
    const std::unordered_map<u64, u32>& last_p = g_mv_progs[1 - g_mv_now];
    it = last_p.find(pkey);
    if (it != last_p.end()) {
        g_mv_src = &g_mv_arena[1 - g_mv_now][(size_t)it->second * kVcWords];
        g_mv_by_prog++;
    }
}

static void mv_put() {
    const u64 off = g_ring_ubo.alloc(kVcWords * 4, g_ubo_align);
    memcpy(g_ring_ubo.at(off), g_mv_src, kVcWords * 4);
    g_ubo_off[5] = (u32)(off - g_ring_ubo.base());
}

void draw_mv_next_frame(bool* few_matched) {
    *few_matched = g_mv_frame_total > 20 && g_mv_frame_matched * 4 < g_mv_last_matched;  // (far fewer than the last frame: a camera cut, a new scene)
    g_mv_last_matched = g_mv_frame_matched;
    g_mv_frame_total = g_mv_frame_matched = 0;
    g_mv_now = 1 - g_mv_now;
    g_mv_arena[g_mv_now].clear();
    g_mv_draws[g_mv_now].clear();
    g_mv_progs[g_mv_now].clear();
    g_mv_prog_seen.clear();
    g_mv_seen.clear();
    g_mv_snap = ~0u;
    static u64 last_log;
    if (host_time_us() - last_log > 5000000) {
        last_log = host_time_us();
        LOGI("upscaler: of %llu draws, %llu matched to the last frame, %llu by program, %llu from the command stream", (unsigned long long)g_mv_total, (unsigned long long)g_mv_matched, (unsigned long long)g_mv_by_prog, (unsigned long long)g_mv_inline);
        g_mv_matched = g_mv_total = g_mv_by_prog = g_mv_inline = 0;
    }
}

// ---- dynamic state, set when it changes -------------------------------------------------------------------
struct StencilFace {
    u32 fail, zfail, pass, op, read, write, ref;
    bool operator!=(const StencilFace& o) const { return memcmp(this, &o, sizeof(*this)) != 0; }
};
struct Dyn {
    s32 vx, vy;
    u32 vw, vh;
    float zmin, zmax;
    s32 sx, sy;
    u32 sw, sh;
    u32 cull, front, topo, restart;
    u32 dtest, dwrite, dop, stest;
    StencilFace sf, sb;
    u32 bias_on;
    float bias_const, bias_slope;
    u32 clamp;
    u32 blend_on[4];
    VkColorBlendEquationEXT eq[4];
    u32 mask[4];
    float bc[4];
    u32 mv_mask;
};
static Dyn g_d;
static bool g_d_valid;
static VkPipeline g_bound_pipeline;
static VkImageView g_pushed_view[16];
static VkSampler g_pushed_sampler[16];
static VkImageLayout g_pushed_layout[16];

void draw_state_lost() {
    g_d_valid = false;
    g_bound_pipeline = VK_NULL_HANDLE;
    memset(g_pushed_view, 0, sizeof(g_pushed_view));
    memset(g_pushed_sampler, 0, sizeof(g_pushed_sampler));
    g_ubo_bound_valid = false;
}

// Debug (GT6_RENDERER=both): the current program's source and texture units.
void tee_describe_draw(const char* name) {
    if (FILE* f = fopen(name, "w")) {
        if (g_cur_prog) {
            fputs(g_cur_prog->vs.c_str(), f);
            fputs("\n//// fragment\n", f);
            fputs(g_cur_prog->fs.c_str(), f);
        }
        fprintf(f, "\n//// units %04x dims %08x shadow %04x unnorm %04x, sprite %08x\n", g_cur_fp_units, g_cur_fp_key.tex_dims, g_cur_fp_key.tex_shadow, g_cur_fp_key.tex_unnorm, g_cur_fp_key.sprite);
        for (int u = 0; u < 16; u++) {
            if (!(g_cur_fp_units >> u & 1)) continue;
            const u32 b = 0x1A00 + u * 32;
            fprintf(f, "// t%d: offset %08x format %08x address %08x control0 %08x remap %08x filter %08x rect %08x border %08x control3 %08x\n", u, reg(b), reg(b + 4), reg(b + 8), reg(b + 12), reg(b + 16), reg(b + 20), reg(b + 24), reg(b + 28), reg(0x1840 + 4 * u));
        }
        static float fpc[1024][4];
        u32 nc = glr::fp_constants(vm_ptr(g_cur_fp_addr), fpc, 1024);
        for (u32 i = 0; i < nc; i++) fprintf(f, "// fpc[%u] = %.9g %.9g %.9g %.9g\n", i, fpc[i][0], fpc[i][1], fpc[i][2], fpc[i][3]);
        fclose(f);
    }
}

void draw_new_commands() {
    draw_state_lost();
    memset(g_ubo_valid, 0, sizeof(g_ubo_valid));
    g_vc_dirty = true;
}

static VkBlendFactor blend_factor(u32 f) {
    switch (f) {
    case 0: return VK_BLEND_FACTOR_ZERO;
    case 1: return VK_BLEND_FACTOR_ONE;
    case 0x0300: return VK_BLEND_FACTOR_SRC_COLOR;
    case 0x0301: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 0x0302: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 0x0303: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 0x0304: return VK_BLEND_FACTOR_DST_ALPHA;
    case 0x0305: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 0x0306: return VK_BLEND_FACTOR_DST_COLOR;
    case 0x0307: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
    case 0x0308: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
    case 0x8001: return VK_BLEND_FACTOR_CONSTANT_COLOR;
    case 0x8002: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
    case 0x8003: return VK_BLEND_FACTOR_CONSTANT_ALPHA;
    case 0x8004: return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    default: return VK_BLEND_FACTOR_ONE;
    }
}
static VkBlendOp blend_eq(u32 e) {
    switch (e) {
    case 0x8006: return VK_BLEND_OP_ADD;
    case 0x8007: return VK_BLEND_OP_MIN;
    case 0x8008: return VK_BLEND_OP_MAX;
    case 0x800A: return VK_BLEND_OP_SUBTRACT;
    case 0x800B: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0xF005: return VK_BLEND_OP_ADD;  // ADD_SIGNED
    case 0xF006: return VK_BLEND_OP_REVERSE_SUBTRACT;
    case 0xF007: return VK_BLEND_OP_SUBTRACT;
    default: return VK_BLEND_OP_ADD;
    }
}
static u32 compare_op(u32 f) { return f >= 0x200 && f <= 0x207 ? f - 0x200 : (u32)VK_COMPARE_OP_LESS; }
static u32 stencil_op(u32 o) {
    switch (o) {
    case 0: return VK_STENCIL_OP_ZERO;
    case 0x1E00: return VK_STENCIL_OP_KEEP;
    case 0x1E01: return VK_STENCIL_OP_REPLACE;
    case 0x1E02: return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
    case 0x1E03: return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
    case 0x150A: return VK_STENCIL_OP_INVERT;
    case 0x8507: return VK_STENCIL_OP_INCREMENT_AND_WRAP;
    case 0x8508: return VK_STENCIL_OP_DECREMENT_AND_WRAP;
    default: return VK_STENCIL_OP_KEEP;
    }
}

static VkPrimitiveTopology vk_prim(u32 p) {
    switch (p) {
    case 1: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
    case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case 3: case 4: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;  // (loops are closed in the index list)
    case 5: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 6: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    case 7: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    case 8: case 9: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case 10: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN;
    default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}
static u32 prim_class(u32 p) { return p == 1 ? 0 : p >= 2 && p <= 4 ? 1 : 2; }

// The draw's scissor bounds what it can write in its attachments.
static void mark_draw_written(const Targets& t) {
    const s32 x0 = g_d.sx, y0 = g_d.sy, x1 = g_d.sx + (s32)g_d.sw, y1 = g_d.sy + (s32)g_d.sh;
    for (int i = 0; i < t.n; i++) image_written(t.color[i], x0, y0, x1, y1);
    // (only a draw that can change depth or stencil: the menus draw much with the depth buffer bound and nothing written to it)
    if (t.depth && ((g_d.dtest && g_d.dwrite) || g_d.stest)) image_written(t.depth, x0, y0, x1, y1);
}

static void set_dynamic(VkCommandBuffer c, const Dyn& d) {
    const bool all = !g_d_valid;
    if (all || d.vx != g_d.vx || d.vy != g_d.vy || d.vw != g_d.vw || d.vh != g_d.vh || d.zmin != g_d.zmin || d.zmax != g_d.zmax) {
        VkViewport v{(float)d.vx, (float)d.vy, (float)d.vw, (float)d.vh, d.zmin, d.zmax};
        vkCmdSetViewport(c, 0, 1, &v);
    }
    if (all || d.sx != g_d.sx || d.sy != g_d.sy || d.sw != g_d.sw || d.sh != g_d.sh) {
        VkRect2D r{{d.sx, d.sy}, {d.sw, d.sh}};
        vkCmdSetScissor(c, 0, 1, &r);
    }
    if (all || d.cull != g_d.cull) vkCmdSetCullMode(c, d.cull);
    if (all || d.front != g_d.front) vkCmdSetFrontFace(c, (VkFrontFace)d.front);
    if (all || d.topo != g_d.topo) vkCmdSetPrimitiveTopology(c, (VkPrimitiveTopology)d.topo);
    if (all || d.restart != g_d.restart) vkCmdSetPrimitiveRestartEnable(c, d.restart);
    if (all || d.dtest != g_d.dtest) vkCmdSetDepthTestEnable(c, d.dtest);
    if (all || d.dwrite != g_d.dwrite) vkCmdSetDepthWriteEnable(c, d.dwrite);
    if (all || d.dop != g_d.dop) vkCmdSetDepthCompareOp(c, (VkCompareOp)d.dop);
    if (all || d.stest != g_d.stest) vkCmdSetStencilTestEnable(c, d.stest);
    auto face = [&](VkStencilFaceFlags f, const StencilFace& s, const StencilFace& old) {
        if (all || s.fail != old.fail || s.zfail != old.zfail || s.pass != old.pass || s.op != old.op)
            vkCmdSetStencilOp(c, f, (VkStencilOp)s.fail, (VkStencilOp)s.pass, (VkStencilOp)s.zfail, (VkCompareOp)s.op);
        if (all || s.read != old.read) vkCmdSetStencilCompareMask(c, f, s.read);
        if (all || s.write != old.write) vkCmdSetStencilWriteMask(c, f, s.write);
        if (all || s.ref != old.ref) vkCmdSetStencilReference(c, f, s.ref);
    };
    face(VK_STENCIL_FACE_FRONT_BIT, d.sf, g_d.sf);
    face(VK_STENCIL_FACE_BACK_BIT, d.sb, g_d.sb);
    if (all || d.bias_on != g_d.bias_on) vkCmdSetDepthBiasEnable(c, d.bias_on);
    if (all || d.bias_const != g_d.bias_const || d.bias_slope != g_d.bias_slope) vkCmdSetDepthBias(c, d.bias_const, 0.0f, d.bias_slope);
    if (all || d.clamp != g_d.clamp) vkCmdSetDepthClampEnableEXT(c, d.clamp);
    if (all || memcmp(d.blend_on, g_d.blend_on, sizeof(d.blend_on))) {
        VkBool32 on[4] = {d.blend_on[0], d.blend_on[1], d.blend_on[2], d.blend_on[3]};
        vkCmdSetColorBlendEnableEXT(c, 0, 4, on);
    }
    if (all || memcmp(d.eq, g_d.eq, sizeof(d.eq))) vkCmdSetColorBlendEquationEXT(c, 0, 4, d.eq);
    if (all || memcmp(d.mask, g_d.mask, sizeof(d.mask))) {
        VkColorComponentFlags m[4] = {d.mask[0], d.mask[1], d.mask[2], d.mask[3]};
        vkCmdSetColorWriteMaskEXT(c, 0, 4, m);
    }
    if (all || memcmp(d.bc, g_d.bc, sizeof(d.bc))) vkCmdSetBlendConstants(c, d.bc);
    if (upscale_wanted()) {
        if (all) {
            const VkBool32 off = VK_FALSE;
            const VkColorBlendEquationEXT eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
            vkCmdSetColorBlendEnableEXT(c, kMvAttachment, 1, &off);
            vkCmdSetColorBlendEquationEXT(c, kMvAttachment, 1, &eq);
        }
        if (all || d.mv_mask != g_d.mv_mask) {
            const VkColorComponentFlags m = d.mv_mask;
            vkCmdSetColorWriteMaskEXT(c, kMvAttachment, 1, &m);
        }
    }
    g_d = d;
    g_d_valid = true;
}

// All dynamic state for the renderer's own full-target draws: nothing on but the colour mask (R 1, G 2, B 4, A 8).
void draw_internal_state(u32 w, u32 h, u32 color_mask) {
    {  // (the renderer's own full-target draws write all of it)
        const Targets& cur = current_targets();
        for (int i = 0; i < cur.n; i++) image_written_all(cur.color[i]);
        if (cur.depth) image_written_all(cur.depth);
    }
    Dyn d{};
    d.vw = w;
    d.vh = h;
    d.zmin = 0;
    d.zmax = 1;
    d.sw = w;
    d.sh = h;
    d.cull = VK_CULL_MODE_NONE;
    d.front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    d.topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    d.dop = VK_COMPARE_OP_ALWAYS;
    for (StencilFace* s : {&d.sf, &d.sb}) *s = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFF, 0xFF, 0};
    for (int i = 0; i < 4; i++) {
        d.eq[i] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
        d.mask[i] = color_mask;
    }
    set_dynamic(cmd(), d);
}

// The same with depth and stencil writes, for clears that respect a partial mask.
void draw_clear_state(u32 x, u32 y, u32 w, u32 h, u32 surface_w, u32 surface_h, u32 color_mask, bool depth, u32 stencil_mask, u32 stencil_value) {
    {
        const Targets& cur = current_targets();
        for (int i = 0; i < cur.n; i++) image_written(cur.color[i], (s32)x, (s32)y, (s32)(x + w), (s32)(y + h));
        if (cur.depth) image_written(cur.depth, (s32)x, (s32)y, (s32)(x + w), (s32)(y + h));
    }
    Dyn d{};
    d.vw = surface_w;
    d.vh = surface_h;
    d.zmin = 0;
    d.zmax = 1;
    d.sx = (s32)x;
    d.sy = (s32)y;
    d.sw = w;
    d.sh = h;
    d.cull = VK_CULL_MODE_NONE;
    d.front = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    d.topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    d.dtest = depth;
    d.dwrite = depth;
    d.dop = VK_COMPARE_OP_ALWAYS;
    d.stest = stencil_mask != 0;
    for (StencilFace* s : {&d.sf, &d.sb})
        *s = {VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_COMPARE_OP_ALWAYS, 0xFF, stencil_mask, stencil_value};
    for (int i = 0; i < 4; i++) {
        d.eq[i] = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
        d.mask[i] = color_mask;
    }
    set_dynamic(cmd(), d);
}

// ---- the draw's state --------------------------------------------------------------------------------------
static float g_wide_mirror_squeeze = 1.0f;  // this draw is the mirror's picture on a wide screen (see bind_textures)
static u32 g_triple_n = 1;  // true triple screens: this draw's instances (3: one per screen, see apply_state)
static void apply_state(VkCommandBuffer c, const Targets& t) {
    Dyn d{};
    const float rs = g_state.scale;  // viewport and scissor in the target's pixels; the rest stays in guest pixels
    d.vw = res_px(rs, g_state.surface_w);
    d.vh = res_px(rs, g_state.surface_h);
    // the attachments bound the pass; a scissor beyond them is cut here
    u32 area_w = ~0u, area_h = ~0u;
    for (int i = 0; i < t.n; i++) {
        area_w = std::min(area_w, t.color[i]->w);
        area_h = std::min(area_h, t.color[i]->h);
    }
    if (t.depth) {
        area_w = std::min(area_w, t.depth->w);
        area_h = std::min(area_h, t.depth->h);
    }
    u32 sh = reg(0x08C0), sv = reg(0x08C4);
    u32 sw = sh >> 16, shh = sv >> 16;
    u32 sx0 = 0, sy0 = 0, sx1 = d.vw, sy1 = d.vh;
    if (sw && shh) {
        sx0 = res_px(rs, sh & 0xFFFF);
        sy0 = res_px(rs, sv & 0xFFFF);
        sx1 = res_px(rs, (sh & 0xFFFF) + sw);
        sy1 = res_px(rs, (sv & 0xFFFF) + shh);
    }
    sx1 = std::min(sx1, area_w);
    sy1 = std::min(sy1, area_h);
    d.sx = (s32)std::min(sx0, sx1);
    d.sy = (s32)std::min(sy0, sy1);
    d.sw = sx1 - d.sx;
    d.sh = sy1 - d.sy;
    float squeeze = wide_draw_squeeze(g_state.surface_w, g_state.surface_h, t.depth != nullptr, reg(0x0A00), reg(0x0A04), g_cur_fp_units, reg(0x0324), reg(0x08C0), reg(0x08C4));
    g_wide_mirror_squeeze = wide_is_mirror_picture(g_state.surface_w, g_state.surface_h, t.depth != nullptr, reg(0x0A00), reg(0x0A04)) ? squeeze : 1.0f;
    if (g_mirror_pass && t.depth) {  // where the mirror's own draws go in its pass (guest pixels), for the phone's picture
        const u32 hv = reg(0x0A00), vv = reg(0x0A04), x = hv & 0xFFFF, w = hv >> 16, y = vv & 0xFFFF, h = vv >> 16;
        if (w && h) {
            g_phone_vp[0] = std::min(g_phone_vp[0], x), g_phone_vp[1] = std::min(g_phone_vp[1], y);
            g_phone_vp[2] = std::max(g_phone_vp[2], x + w), g_phone_vp[3] = std::max(g_phone_vp[3], y + h);
        }
    }
    g_wide_edges = squeeze != 1.0f && g_wide_mirror_squeeze == 1.0f && wide_hud_edges_on() ? squeeze : 0.0f;
    if (squeeze != 1.0f) {
        s32 x0 = d.sx, x1 = d.sx + (s32)d.sw;
        if (g_wide_edges != 0.0f) {
            float fx0 = x0 / rs, fx1 = x1 / rs;
            wide_hud_edges_scissor(squeeze, d.sy / rs, (d.sy + d.sh) / rs, &fx0, &fx1);
            x0 = (s32)(fx0 * rs + 0.5f);
            x1 = (s32)(fx1 * rs + 0.5f);
        } else {
            wide_hud_x(squeeze, rs, x0);
            wide_hud_x(squeeze, rs, x1);
        }
        d.sx = x0;
        d.sw = (u32)(x1 - x0);
    }
    s32 race_w = (s32)d.vw, race_h = (s32)d.vh;
    race_viewport(rs, g_wide_edges != 0.0f ? 1.0f : squeeze, reg(0x0A00), reg(0x0A04), d.vx, d.vy, race_w, race_h);
    d.vw = (u32)race_w;
    d.vh = (u32)race_h;
    // True triple screens (core/triple.cpp): a draw into the three-wide frame during a race goes to all three thirds,
    // one instance each (the vertex shader places them); the scissor's columns are repeated in each third.
    g_triple_n = camera_view_triple_live() ? triple_slots(t) : 1;
    if (g_triple_n == 3) {
        const u32 W = res_px(rs, g_state.surface_w);
        d.vx = 0;
        d.vw = 3 * W;
        d.sw = std::min<u32>(d.sw + 2 * W, area_w > (u32)d.sx ? area_w - (u32)d.sx : 0);
    }
    // blending
    u32 blend = reg(0x0310), blend_mrt = reg(0x036C);
    u32 sf = reg(0x0314), df = reg(0x0318), eq = reg(0x0320);
    VkColorBlendEquationEXT be;
    be.srcColorBlendFactor = blend_factor(sf & 0xFFFF);
    be.dstColorBlendFactor = blend_factor(df & 0xFFFF);
    be.colorBlendOp = blend_eq(eq & 0xFFFF);
    be.srcAlphaBlendFactor = blend_factor(sf >> 16);
    be.dstAlphaBlendFactor = blend_factor(df >> 16);
    be.alphaBlendOp = blend_eq(eq >> 16);
    u32 cm = reg(0x0324), cm_mrt = reg(0x0370);
    for (int i = 0; i < 4; i++) {
        d.blend_on[i] = i == 0 ? blend != 0 : ((blend_mrt >> i) & 1);
        d.eq[i] = be;
        u32 m = i == 0 ? cm : (cm_mrt >> (4 * i)) & 0xF;
        u32 r, g, b, a;
        if (i == 0) r = (m >> 16) & 0xFF, g = (m >> 8) & 0xFF, b = m & 0xFF, a = (m >> 24) & 0xFF;
        else r = (m >> 1) & 1, g = (m >> 2) & 1, b = (m >> 3) & 1, a = m & 1;
        d.mask[i] = (r ? VK_COLOR_COMPONENT_R_BIT : 0) | (g ? VK_COLOR_COMPONENT_G_BIT : 0) | (b ? VK_COLOR_COMPONENT_B_BIT : 0) | (a ? VK_COLOR_COMPONENT_A_BIT : 0);
    }
    u32 bc = reg(0x031C);
    d.bc[0] = ((bc >> 16) & 0xFF) / 255.0f;
    d.bc[1] = ((bc >> 8) & 0xFF) / 255.0f;
    d.bc[2] = (bc & 0xFF) / 255.0f;
    d.bc[3] = (bc >> 24) / 255.0f;
    // depth
    d.dtest = reg(0x0A74) && g_state.depth_fmt;
    d.dop = compare_op(reg(0x0A6C) ? reg(0x0A6C) : 0x201);
    d.dwrite = reg(0x0A70) != 0;
    // stencil
    if (reg(0x0328) && g_state.depth_fmt == 2) {
        d.stest = 1;
        const StencilFace f = {stencil_op(reg(0x033C)), stencil_op(reg(0x0340)), stencil_op(reg(0x0344)), compare_op(reg(0x0330)),
                               reg(0x0338) & 0xFF, reg(0x032C) & 0xFF, reg(0x0334) & 0xFF};
        d.sf = f;
        if (reg(0x0348))
            d.sb = {stencil_op(reg(0x035C)), stencil_op(reg(0x0360)), stencil_op(reg(0x0364)), compare_op(reg(0x0350)),
                    reg(0x0358) & 0xFF, reg(0x034C) & 0xFF, reg(0x0354) & 0xFF};
        else
            d.sb = f;
    } else {
        d.sf = d.sb = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0, 0, 0};
    }
    {
        u32 zc = zminmax_control();
        d.clamp = !(zc & 1) || (zc & 0x10);
    }
    if (reg(0x183C)) {
        u32 cf = reg(0x1830) ? reg(0x1830) : 0x0405;
        d.cull = cf == 0x0404 ? VK_CULL_MODE_FRONT_BIT : cf == 0x0408 ? VK_CULL_MODE_FRONT_AND_BACK : VK_CULL_MODE_BACK_BIT;
    } else {
        d.cull = VK_CULL_MODE_NONE;
    }
    // Rows are kept top-first in both back ends, in the same window coordinates. Vulkan's area sign is the
    // opposite of GL's for those coordinates, so GL's CCW is its CLOCKWISE.
    d.front = reg(0x1834) == 0x900 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
    d.topo = vk_prim(g_prim);
    // (index lists mark strip restarts with 0xFFFFFFFF, whatever the guest's restart value is; plain lists have none without the feature)
    d.restart = g_cap_list_restart || (d.topo != VK_PRIMITIVE_TOPOLOGY_POINT_LIST && d.topo != VK_PRIMITIVE_TOPOLOGY_LINE_LIST && d.topo != VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    // window z range
    const float cmin = regf(0x0394), cmax = regf(0x0398), range = cmax - cmin;
    d.zmin = std::max(0.0f, std::min(1.0f, cmin));
    d.zmax = std::max(0.0f, std::min(1.0f, cmax));
    // Polygon offset. This hardware has no D24: the RSX's D24S8 is held as D32F, whose unit r changes with the depth.
    // The RSX's constant part (units * 2^-24) goes in the viewport transform instead, as an exact window-z shift;
    // the slope part is the same for both formats.
    float unit_shift = 0;
    d.bias_on = reg(0x0A68) && prim_class(g_prim) == 2;
    if (d.bias_on) {
        d.bias_slope = regf(0x0A78) * rs;  // (its slope is per target pixel)
        if (g_state.depth_fmt == 2) unit_shift = regf(0x0A7C) / 16777216.0f;
        else d.bias_const = regf(0x0A7C);
    }
    // What leaves motion vectors in the 3D frame: solid things in the scene, and the rear-view mirror (a small draw
    // without depth, not moving). Not the see-through things over the scene, or full-frame effects.
    const bool mirror_like = !d.dtest && (reg(0x0A00) >> 16) < g_state.surface_w;
    if (t.mv && !d.blend_on[0] && (d.dtest || mirror_like)) d.mv_mask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT;
    set_dynamic(c, d);

    // uniforms
    if (g_vc_dirty || !g_ubo_valid[0]) {
        const u64 off = g_ring_ubo.alloc(sizeof(g_vp_consts), g_ubo_align);
        memcpy(g_ring_ubo.at(off), g_vp_consts, sizeof(g_vp_consts));
        g_ubo_off[0] = (u32)(off - g_ring_ubo.base());
        g_ubo_valid[0] = true;
        g_vc_dirty = false;
    }
    struct {
        float scale[4], offset[4], surf[4];
        u32 bools[4];
        float misc[4];
    } vs;
    for (int c2 = 0; c2 < 4; c2++) {
        vs.scale[c2] = regf(0x0A30 + 4 * c2);
        vs.offset[c2] = regf(0x0A20 + 4 * c2);
    }
    vs.surf[0] = (float)g_state.surface_w;
    vs.surf[1] = (float)g_state.surface_h;
    vs.surf[2] = range != 0 ? regf(0x0A38) / range : 0;
    vs.surf[3] = range != 0 ? (regf(0x0A28) + unit_shift - cmin) / range : 0;
    vs.bools[0] = reg(0x1FFC);
    vs.bools[1] = vs.bools[3] = 0;
    vs.bools[2] = reg(0x1EE4) != 0 && (reg(0x1FF4) >> 5 & 1);
    vs.misc[0] = regf(0x1EE0) > 0 ? regf(0x1EE0) : 1.0f;
    vs.misc[1] = rs;  // point sizes
    {  // wide screens: the race view's squeeze (res_passes.h)
        const float k = wide_scene_squeeze(g_state.surface_w, g_state.surface_h, g_state.depth_fmt != 0, g_state.color_targets);
        vs.misc[2] = k != 1.0f ? k : 0.0f;
        vs.misc[3] = WIDE_HUD_MIDDLE;
        if (g_wide_edges != 0.0f) {  // HUD at the screen edges (res_passes.h): no 3D squeeze, misc.w = -k
            vs.misc[2] = 0.0f;
            vs.misc[3] = -g_wide_edges;
        }
    }
    // true triple screens: 2 a draw for all three screens, 3 one whose flat layers may repeat on the sides (it samples nothing)
    if (g_triple_n == 3) vs.misc[2] = g_cur_fp_units ? 2.0f : 3.0f;
    if (t.mv) {  // the upscaler's jitter (vk_shaders.cpp), in bools.y/.w as float bits: misc.z/.w are the wide squeeze's
        float jx = 0.0f, jy = 0.0f;
        if (d.dtest) res_frame_jitter(&jx, &jy);
        memcpy(&vs.bools[1], &jx, 4);
        memcpy(&vs.bools[3], &jy, 4);
    }
    ubo_put(1, &vs, sizeof(vs));
    struct {
        float alpha_ref[4];
        u32 flags[4];
        float wpos_xf[4];
    } fs;
    fs.alpha_ref[0] = (reg(0x030C) & 0xFF) / 255.0f;
    fs.alpha_ref[1] = fs.alpha_ref[2] = fs.alpha_ref[3] = 0;
    fs.flags[0] = reg(0x0304);
    fs.flags[1] = reg(0x0308);
    fs.flags[2] = (g_cur_vp_outputs & 0x18) ? 1 : 0;
    u32 aa = reg(0x1D7C);
    fs.flags[3] = ((aa >> 4) & 1) | (((aa >> 8) & 1) << 1);
    if (reg(0x1FEC)) {
        u32 cfmt = reg(0x0208) & 0x1F;
        if (cfmt < 0xB || cfmt > 0xD) fs.flags[3] |= 4;
    }
    u32 win = reg(0x1D88);
    bool bottom = ((win >> 12) & 0xF) == 1;
    fs.wpos_xf[0] = bottom ? -1.0f : 1.0f;
    fs.wpos_xf[1] = bottom ? (float)(win & 0xFFF) : 0.0f;
    fs.wpos_xf[2] = ((win >> 16) & 0xF) == 1 ? -0.5f : 0.0f;
    fs.wpos_xf[3] = 1.0f / rs;  // WPOS is in guest pixels
    ubo_put(2, &fs, sizeof(fs));
}

// ---- textures ----------------------------------------------------------------------------------------------
static std::unordered_map<Image*, Image*> g_feedback;  // an image's copy, for draws that sample their own target

static Image* feedback_copy(Image* src) {
    Image*& copy = g_feedback[src];
    if (copy && (copy->w != src->w || copy->h != src->h || copy->fmt != src->fmt)) {
        image_destroy(copy);
        copy = nullptr;
    }
    if (!copy) {
        copy = image_create(src->fmt, src->w, src->h, 1, 1, false, IMG_TEXTURE, "feedback copy");
        image_written_all(src);
    }
    // only what was drawn since the last copy: at a high internal resolution whole copies were most of the GPU's time
    const s32 x0 = std::max(src->fb_x0, 0), y0 = std::max(src->fb_y0, 0);
    const s32 x1 = std::min(src->fb_x1, (s32)src->w), y1 = std::min(src->fb_y1, (s32)src->h);
    if (x0 < x1 && y0 < y1) image_copy(src, (u32)x0, (u32)y0, copy, (u32)x0, (u32)y0, (u32)(x1 - x0), (u32)(y1 - y0));
    src->fb_x0 = src->fb_x1 = 0;
    return copy;
}
void forget_feedback(Image* src) {
    auto it = g_feedback.find(src);
    if (it == g_feedback.end()) return;
    image_destroy(it->second);
    g_feedback.erase(it);
}

static u64 g_feedback_draws;

static u64 g_frame_draw_no;  // diagnostics: draws so far in the frame (GT6_FLIPTRACE)
static void bind_textures(VkCommandBuffer, const Targets& t) {
    BoundTexture bound[16];
    for (int u = 0; u < 16; u++) {
        g_tex_scale[u][0] = g_tex_scale[u][1] = 1.0f;
        g_tex_scale[u][2] = 0;
        g_tex_scale[u][3] = 1.0f;  // (a scaled render target: for coordinates in guest texels)
        g_tex_clamp[u][0] = g_tex_clamp[u][1] = -1e30f;
        g_tex_clamp[u][2] = g_tex_clamp[u][3] = 1e30f;
        if (!(g_cur_fp_units >> u & 1)) continue;
        g_tex_scale[u][2] = (float)((reg(0x1A08 + u * 32) >> 20) & 0xF);  // sRGB channels
        const u32 dim = (g_cur_fp_key.tex_dims >> (u * 2)) & 3;
        const bool shadow = (g_cur_fp_key.tex_shadow >> u) & 1;
        bound[u] = reg(0x1A0C + u * 32) >> 31 ? (dim == 3 ? texture_dummy(3, shadow) : texture_bind(u, dim, shadow)) : texture_dummy(dim, shadow);
        if (dim == 3) {
            static int logged;
            if (logged++ < 3) LOGW("RSX: a program samples a 1D texture on unit %d: reads as with no texture (as OpenGL here)", u);
        }
        // The RSX reads memory, so a draw can sample what the draws before it left in its own target
        // (GT6's mip and border passes). Vulkan samples a copy made at this point.
        bool attached = bound[u].image == t.depth;
        for (int i = 0; i < t.n; i++) attached = attached || bound[u].image == t.color[i];
        if (attached) {
            Image* copy = feedback_copy(bound[u].image);
            if (g_wide_mirror_squeeze != 1.0f) {
                // The mirror's picture keeps the 3D view in its corners, read over its full 480 columns: what is really behind
                // its narrower place on a wide screen goes there.
                s32 x0 = res_px(g_state.scale, 400), x1 = res_px(g_state.scale, 880), sx0 = x0, sx1 = x1;
                wide_hud_x(g_wide_mirror_squeeze, g_state.scale, sx0);
                wide_hud_x(g_wide_mirror_squeeze, g_state.scale, sx1);
                const s32 y0 = res_px(g_state.scale, 35), y1 = res_px(g_state.scale, 134);
                blit_image(bound[u].image, sx0, y0, sx1, y1, copy, x0, y0, x1, y1, true);
            }
            bound[u].image = copy;
            bound[u].view = image_view(copy, bound[u].components, bound[u].aspect);
            g_feedback_draws++;
        }
    }
    // (a later unit's copy can have moved an earlier unit's image out of its read layout)
    VkDescriptorImageInfo infos[16];
    VkWriteDescriptorSet writes[16];
    u32 nw = 0;
    for (int u = 0; u < 16; u++) {
        if (!(g_cur_fp_units >> u & 1)) continue;
        image_use_sampled(bound[u].image);
        if (g_pushed_view[u] == bound[u].view && g_pushed_sampler[u] == bound[u].sampler && g_pushed_layout[u] == bound[u].layout) continue;
        g_pushed_view[u] = bound[u].view;
        g_pushed_sampler[u] = bound[u].sampler;
        g_pushed_layout[u] = bound[u].layout;
        infos[nw] = {bound[u].sampler, bound[u].view, bound[u].layout};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstBinding = (u32)u;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &infos[nw];
        writes[nw++] = w;
    }
    if (nw) vkCmdPushDescriptorSetKHR(cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 1, nw, writes);
    static float block[32][4];
    memcpy(block, g_tex_scale, sizeof(g_tex_scale));
    memcpy(block[16], g_tex_clamp, sizeof(g_tex_clamp));
    ubo_put(3, block, sizeof(block));
}

static void expand_quads(std::vector<u32>& idx, u32 prim) {
    std::vector<u32> out;
    if (prim == 8) {
        for (size_t i = 0; i + 3 < idx.size(); i += 4) {
            u32 a = idx[i], b = idx[i + 1], c = idx[i + 2], d = idx[i + 3];
            out.insert(out.end(), {a, b, c, a, c, d});
        }
    } else if (prim == 9) {
        for (size_t i = 0; i + 3 < idx.size(); i += 2) {
            u32 a = idx[i], b = idx[i + 1], c = idx[i + 2], d = idx[i + 3];
            out.insert(out.end(), {a, b, d, a, d, c});
        }
    }
    idx.swap(out);
}

// Vulkan has no line loops: strips that come back to their first vertex.
static void close_line_loops(std::vector<u32>& idx) {
    std::vector<u32> out;
    out.reserve(idx.size() + 2);
    size_t start = 0;
    for (size_t i = 0; i <= idx.size(); i++) {
        if (i == idx.size() || idx[i] == 0xFFFFFFFF) {
            if (i > start) {
                out.insert(out.end(), idx.begin() + start, idx.begin() + i);
                out.push_back(idx[start]);
            }
            if (i < idx.size()) out.push_back(0xFFFFFFFF);
            start = i + 1;
        }
    }
    idx.swap(out);
}

// ---- timing (reported by the status thread) ------------------------------------------------------------------
enum { P_PREP, P_RT, P_PROG, P_USE, P_STATE, P_TEX, P_VTX, P_DRAW, P_COUNT };
static u64 g_prof[P_COUNT], g_prof_draws, g_skipped_draws;
static u64 g_slow_draw[3];  // diagnostics: see draw_frame_trace
static u64 qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (u64)t.QuadPart;
}

// diagnostics: per-frame numbers for the flip trace (GT6_FLIPTRACE, see rsx.cpp)
void draw_frame_trace() {
    static u64 f_draws, f_us, f_hash, f_up, f_vmiss;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    u64 us = 0;
    for (int i = 0; i < P_COUNT; i++) us += g_prof[i];
    us = us * 1000000 / (u64)f.QuadPart;
    auto d = [](u64 now, u64& last) { u64 r = now >= last ? now - last : now; last = now; return (u32)r; };
    rsx::flip_trace('d', d(g_prof_draws, f_draws));
    rsx::flip_trace('m', d(us, f_us));
    rsx::flip_trace('h', d(g_tex_hashed >> 10, f_hash));
    rsx::flip_trace('u', d(g_tex_uploaded >> 10, f_up));
    rsx::flip_trace('v', d(g_vcache_misses, f_vmiss));
    static u64 f_stage[P_COUNT];
    for (int i = 0; i < P_COUNT; i++) rsx::flip_trace((char)('0' + i), d(g_prof[i] * 1000000 / (u64)f.QuadPart, f_stage[i]));
    // the frame's slowest draw: its time, its number in the frame, and its slowest stage
    rsx::flip_trace('x', (u32)(g_slow_draw[0] * 1000000 / (u64)f.QuadPart));
    rsx::flip_trace('y', (u32)g_slow_draw[1]);
    rsx::flip_trace('z', (u32)g_slow_draw[2]);
    g_slow_draw[0] = g_slow_draw[1] = g_slow_draw[2] = 0;
    g_frame_draw_no = 0;
}

void draw_debug_stats() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    auto ms = [&](int i) { return g_prof[i] * 1000.0 / f.QuadPart; };
    LOGI("RSX draw path (Vulkan): %llu draws (%llu skipped), %llu sampling their own target, %.0f MB hashed, %.0f MB uploaded; ms: prep %.0f, targets %.0f, program %.0f, "
         "constants %.0f, state %.0f, textures %.0f, vertices %.0f, draw %.0f",
         (unsigned long long)g_prof_draws, (unsigned long long)g_skipped_draws, (unsigned long long)g_feedback_draws, g_tex_hashed / 1048576.0, g_tex_uploaded / 1048576.0,
         ms(P_PREP), ms(P_RT), ms(P_PROG), ms(P_USE), ms(P_STATE), ms(P_TEX), ms(P_VTX), ms(P_DRAW));
    LOGI("  vertex cache: %llu hits, %llu decoded, %llu kept, %llu MB", (unsigned long long)g_vcache_hits, (unsigned long long)g_vcache_misses,
         (unsigned long long)g_vcache_kept, (unsigned long long)(g_vcache_bytes >> 20));

    LOGI("  vertex cache misses: back-off %llu (%llu vertices), new key %llu (%llu), second time %llu (%llu), bytes changed %llu (%llu), stored %llu (%llu)",
         (unsigned long long)g_vc_why[0], (unsigned long long)g_vc_why_verts[0], (unsigned long long)g_vc_why[1], (unsigned long long)g_vc_why_verts[1], (unsigned long long)g_vc_why[2],
         (unsigned long long)g_vc_why_verts[2], (unsigned long long)g_vc_why[3], (unsigned long long)g_vc_why_verts[3], (unsigned long long)g_vc_why[4], (unsigned long long)g_vc_why_verts[4]);
    memset(g_vc_why, 0, sizeof(g_vc_why));
    memset(g_vc_why_verts, 0, sizeof(g_vc_why_verts));
    g_vcache_hits = g_vcache_misses = 0;
    memset(g_prof, 0, sizeof(g_prof));
    g_prof_draws = g_skipped_draws = g_tex_hashed = g_tex_uploaded = g_feedback_draws = 0;

    shaders_debug_stats();
}

typedef u16 __attribute__((aligned(1))) u16be_src;
typedef u32 __attribute__((aligned(1))) u32be_src;
static void flush() {
    const bool imm = g_ranges.empty() && g_inline.empty() && g_immediate_idx.empty();
    if (imm && g_imm_verts.empty()) return;
    u64 t0 = qpc();
    const ProgramInfo* prog = get_program();
    u64 t1 = qpc();
    g_prof[P_PROG] += t1 - t0;
    g_prof_draws++;
    textures_prepare(g_cur_fp_units);
    u64 t2 = qpc();
    g_prof[P_PREP] += t2 - t1;
    if (!bind_render_targets()) {
        clear_draw();
        return;
    }
    const Targets& t = current_targets();
    if (hud_skip_draw(reg(0x1A00))) {  // GT6's own course map, hidden (res_passes.h)
        clear_draw();
        return;
    }
    if (!g_settings.motion_blur && camera_blur_program((const u32*)vm_ptr(g_cur_fp_addr))) {
        clear_draw();
        return;
    }
    if (!g_settings.depth_of_field && depth_of_field_program((const u32*)vm_ptr(g_cur_fp_addr))) {
        clear_draw();
        return;
    }
    u64 t3 = qpc();
    g_prof[P_RT] += t3 - t2;
    {  // the fragment program's inline constants, as they are in memory now
        static float fpc[1024][4];
        u32 nc = glr::fp_constants(vm_ptr(g_cur_fp_addr), fpc, 1024);
        ubo_put(4, fpc, std::max(1u, nc) * 16);
    }
    VkCommandBuffer c = cmd();
    u64 tu = qpc();
    g_prof[P_USE] += tu - t3;
    apply_state(c, t);
    u64 t4 = qpc();
    g_prof[P_STATE] += t4 - tu;
    bind_textures(c, t);
    u64 t5 = qpc();
    g_prof[P_TEX] += t5 - t4;

    static std::vector<u32> idx;  // (kept between draws, as their room is)
    idx.clear();
    u32 lo = 0, hi = 0;
    VCacheEntry* vce = nullptr;
    bool admit = false, direct = false;
    static std::vector<u32> vkey;
    u64 vhash = 0;
    const bool vcache = g_inline.empty() && !imm && vcache_on();
    if (vcache) {
        vcache_key(vkey, g_indexed ? reg(0x173C) : 0);
        vhash = vcache_hash(vkey);
        vcache_sweep();
        vce = vcache_find(vkey, vhash);
        if (vce) {
            g_vcache_hits++;
            lo = vce->lo;
            hi = vce->hi;
            layout_attrs();
        } else {
            g_vcache_misses++;
        }
    }
    if (!g_inline.empty() || imm) {
        u32 n = imm ? fetch_immediate() : fetch_inline();
        for (u32 i = 0; i < n; i++) idx.push_back(i);
    } else if (!vce) {
        static std::vector<u32> raw;
        raw.clear();
        if (!g_immediate_idx.empty()) {
            raw = g_immediate_idx;
        } else if (g_indexed) {
            u32 ia = reg(0x181C), idma = reg(0x1820);
            u32 ea = (idma & 0xF) ? rsx::io_to_ea(ia) : rsx::LOCAL_BASE + ia;
            // GT6's course generator can leave its buffer's main memory address here (60xxxxxx for IO 00xxxxxx):
            // the RSX only looks at the low 28 bits of an IO offset.
            if (!ea && (idma & 0xF)) ea = rsx::io_to_ea(ia & 0x0FFFFFFF);
            bool u16 = (idma >> 4) & 1;
            if (!ea) {  // an offset with no IO mapping: leaves raw empty, so the draw is dropped below
                static int logged;
                if (logged++ < 20) LOGW("RSX: index buffer at unmapped IO offset %08x", ia);
            } else
            for (auto& r : g_ranges) {
                const size_t at = raw.size();
                raw.resize(at + r.count);
                u32* o = raw.data() + at;
                if (u16) {
                    const u16be_src* p = (const u16be_src*)vm_ptr(ea + 2 * r.first);
                    for (u32 i = 0; i < r.count; i++) o[i] = __builtin_bswap16(p[i]);
                } else {
                    const u32be_src* p = (const u32be_src*)vm_ptr(ea + 4 * r.first);
                    for (u32 i = 0; i < r.count; i++) o[i] = __builtin_bswap32(p[i]);
                }
            }
        } else {
            for (auto& r : g_ranges)
                for (u32 i = 0; i < r.count; i++) raw.push_back(r.first + i);
        }
        const bool restart_on = reg(0x1DAC) != 0;
        const u32 restart = reg(0x1DB0);
        u32 base_index = g_indexed ? reg(0x173C) : 0;
        lo = 0xFFFFFFFF;
        hi = 0;
        for (u32& v : raw) {
            if (restart_on && v == restart) {
                v = 0xFFFFFFFF;
                continue;
            }
            v += base_index;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (lo > hi || hi - lo > 4000000) {
            static int logged;
            if (logged++ < 20)
                LOGW("RSX: draw dropped: vertex range %u-%u for %zu indices (indexed %d, u16 %u, base %u, restart %u/%08x)", lo, hi, raw.size(), g_indexed,
                     (reg(0x1820) >> 4) & 1, reg(0x173C), reg(0x1DAC), reg(0x1DB0));
            clear_draw();
            return;
        }
        admit = vcache && vcache_admit(vhash, lo, hi);
        direct = !admit && fast_vertices();
        if (direct) layout_attrs();  // (decoded below, into the upload itself)
        else fetch_vertices(lo, hi);
        idx.resize(raw.size());
        for (size_t i = 0; i < raw.size(); i++) idx[i] = raw[i] == 0xFFFFFFFF ? 0xFFFFFFFF : raw[i] - lo;
    }
    if (!idx.empty() && (g_prim == 8 || g_prim == 9)) expand_quads(idx, g_prim);
    if (!idx.empty() && g_prim == 3) close_line_loops(idx);
    if (admit) vce = vcache_store(std::vector<u32>(vkey), vhash, lo, hi, idx);
    const size_t n_idx = vce ? vce->n_idx : idx.size();

    // the ring allocations above and below can start a new command buffer: everything set per command buffer last
    VkBuffer vb, ib;
    VkDeviceSize vb_off, ib_off;
    if (vce) {
        vb = vce->vbo.buffer;
        vb_off = vce->vbo.off;
        ib = vce->ibo.buffer;
        ib_off = vce->ibo.off;
    } else {
        const u64 vbytes = direct ? (u64)(hi - lo + 1) * g_vstride * 4 : g_vdata.size() * 4, ibytes = idx.size() * 4;
        // (both in one submission: memory from an earlier one may be reclaimed before this draw runs)
        u64 voff, ioff, sub;
        do {
            sub = submitted_value();
            voff = g_ring_stream.alloc(std::max<u64>(vbytes, 16), 16);
            ioff = g_ring_stream.alloc(std::max<u64>(ibytes, 4), 16);
        } while (sub != submitted_value());
        if (direct) {
            fetch_vertices_to(lo, hi, (float*)g_ring_stream.at(voff));
            static const bool check = getenv("GT6_VTX_CHECK") != nullptr;
            if (check) {  // the old decoder's floats against these
                static u64 draws, bad;
                fetch_vertices(lo, hi);
                static std::vector<float> got;
                got.resize(g_vdata.size());
                fetch_vertices_to(lo, hi, got.data());
                draws++;
                if (g_vdata.size() * 4 != vbytes || memcmp(got.data(), g_vdata.data(), vbytes) != 0) bad++;
                if ((draws & 0xFFFF) == 0 || (bad && bad < 20)) LOGI("vertex check: %llu draws decoded both ways, %llu differ", (unsigned long long)draws, (unsigned long long)bad);
            }
        } else {
            memcpy(g_ring_stream.at(voff), g_vdata.data(), vbytes);
        }
        memcpy(g_ring_stream.at(ioff), idx.data(), ibytes);
        vb = ib = g_ring_stream.buffer();
        vb_off = voff;
        ib_off = ioff;
    }
    u64 t6 = qpc();  // (with the upload, since the quick path decodes into it)
    g_prof[P_VTX] += t6 - t5;
    if (n_idx) {
        PipelineKey key;
        key.ph = g_cur_ph;
        for (int i = 0; i < t.n; i++) key.fmt[i] = (u32)t.color[i]->fmt;
        key.ds = t.depth ? (u32)t.depth->fmt : 0;
        key.topo = prim_class(g_prim) | (t.mv ? kMvPipeline : 0);
        {  // MSAA (vk_renderer.cpp): the targets' sample count
            const u32 ns = t.n ? t.color[0]->samples : t.depth ? t.depth->samples : 1;
            if (ns > 1) key.topo |= ns << 12;
        }
        VkPipeline p = pipeline_get(key, *prog);
        if (p) {
            if (t.mv) {
                if (!vcache && g_inline.empty() && !imm) {
                    vcache_key(vkey, g_indexed ? reg(0x173C) : 0);
                    vhash = vcache_hash(vkey);
                }
                mv_find(vhash ? (vhash ^ g_cur_ph) | 1 : 0, g_cur_ph);
                mv_put();
            }
            begin_rendering();
            c = cmd();
            if (c != VK_NULL_HANDLE && (!g_d_valid || !g_ubo_valid[0])) {  // a ring started a new command buffer: set it all again
                apply_state(c, t);
                bind_textures(c, t);
                static float fpc[1024][4];
                u32 nc = glr::fp_constants(vm_ptr(g_cur_fp_addr), fpc, 1024);
                ubo_put(4, fpc, std::max(1u, nc) * 16);
                if (t.mv) mv_put();
                begin_rendering();
                c = cmd();
            }
            if (g_bound_pipeline != p) {
                vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
                g_bound_pipeline = p;
            }
            if (!g_ubo_bound_valid || memcmp(g_ubo_bound, g_ubo_off, sizeof(g_ubo_off))) {
                vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, g_layout, 0, 1, &g_ubo_set, kBlocks, g_ubo_off);
                memcpy(g_ubo_bound, g_ubo_off, sizeof(g_ubo_off));
                g_ubo_bound_valid = true;
            }
            vkCmdBindVertexBuffers(c, 0, 1, &vb, &vb_off);
            vkCmdBindIndexBuffer(c, ib, ib_off, VK_INDEX_TYPE_UINT32);
            count_draw();  // (after the pass started: a query that starts with it has this draw in it)
            if (g_triple_n == 3) {  // true triple screens: each screen's view (rsx/gl/gl_vp.cpp)
                // the car's view: the rig's numbers; a race TV camera: its own zoom's, again whenever it changes
                static float tp[8], tp_tv = -1.0f;
                static u64 tp_log;
                const float tv = camera_view_triple_tv_fov();
                if (tv != tp_tv) {
                    tp_tv = tv;
                    if (tv > 0.0f) triple_tv_view_consts(tv, tp);
                    else triple_view_consts(camera_view_triple_game_fov(), tp);
                    const u64 now = host_time_us();
                    if (now >= tp_log) {
                        tp_log = now + 10000000;
                        LOGI("triple: view numbers (%s %.1f deg) %.4f %.4f %.4f %.4f / %.4f %.4f %.4f %.4f", tv > 0.0f ? "TV camera" : "car", tv * 57.29578f, tp[0], tp[1],
                             tp[2], tp[3], tp[4], tp[5], tp[6], tp[7]);
                    }
                }
                vkCmdPushConstants(c, g_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(tp), tp);
            }
            vkCmdDrawIndexed(c, (u32)n_idx, g_triple_n, 0, 0, 0);
            mark_draw_written(t);
        } else {
            g_skipped_draws++;
        }
    }
    {
        const u64 t7 = qpc();
        g_prof[P_DRAW] += t7 - t6;
        g_frame_draw_no++;
        if (t7 - t0 > g_slow_draw[0]) {
            const u64 st[P_COUNT] = {t2 - t1, t3 - t2, t1 - t0, tu - t3, t4 - tu, t5 - t4, t6 - t5, t7 - t6};
            int worst = 0;
            for (int i = 1; i < P_COUNT; i++)
                if (st[i] > st[worst]) worst = i;
            g_slow_draw[0] = t7 - t0;
            g_slow_draw[1] = g_frame_draw_no;
            g_slow_draw[2] = (u64)worst;
        }
    }
    if (g_state.depth_surface && ((reg(0x0A74) && reg(0x0A70)) || reg(0x0328))) g_state.depth_surface->gen++;
    clear_draw();
    // Handed to the GPU as the frame goes along: when the frame is read back for the SPUs, little is left for it to do.
    static u32 since_submit;
    u32 submit_every = 200;
    if (++since_submit >= submit_every) {
        since_submit = 0;
        flush_commands();
    }
}

// A run of transform program words or vertex constants (see renderer.h): as draw_method does for each.
void draw_method_run(u32 r, const u8* be_words, u32 n) {
    if (r >= 0x1F00) {
        for (u32 i = 0; i < n; i++) {
            u32 arg;
            memcpy(&arg, be_words + 4 * i, 4);
            arg = __builtin_bswap32(arg);
            if ((arg & 0x7F800000) == 0x7F800000) arg = (arg & 0x80000000) | 0x71800000;
            if (g_vc_cursor < 468 * 4) g_vp_consts[g_vc_cursor++] = arg;
        }
        g_vc_dirty = true;
        g_mv_snap = ~0u;
    } else {
        for (u32 i = 0; i < n; i++) {
            u32 arg;
            memcpy(&arg, be_words + 4 * i, 4);
            if (g_vp_cursor < 512 * 4) g_vp_ucode[g_vp_cursor++] = __builtin_bswap32(arg);
        }
    }
}

bool draw_method(u32 r, u32 arg) {
    if (r == 0x1D78) g_zminmax_written = true;
    if (r >= 0x0B80 && r < 0x0C00) {
        if (g_vp_cursor < 512 * 4) g_vp_ucode[g_vp_cursor++] = arg;
        return true;
    }
    if (r >= 0x1F00 && r < 0x1F80) {
        // SPU floats have no NaN or infinity: see gl_draw.cpp
        if ((arg & 0x7F800000) == 0x7F800000) arg = (arg & 0x80000000) | 0x71800000;
        if (g_vc_cursor < 468 * 4) g_vp_consts[g_vc_cursor++] = arg;
        g_vc_dirty = true;
        g_mv_snap = ~0u;
        return true;
    }
    switch (r) {
    case 0x1E9C: g_vp_cursor = (arg & 511) * 4; return true;
    case 0x1EFC: g_vc_cursor = (arg % 468) * 4; return true;
    case 0x1808:
        if (arg) {
            g_prim = arg;
            clear_draw();
        } else {
            rsx::g_gcm.draws.fetch_add(1, std::memory_order_relaxed);
            flush();
        }
        g_in_begin_end = arg != 0;
        return true;
    case 0x1814:
        g_indexed = false;
        g_ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1});
        return true;
    case 0x1824:
        g_indexed = true;
        g_ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1});
        return true;
    case 0x1818: g_inline.push_back(arg); return true;
    case 0x180C:
        g_immediate_idx.push_back(arg & 0xFFFF);
        g_immediate_idx.push_back(arg >> 16);
        return true;
    case 0x1810: g_immediate_idx.push_back(arg); return true;
    default:
        break;
    }
    if (vertex_data_method(r, arg)) return true;
    return r < 0x2000;
}

}  // namespace vkr
