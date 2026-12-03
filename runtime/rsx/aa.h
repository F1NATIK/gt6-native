// Anti-aliasing (launcher option anti_aliasing), shared by both renderers.
//
// FXAA: GT6's SPUs tone-map the 3D frame and write the finished picture into the display buffer, and only then does the
// GPU draw the HUD over it. So the edge filter runs on the rows the SPUs wrote, once, just before the first draw into
// that display buffer (or at the flip if nothing is drawn): the HUD's text and lines stay sharp. The rows are tracked
// per display buffer and only count when the 3D frame was read back for the SPUs a moment before (so movies and
// pictures the CPU writes there are left alone).
// MSAA: see the notes in each renderer (multisampled 3D view, resolved before anything reads it).
#pragma once
#include <cstdlib>

#include "core/common.h"
#include "core/settings.h"

// 0 off, 1 FXAA, 3 SMAA, 2/4/8 MSAA, 15/20 supersampling 1.5x/2x (main.cpp sets the internal resolution). GT6_AA overrides the ini; GT6_AA_AB=<seconds> turns it off and on again every that many
// seconds (a paused race shows the same scene both ways; the log says which is on).
inline int g_aa_live = -1;
inline int aa_setting() {
    if (g_aa_live < 0) {
        const char* e = getenv("GT6_AA");
        g_aa_live = e ? atoi(e) : g_settings.anti_aliasing;
        if (g_aa_live) LOGI("anti-aliasing: %s", g_aa_live == 1 ? "FXAA" : g_aa_live == 3 ? "SMAA" : g_aa_live == 5 ? "TAA (AMD FSR 4 native AA)" : g_aa_live == 15 ? "supersampling 1.5x" : g_aa_live == 20 ? "supersampling 2x" : g_aa_live == 2 ? "MSAA 2x" : g_aa_live == 4 ? "MSAA 4x" : "MSAA 8x");
    }
    return g_aa_live;
}
inline bool g_aa_ab_off;  // GT6_AA_AB: the off half
inline void aa_ab_tick() {
    static const char* ab = getenv("GT6_AA_AB");
    static u64 next;
    if (!ab || host_time_us() < next) return;
    next = host_time_us() + (u64)(atof(ab) * 1e6);
    g_aa_ab_off = !g_aa_ab_off;
    LOGI("anti-aliasing A/B: %s", g_aa_ab_off ? "off" : "on");
}
// The filter on the SPUs' picture: 1 FXAA, 3 SMAA, 0 none.
inline int aa_post_mode() { const int a = aa_setting(); return (a == 1 || a == 3) && !g_aa_ab_off ? a : 0; }
inline bool aa_fxaa_on() { return aa_post_mode() != 0; }

// ---- FXAA: which part of a display buffer the SPUs' picture covers since it was last filtered -----------------------
inline u64 g_aa_frame_flip = ~0ull;  // when the 3D frame was last read back for the SPUs
inline void aa_note_frame_readback(u64 flips) { g_aa_frame_flip = flips; }
struct AaRect {
    u32 addr = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;  // guest pixels, [x0, x1) x [y0, y1)
    u64 gen = 0;  // the surface's gen after the last of them arrived: anything drawn since (the HUD) means too late
};
inline AaRect g_aa_rect[4];  // one per display buffer being filled
// Rows the CPU/SPUs wrote into display buffer `addr`; gen: what its gen is once they are in.
inline void aa_note_rows(u32 addr, u32 x, u32 y, u32 w, u32 h, u64 flips, u64 gen) {
    if (!aa_fxaa_on() || flips - g_aa_frame_flip > 2 || w < 64 || h < 64) return;
    AaRect* r = nullptr;
    for (AaRect& a : g_aa_rect)
        if (a.addr == addr) r = &a;
    if (!r)
        for (AaRect& a : g_aa_rect)
            if (!a.addr) r = &a;
    if (!r) r = &g_aa_rect[0];
    if (r->addr != addr) *r = AaRect{addr, x, y, x + w, y + h};
    r->x0 = r->x0 < x ? r->x0 : x;
    r->y0 = r->y0 < y ? r->y0 : y;
    r->x1 = r->x1 > x + w ? r->x1 : x + w;
    r->y1 = r->y1 > y + h ? r->y1 : y + h;
    r->gen = gen;
}
// The part of `addr` still to filter (and forgotten): false if none, or if the GPU has drawn there since (gen).
inline bool aa_take_rect(u32 addr, u64 gen, AaRect* out) {
    for (AaRect& a : g_aa_rect)
        if (a.addr == addr) {
            *out = a;
            a = AaRect{};
            return aa_fxaa_on() && out->gen == gen && out->x1 > out->x0 && out->y1 > out->y0;
        }
    return false;
}

// The filter: one full-screen triangle into the display buffer's own image, scissored to the rect, reading a copy of
// it. A fast approximate edge filter in the manner of FXAA: where the local contrast is high it finds the edge's
// direction and how far along it the pixel is, and takes the colour from that far across the edge. Everything is
// in the picture's display values (as the SPUs wrote them); alpha is kept.
// AA_FXAA_HEAD is the renderer's own declarations: `src` (the copy) and `r` (x0, y0, x1 - 1, y1 - 1 in texels).
#define AA_FXAA_BODY                                                                                                    \
    "layout(location = 0) out vec4 o;\n"                                                                                \
    "ivec2 lo_c() { return ivec2(r.xy); }\n"                                                                            \
    "ivec2 hi_c() { return ivec2(r.zw); }\n"                                                                            \
    "vec4 at(ivec2 q) { return texelFetch(src, clamp(q, lo_c(), hi_c()), 0); }\n"                                       \
    "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"                                               \
    "float lum_at(ivec2 q) { return luma(at(q).rgb); }\n"                                                               \
    "vec4 bil(vec2 p) {\n" /* p in texel units, texel centres at .5 */                                                \
    "  vec2 g = p - 0.5, f = fract(g);\n"                                                                               \
    "  ivec2 i = ivec2(floor(g));\n"                                                                                    \
    "  return mix(mix(at(i), at(i + ivec2(1, 0)), f.x), mix(at(i + ivec2(0, 1)), at(i + ivec2(1, 1)), f.x), f.y);\n"   \
    "}\n"                                                                                                               \
    "float lum_bil(vec2 p) { return luma(bil(p).rgb); }\n"                                                              \
    "void main() {\n"                                                                                                   \
    "  ivec2 c = ivec2(gl_FragCoord.xy);\n"                                                                             \
    "  vec4 mid = at(c);\n"                                                                                             \
    "  float m = luma(mid.rgb);\n"                                                                                      \
    "  float n = lum_at(c + ivec2(0, 1)), s = lum_at(c - ivec2(0, 1)), e = lum_at(c + ivec2(1, 0)), w = lum_at(c - ivec2(1, 0));\n" \
    "  float top = max(m, max(max(n, s), max(e, w))), bot = min(m, min(min(n, s), min(e, w))), range = top - bot;\n"   \
    "  if (range < max(0.0625, top * 0.166)) { o = mid; return; }\n"                                                   \
    "  float ne = lum_at(c + ivec2(1, 1)), nw = lum_at(c + ivec2(-1, 1)), se = lum_at(c + ivec2(1, -1)), sw = lum_at(c + ivec2(-1, -1));\n" \
    /* how much of the pixel's own difference from its neighbours to smooth away (thin lines, single pixels) */        \
    "  float avg = (2.0 * (n + s + e + w) + ne + nw + se + sw) / 12.0;\n"                                              \
    "  float sub = smoothstep(0.0, 1.0, clamp(abs(avg - m) / range, 0.0, 1.0));\n"                                      \
    "  sub = sub * sub * 0.75;\n"                                                                                       \
    /* the edge runs along x when the change is mostly up-down */                                                      \
    "  float ch = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);\n"                     \
    "  float cv = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);\n"                     \
    "  bool along_x = ch >= cv;\n"                                                                                      \
    "  float l1 = along_x ? s : w, l2 = along_x ? n : e;\n"                                                             \
    "  float g1 = abs(l1 - m), g2 = abs(l2 - m);\n"                                                                     \
    "  float side = g1 >= g2 ? -1.0 : 1.0;\n" /* towards the steeper neighbour */                                     \
    "  float other = g1 >= g2 ? l1 : l2, grad = max(g1, g2) * 0.25, edge_l = 0.5 * (m + other);\n"                      \
    "  vec2 across = along_x ? vec2(0.0, side) : vec2(side, 0.0), dir = along_x ? vec2(1.0, 0.0) : vec2(0.0, 1.0);\n"   \
    "  vec2 p0 = vec2(c) + 0.5 + across * 0.5;\n" /* on the edge, between the two rows (or columns) */                \
    /* walk both ways along the edge until its contrast changes, in growing steps */                                   \
    "  const float steps[10] = float[](1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 4.0, 8.0, 12.0);\n"                          \
    "  vec2 pa = p0 - dir, pb = p0 + dir;\n"                                                                            \
    "  float da = lum_bil(pa) - edge_l, db = lum_bil(pb) - edge_l;\n"                                                   \
    "  bool doneA = abs(da) >= grad, doneB = abs(db) >= grad;\n"                                                        \
    "  for (int k = 1; k < 10 && !(doneA && doneB); k++) {\n"                                                           \
    "    if (!doneA) { pa -= dir * steps[k]; da = lum_bil(pa) - edge_l; doneA = abs(da) >= grad; }\n"                   \
    "    if (!doneB) { pb += dir * steps[k]; db = lum_bil(pb) - edge_l; doneB = abs(db) >= grad; }\n"                   \
    "  }\n"                                                                                                             \
    "  float ta = along_x ? p0.x - pa.x : p0.y - pa.y, tb = along_x ? pb.x - p0.x : pb.y - p0.y;\n"                    \
    "  bool nearer_a = ta < tb;\n"                                                                                      \
    "  float dn = nearer_a ? da : db;\n"                                                                                \
    /* only the end where the edge's contrast flips sign is the end of this pixel's step */                           \
    "  bool good = (dn < 0.0) != (m - edge_l < 0.0);\n"                                                                 \
    "  float off = good ? 0.5 - min(ta, tb) / (ta + tb) : 0.0;\n"                                                       \
    "  off = max(off, sub);\n"                                                                                          \
    "  o = vec4(bil(vec2(c) + 0.5 + across * off).rgb, mid.a);\n"                                                       \
    "}\n"

// SMAA-style filter (my own, without SMAA's precomputed area and search textures: the blending amount is worked out from
// the edge's shape in the shader, as morphological anti-aliasing does). Three passes over the same rect, each a
// full-screen triangle; the head declares the inputs and `r` (x0, y0, x1 - 1, y1 - 1 in texels).
// 1 edges (from `src`): r = an edge on the pixel's left side, g = on its top side (the row before), where the
// picture's brightness steps by more than a threshold and by at least half the biggest step around it.
#define AA_SMAA_COMMON                                                                                                  \
    "layout(location = 0) out vec4 o;\n"                                                                                \
    "ivec2 cl(ivec2 q) { return clamp(q, ivec2(r.xy), ivec2(r.zw)); }\n"                                                \
    "float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
#define AA_SMAA_EDGES_BODY                                                                                              \
    AA_SMAA_COMMON                                                                                                      \
    "float l_at(ivec2 q) { return luma(texelFetch(src, cl(q), 0).rgb); }\n"                                             \
    "void main() {\n"                                                                                                   \
    "  ivec2 c = ivec2(gl_FragCoord.xy);\n"                                                                             \
    "  float L = l_at(c), Ll = l_at(c - ivec2(1, 0)), Lt = l_at(c - ivec2(0, 1));\n"                                    \
    "  vec2 d = abs(L - vec2(Ll, Lt));\n"                                                                               \
    "  vec2 e = step(vec2(0.08), d);\n"                                                                                 \
    "  if (e.x + e.y == 0.0) { o = vec4(0.0); return; }\n"                                                              \
    "  float Lr = l_at(c + ivec2(1, 0)), Lb = l_at(c + ivec2(0, 1)), Lll = l_at(c - ivec2(2, 0)), Ltt = l_at(c - ivec2(0, 2));\n" \
    "  vec2 dm = max(abs(L - vec2(Lr, Lb)), abs(vec2(Ll, Lt) - vec2(Lll, Ltt)));\n"                                     \
    "  float m = max(max(dm.x, dm.y), max(d.x, d.y));\n"                                                                \
    "  e *= step(0.5 * m, d);\n"                                                                                        \
    "  o = vec4(e, 0.0, 1.0);\n"                                                                                        \
    "}\n"
// 2 weights (from `edg`, the edges): for the edge on the pixel's top side, how far it runs each way and whether it
// turns up or down at its ends gives the line the real silhouette follows across it; the area between that line and
// the edge is how much of the other side's colour belongs in each pixel. r: this pixel takes from the one above,
// g: the one above takes from this one; b, a the same for the left side.
#define AA_SMAA_WEIGHTS_BODY                                                                                            \
    AA_SMAA_COMMON                                                                                                      \
    "vec2 e_at(ivec2 q) { return texelFetch(edg, cl(q), 0).rg; }\n"                                                     \
    /* along: the direction the edge runs; side: towards the row (or column) before it; k: which edge flag */          \
    "vec2 weights(ivec2 c, ivec2 along, ivec2 side, int k, int kx) {\n"                                                  \
    "  int dl = 0, dr = 0;\n"                                                                                           \
    "  for (int i = 1; i <= 16; i++) { if (e_at(c - along * i)[k] < 0.5) break; dl = i; }\n"                           \
    "  for (int i = 1; i <= 16; i++) { if (e_at(c + along * i)[k] < 0.5) break; dr = i; }\n"                           \
    /* the crossing edges at each end: in this row (the line turns into it, +) or in the one before (-) */            \
    "  ivec2 a0 = c - along * dl, b0 = c + along * (dr + 1);\n"                                                         \
    "  float h1 = 0.5 * (e_at(a0)[kx] - e_at(a0 + side)[kx]), h2 = 0.5 * (e_at(b0)[kx] - e_at(b0 + side)[kx]);\n"     \
    "  if (dl == 16) h1 = 0.0;\n"                                                                                       \
    "  if (dr == 16) h2 = 0.0;\n"                                                                                       \
    "  float n = float(dl + dr + 1), t = float(dl) + 0.5, h;\n"                                                        \
    "  if (h1 != 0.0 && h2 != 0.0 && sign(h1) == sign(h2)) h = t < 0.5 * n ? h1 * (1.0 - t / (0.5 * n)) : h2 * (t / (0.5 * n) - 1.0);\n" \
    "  else if (h1 != 0.0 && h2 != 0.0) h = h1 + (h2 - h1) * t / n;\n"                                                \
    "  else if (h1 != 0.0) h = h1 * (1.0 - t / n);\n"                                                                  \
    "  else if (h2 != 0.0) h = h2 * (t / n);\n"                                                                        \
    "  else h = 0.0;\n"                                                                                                 \
    "  return vec2(max(h, 0.0), max(-h, 0.0));\n"                                                                       \
    "}\n"                                                                                                               \
    "void main() {\n"                                                                                                   \
    "  ivec2 c = ivec2(gl_FragCoord.xy);\n"                                                                             \
    "  vec2 e = e_at(c);\n"                                                                                             \
    "  vec4 w = vec4(0.0);\n"                                                                                           \
    "  if (e.y > 0.5) w.rg = weights(c, ivec2(1, 0), ivec2(0, -1), 1, 0);\n"                                            \
    "  if (e.x > 0.5) w.ba = weights(c, ivec2(0, 1), ivec2(-1, 0), 0, 1);\n"                                            \
    "  o = w;\n"                                                                                                        \
    "}\n"
// 3 blend (from `src` and `wgt`): each pixel mixes in its neighbours by the weights of the edges on its four sides.
#define AA_SMAA_BLEND_BODY                                                                                              \
    AA_SMAA_COMMON                                                                                                      \
    "vec4 c_at(ivec2 q) { return texelFetch(src, cl(q), 0); }\n"                                                        \
    "void main() {\n"                                                                                                   \
    "  ivec2 c = ivec2(gl_FragCoord.xy);\n"                                                                             \
    "  vec4 mid = c_at(c);\n"                                                                                           \
    "  vec4 own = texelFetch(wgt, cl(c), 0);\n"                                                                         \
    "  float wt = own.r, wl = own.b, wb = texelFetch(wgt, cl(c + ivec2(0, 1)), 0).g, wr = texelFetch(wgt, cl(c + ivec2(1, 0)), 0).a;\n" \
    "  float s = wt + wb + wl + wr;\n"                                                                                  \
    "  if (s <= 0.0) { o = mid; return; }\n"                                                                            \
    "  vec3 nb = (c_at(c - ivec2(0, 1)).rgb * wt + c_at(c + ivec2(0, 1)).rgb * wb + c_at(c - ivec2(1, 0)).rgb * wl + c_at(c + ivec2(1, 0)).rgb * wr) / s;\n" \
    "  o = vec4(mix(mid.rgb, nb, min(s, 1.0)), mid.a);\n"                                                               \
    "}\n"
