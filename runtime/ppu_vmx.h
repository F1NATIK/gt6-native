// VMX (AltiVec) helpers for translated PPU code. Included from ppu_rt.h.
// Registers are stored byte-reversed: guest element i of an N-element view is host lane N-1-i.
#pragma once

#define GB(v, i) (v).b[15 - (i)]
#define GSB(v, i) (v).sb[15 - (i)]
#define GH(v, i) (v).h[7 - (i)]
#define GSH(v, i) (v).sh[7 - (i)]
#define GW(v, i) (v).w[3 - (i)]
#define GSW(v, i) (v).sw[3 - (i)]
#define GF(v, i) (v).f[3 - (i)]

FI __m128i vrev_mask() { return _mm_set_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15); }

// ---- memory ------------------------------------------------------------------
FI v128 vld(u8* m, u32 a) {
    v128 r;
    r.i = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(m + (a & ~15u))), vrev_mask());
    return r;
}
FI void vst(u8* m, u32 a, const v128& v) {
    if (__builtin_expect(g_st_scan, 0) && (v.w[0] == 0x7FFFFFFFu || v.w[3] == 0x7FFFFFFFu)) st_scan_hit(a & ~15u);
    _mm_storeu_si128((__m128i*)(m + (a & ~15u)), _mm_shuffle_epi8(v.i, vrev_mask()));
}
FI void vsteb(u8* m, u32 a, const v128& v) { m[a] = GB(v, a & 15); }
FI void vsteh(u8* m, u32 a, const v128& v) { a &= ~1u; st16(m, a, GH(v, (a & 15) >> 1)); }
FI void vstew(u8* m, u32 a, const v128& v) { a &= ~3u; st32(m, a, GW(v, (a & 15) >> 2)); }
FI v128 vldl(u8* m, u32 a) {  // lvlx
    v128 r{};
    u32 eb = a & 15;
    for (u32 i = 0; i < 16 - eb; i++) GB(r, i) = m[a + i];
    return r;
}
FI v128 vldr(u8* m, u32 a) {  // lvrx
    v128 r{};
    u32 eb = a & 15, base = a & ~15u;
    for (u32 i = 0; i < eb; i++) GB(r, 16 - eb + i) = m[base + i];
    return r;
}
FI void vstl(u8* m, u32 a, const v128& v) {  // stvlx
    u32 eb = a & 15;
    for (u32 i = 0; i < 16 - eb; i++) m[a + i] = GB(v, i);
}
FI void vstr(u8* m, u32 a, const v128& v) {  // stvrx
    u32 eb = a & 15, base = a & ~15u;
    for (u32 i = 0; i < eb; i++) m[base + i] = GB(v, 16 - eb + i);
}
FI v128 v_lvsl(u32 a) {
    v128 r;
    for (u32 i = 0; i < 16; i++) GB(r, i) = (u8)((a & 15) + i);
    return r;
}
FI v128 v_lvsr(u32 a) {
    v128 r;
    for (u32 i = 0; i < 16; i++) GB(r, i) = (u8)(16 - (a & 15) + i);
    return r;
}

// ---- helpers -----------------------------------------------------------------
template <typename T, typename W>
FI T vsat(W x, W lo, W hi, u32& sat) {
    if (x < lo) { sat = 1; return (T)lo; }
    if (x > hi) { sat = 1; return (T)hi; }
    return (T)x;
}
FI f32 vftz(f32 x) {
    u32 b; memcpy(&b, &x, 4);
    if ((b & 0x7f800000u) == 0) b &= 0x80000000u;
    memcpy(&x, &b, 4);
    return x;
}
FI f32 vqnan(f32 x) {  // VMX propagates NaNs as quiet NaNs
    return x;
}

#define VEW(NAME, LANES, FIELD, EXPR)                         \
    FI v128 v_##NAME(const v128& a, const v128& b) {          \
        v128 r;                                               \
        for (int i = 0; i < LANES; i++) {                     \
            auto x = a.FIELD[i];                              \
            auto y = b.FIELD[i];                              \
            r.FIELD[i] = (std::remove_reference_t<decltype(r.FIELD[0])>)(EXPR);        \
        }                                                     \
        return r;                                             \
    }
#define VEWS(NAME, LANES, FIELD, WIDE, LO, HI, EXPR)          \
    FI v128 v_##NAME(u32& sat, const v128& a, const v128& b) { \
        v128 r;                                               \
        for (int i = 0; i < LANES; i++) {                     \
            WIDE x = a.FIELD[i];                              \
            WIDE y = b.FIELD[i];                              \
            r.FIELD[i] = vsat<std::remove_reference_t<decltype(r.FIELD[0])>, WIDE>((WIDE)(EXPR), (WIDE)(LO), (WIDE)(HI), sat); \
        }                                                     \
        return r;                                             \
    }

// ---- integer arithmetic ------------------------------------------------------
VEW(vaddubm, 16, b, x + y)
VEW(vadduhm, 8, h, x + y)
VEW(vadduwm, 4, w, x + y)
VEW(vsububm, 16, b, x - y)
VEW(vsubuhm, 8, h, x - y)
VEW(vsubuwm, 4, w, x - y)
VEWS(vaddubs, 16, b, s32, 0, 255, x + y)
VEWS(vadduhs, 8, h, s32, 0, 65535, x + y)
VEWS(vadduws, 4, w, s64, 0, 4294967295LL, x + y)
VEWS(vaddsbs, 16, sb, s32, -128, 127, x + y)
VEWS(vaddshs, 8, sh, s32, -32768, 32767, x + y)
VEWS(vaddsws, 4, sw, s64, INT32_MIN, INT32_MAX, x + y)
VEWS(vsububs, 16, b, s32, 0, 255, x - y)
VEWS(vsubuhs, 8, h, s32, 0, 65535, x - y)
VEWS(vsubuws, 4, w, s64, 0, 4294967295LL, x - y)
VEWS(vsubsbs, 16, sb, s32, -128, 127, x - y)
VEWS(vsubshs, 8, sh, s32, -32768, 32767, x - y)
VEWS(vsubsws, 4, sw, s64, INT32_MIN, INT32_MAX, x - y)
VEW(vaddcuw, 4, w, ((u64)x + (u64)y) >> 32)
VEW(vsubcuw, 4, w, x >= y ? 1 : 0)
VEW(vavgub, 16, b, ((u32)x + (u32)y + 1) >> 1)
VEW(vavguh, 8, h, ((u32)x + (u32)y + 1) >> 1)
VEW(vavguw, 4, w, ((u64)x + (u64)y + 1) >> 1)
VEW(vavgsb, 16, sb, ((s32)x + (s32)y + 1) >> 1)
VEW(vavgsh, 8, sh, ((s32)x + (s32)y + 1) >> 1)
VEW(vavgsw, 4, sw, ((s64)x + (s64)y + 1) >> 1)
VEW(vmaxub, 16, b, x > y ? x : y)
VEW(vmaxuh, 8, h, x > y ? x : y)
VEW(vmaxuw, 4, w, x > y ? x : y)
VEW(vmaxsb, 16, sb, x > y ? x : y)
VEW(vmaxsh, 8, sh, x > y ? x : y)
VEW(vmaxsw, 4, sw, x > y ? x : y)
VEW(vminub, 16, b, x < y ? x : y)
VEW(vminuh, 8, h, x < y ? x : y)
VEW(vminuw, 4, w, x < y ? x : y)
VEW(vminsb, 16, sb, x < y ? x : y)
VEW(vminsh, 8, sh, x < y ? x : y)
VEW(vminsw, 4, sw, x < y ? x : y)

// ---- logical -----------------------------------------------------------------
FI v128 v_vand(const v128& a, const v128& b) { v128 r; r.i = _mm_and_si128(a.i, b.i); return r; }
FI v128 v_vandc(const v128& a, const v128& b) { v128 r; r.i = _mm_andnot_si128(b.i, a.i); return r; }
FI v128 v_vor(const v128& a, const v128& b) { v128 r; r.i = _mm_or_si128(a.i, b.i); return r; }
FI v128 v_vxor(const v128& a, const v128& b) { v128 r; r.i = _mm_xor_si128(a.i, b.i); return r; }
FI v128 v_vnor(const v128& a, const v128& b) {
    v128 r; r.i = _mm_xor_si128(_mm_or_si128(a.i, b.i), _mm_set1_epi32(-1)); return r;
}
FI v128 v_vsel(const v128& a, const v128& b, const v128& c) {
    v128 r; r.i = _mm_or_si128(_mm_and_si128(b.i, c.i), _mm_andnot_si128(c.i, a.i)); return r;
}

// ---- shifts / rotates --------------------------------------------------------
VEW(vrlb, 16, b, (u8)((x << (y & 7)) | (x >> ((8 - (y & 7)) & 7))))
VEW(vrlh, 8, h, (u16)((x << (y & 15)) | (x >> ((16 - (y & 15)) & 15))))
VEW(vrlw, 4, w, (u32)((x << (y & 31)) | (x >> ((32 - (y & 31)) & 31))))
VEW(vslb, 16, b, (u8)(x << (y & 7)))
VEW(vslh, 8, h, (u16)(x << (y & 15)))
VEW(vslw, 4, w, (u32)(x << (y & 31)))
VEW(vsrb, 16, b, (u8)(x >> (y & 7)))
VEW(vsrh, 8, h, (u16)(x >> (y & 15)))
VEW(vsrw, 4, w, (u32)(x >> (y & 31)))
VEW(vsrab, 16, sb, (s8)(x >> (y & 7)))
VEW(vsrah, 8, sh, (s16)(x >> (y & 15)))
VEW(vsraw, 4, sw, (s32)(x >> (y & 31)))
FI v128 v_vsl(const v128& a, const v128& b) { v128 r; r.q = a.q << (GB(b, 15) & 7); return r; }
FI v128 v_vsr(const v128& a, const v128& b) { v128 r; r.q = a.q >> (GB(b, 15) & 7); return r; }
FI v128 v_vslo(const v128& a, const v128& b) {
    u32 n = (GB(b, 15) >> 3) & 15; v128 r; r.q = n ? a.q << (n * 8) : a.q; return r;
}
FI v128 v_vsro(const v128& a, const v128& b) {
    u32 n = (GB(b, 15) >> 3) & 15; v128 r; r.q = n ? a.q >> (n * 8) : a.q; return r;
}
FI v128 v_vsldoi(const v128& a, const v128& b, u32 sh) {
    v128 r;
    if (!sh) return a;
    r.q = (a.q << (sh * 8)) | (b.q >> (128 - sh * 8));
    return r;
}

// ---- permute / merge / splat -------------------------------------------------
FI v128 v_vperm(const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 16; i++) {
        u32 k = GB(c, i) & 31;
        GB(r, i) = k < 16 ? GB(a, k) : GB(b, k - 16);
    }
    return r;
}
FI v128 v_vmrghb(const v128& a, const v128& b) {
    v128 r; for (int i = 0; i < 8; i++) { GB(r, 2 * i) = GB(a, i); GB(r, 2 * i + 1) = GB(b, i); } return r;
}
FI v128 v_vmrglb(const v128& a, const v128& b) {
    v128 r; for (int i = 0; i < 8; i++) { GB(r, 2 * i) = GB(a, i + 8); GB(r, 2 * i + 1) = GB(b, i + 8); } return r;
}
FI v128 v_vmrghh(const v128& a, const v128& b) {
    v128 r; for (int i = 0; i < 4; i++) { GH(r, 2 * i) = GH(a, i); GH(r, 2 * i + 1) = GH(b, i); } return r;
}
FI v128 v_vmrglh(const v128& a, const v128& b) {
    v128 r; for (int i = 0; i < 4; i++) { GH(r, 2 * i) = GH(a, i + 4); GH(r, 2 * i + 1) = GH(b, i + 4); } return r;
}
FI v128 v_vmrghw(const v128& a, const v128& b) {
    v128 r; GW(r, 0) = GW(a, 0); GW(r, 1) = GW(b, 0); GW(r, 2) = GW(a, 1); GW(r, 3) = GW(b, 1); return r;
}
FI v128 v_vmrglw(const v128& a, const v128& b) {
    v128 r; GW(r, 0) = GW(a, 2); GW(r, 1) = GW(b, 2); GW(r, 2) = GW(a, 3); GW(r, 3) = GW(b, 3); return r;
}
FI v128 v_vspltb(const v128& b, u32 u) { v128 r; r.i = _mm_set1_epi8((char)GB(b, u & 15)); return r; }
FI v128 v_vsplth(const v128& b, u32 u) { v128 r; r.i = _mm_set1_epi16((short)GH(b, u & 7)); return r; }
FI v128 v_vspltw(const v128& b, u32 u) { v128 r; r.i = _mm_set1_epi32((int)GW(b, u & 3)); return r; }
FI v128 v_vspltisb(s32 s) { v128 r; r.i = _mm_set1_epi8((char)s); return r; }
FI v128 v_vspltish(s32 s) { v128 r; r.i = _mm_set1_epi16((short)s); return r; }
FI v128 v_vspltisw(s32 s) { v128 r; r.i = _mm_set1_epi32(s); return r; }

// ---- pack / unpack -----------------------------------------------------------
FI v128 v_vpkuhum(const v128& a, const v128& b) {
    v128 r; for (int i = 0; i < 8; i++) { GB(r, i) = (u8)GH(a, i); GB(r, i + 8) = (u8)GH(b, i); } return r;
}
FI v128 v_vpkuwum(const v128& a, const v128& b) {
    v128 r; for (int i = 0; i < 4; i++) { GH(r, i) = (u16)GW(a, i); GH(r, i + 4) = (u16)GW(b, i); } return r;
}
#define VPK8(NAME, SRC, LO, HI)                                                          \
    FI v128 v_##NAME(u32& sat, const v128& a, const v128& b) {                           \
        v128 r;                                                                          \
        for (int i = 0; i < 8; i++) {                                                    \
            GB(r, i) = (u8)vsat<s32, s32>((s32)SRC(a, i), LO, HI, sat);                  \
            GB(r, i + 8) = (u8)vsat<s32, s32>((s32)SRC(b, i), LO, HI, sat);              \
        }                                                                                \
        return r;                                                                        \
    }
#define VPK16(NAME, SRC, LO, HI)                                                         \
    FI v128 v_##NAME(u32& sat, const v128& a, const v128& b) {                           \
        v128 r;                                                                          \
        for (int i = 0; i < 4; i++) {                                                    \
            GH(r, i) = (u16)vsat<s64, s64>((s64)SRC(a, i), LO, HI, sat);                 \
            GH(r, i + 4) = (u16)vsat<s64, s64>((s64)SRC(b, i), LO, HI, sat);             \
        }                                                                                \
        return r;                                                                        \
    }
VPK8(vpkuhus, GH, 0, 255)
VPK8(vpkshus, GSH, 0, 255)
VPK8(vpkshss, GSH, -128, 127)
VPK16(vpkuwus, GW, 0, 65535)
VPK16(vpkswus, GSW, 0, 65535)
VPK16(vpkswss, GSW, -32768, 32767)
FI v128 v_vpkpx(const v128& a, const v128& b) {
    v128 r;
    for (int i = 0; i < 8; i++) {
        u32 w = i < 4 ? GW(a, i) : GW(b, i - 4);
        GH(r, i) = (u16)((((w >> 24) & 1) << 15) | (((w >> 19) & 31) << 10) | (((w >> 11) & 31) << 5) | ((w >> 3) & 31));
    }
    return r;
}
FI v128 v_vupkhsb(const v128& b) { v128 r; for (int i = 0; i < 8; i++) GSH(r, i) = GSB(b, i); return r; }
FI v128 v_vupklsb(const v128& b) { v128 r; for (int i = 0; i < 8; i++) GSH(r, i) = GSB(b, i + 8); return r; }
FI v128 v_vupkhsh(const v128& b) { v128 r; for (int i = 0; i < 4; i++) GSW(r, i) = GSH(b, i); return r; }
FI v128 v_vupklsh(const v128& b) { v128 r; for (int i = 0; i < 4; i++) GSW(r, i) = GSH(b, i + 4); return r; }
FI u32 vupkpx1(u16 h) {
    return ((h & 0x8000) ? 0xFF000000u : 0) | (((h >> 10) & 31u) << 16) | (((h >> 5) & 31u) << 8) | (h & 31u);
}
FI v128 v_vupkhpx(const v128& b) { v128 r; for (int i = 0; i < 4; i++) GW(r, i) = vupkpx1(GH(b, i)); return r; }
FI v128 v_vupklpx(const v128& b) { v128 r; for (int i = 0; i < 4; i++) GW(r, i) = vupkpx1(GH(b, i + 4)); return r; }

// ---- multiply ----------------------------------------------------------------
#define VMULEO(NAME, SRC, DST, N, T, OFF)                                                  \
    FI v128 v_##NAME(const v128& a, const v128& b) {                                       \
        v128 r;                                                                            \
        for (int i = 0; i < N; i++) DST(r, i) = (T)SRC(a, 2 * i + OFF) * (T)SRC(b, 2 * i + OFF); \
        return r;                                                                          \
    }
VMULEO(vmuleub, GB, GH, 8, u32, 0)
VMULEO(vmuloub, GB, GH, 8, u32, 1)
VMULEO(vmulesb, GSB, GSH, 8, s32, 0)
VMULEO(vmulosb, GSB, GSH, 8, s32, 1)
VMULEO(vmuleuh, GH, GW, 4, u32, 0)
VMULEO(vmulouh, GH, GW, 4, u32, 1)
VMULEO(vmulesh, GSH, GSW, 4, s32, 0)
VMULEO(vmulosh, GSH, GSW, 4, s32, 1)
FI v128 v_vmhaddshs(u32& sat, const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 8; i++) r.sh[i] = vsat<s16, s32>(((s32)a.sh[i] * b.sh[i] >> 15) + c.sh[i], -32768, 32767, sat);
    return r;
}
FI v128 v_vmhraddshs(u32& sat, const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 8; i++)
        r.sh[i] = vsat<s16, s32>((((s32)a.sh[i] * b.sh[i] + 0x4000) >> 15) + c.sh[i], -32768, 32767, sat);
    return r;
}
FI v128 v_vmladduhm(const v128& a, const v128& b, const v128& c) {
    v128 r; for (int i = 0; i < 8; i++) r.h[i] = (u16)(a.h[i] * b.h[i] + c.h[i]); return r;
}
FI v128 v_vmsumubm(const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        u32 s = c.w[i];
        for (int j = 0; j < 4; j++) s += (u32)a.b[4 * i + j] * b.b[4 * i + j];
        r.w[i] = s;
    }
    return r;
}
FI v128 v_vmsummbm(const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        s32 s = c.sw[i];
        for (int j = 0; j < 4; j++) s += (s32)a.sb[4 * i + j] * (s32)b.b[4 * i + j];
        r.sw[i] = s;
    }
    return r;
}
FI v128 v_vmsumuhm(const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 4; i++) r.w[i] = c.w[i] + (u32)a.h[2 * i] * b.h[2 * i] + (u32)a.h[2 * i + 1] * b.h[2 * i + 1];
    return r;
}
FI v128 v_vmsumuhs(u32& sat, const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        u64 s = (u64)c.w[i] + (u64)a.h[2 * i] * b.h[2 * i] + (u64)a.h[2 * i + 1] * b.h[2 * i + 1];
        r.w[i] = vsat<u32, s64>((s64)s, 0, 4294967295LL, sat);
    }
    return r;
}
FI v128 v_vmsumshm(const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 4; i++)
        r.sw[i] = (s32)((u32)c.sw[i] + (u32)((s32)a.sh[2 * i] * b.sh[2 * i]) + (u32)((s32)a.sh[2 * i + 1] * b.sh[2 * i + 1]));
    return r;
}
FI v128 v_vmsumshs(u32& sat, const v128& a, const v128& b, const v128& c) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        s64 s = (s64)c.sw[i] + (s64)a.sh[2 * i] * b.sh[2 * i] + (s64)a.sh[2 * i + 1] * b.sh[2 * i + 1];
        r.sw[i] = vsat<s32, s64>(s, INT32_MIN, INT32_MAX, sat);
    }
    return r;
}
FI v128 v_vsum4ubs(u32& sat, const v128& a, const v128& b) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        u64 s = b.w[i];
        for (int j = 0; j < 4; j++) s += a.b[4 * i + j];
        r.w[i] = vsat<u32, s64>((s64)s, 0, 4294967295LL, sat);
    }
    return r;
}
FI v128 v_vsum4sbs(u32& sat, const v128& a, const v128& b) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        s64 s = b.sw[i];
        for (int j = 0; j < 4; j++) s += a.sb[4 * i + j];
        r.sw[i] = vsat<s32, s64>(s, INT32_MIN, INT32_MAX, sat);
    }
    return r;
}
FI v128 v_vsum4shs(u32& sat, const v128& a, const v128& b) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        s64 s = (s64)b.sw[i] + a.sh[2 * i] + a.sh[2 * i + 1];
        r.sw[i] = vsat<s32, s64>(s, INT32_MIN, INT32_MAX, sat);
    }
    return r;
}
FI v128 v_vsum2sws(u32& sat, const v128& a, const v128& b) {
    v128 r{};
    GSW(r, 1) = vsat<s32, s64>((s64)GSW(a, 0) + GSW(a, 1) + GSW(b, 1), INT32_MIN, INT32_MAX, sat);
    GSW(r, 3) = vsat<s32, s64>((s64)GSW(a, 2) + GSW(a, 3) + GSW(b, 3), INT32_MIN, INT32_MAX, sat);
    return r;
}
FI v128 v_vsumsws(u32& sat, const v128& a, const v128& b) {
    v128 r{};
    GSW(r, 3) = vsat<s32, s64>((s64)GSW(a, 0) + GSW(a, 1) + GSW(a, 2) + GSW(a, 3) + GSW(b, 3), INT32_MIN, INT32_MAX, sat);
    return r;
}

// ---- floating point ----------------------------------------------------------
#define VF2(NAME, EXPR)                                        \
    FI v128 v_##NAME(const v128& a, const v128& b) {           \
        v128 r;                                                \
        for (int i = 0; i < 4; i++) {                          \
            f32 x = vftz(a.f[i]), y = vftz(b.f[i]);            \
            r.f[i] = vftz(EXPR);                               \
        }                                                      \
        return r;                                              \
    }
#define VF1(NAME, EXPR)                                        \
    FI v128 v_##NAME(const v128& b) {                          \
        v128 r;                                                \
        for (int i = 0; i < 4; i++) {                          \
            f32 x = vftz(b.f[i]);                              \
            r.f[i] = vftz(EXPR);                               \
        }                                                      \
        return r;                                              \
    }
VF2(vaddfp, x + y)
VF2(vsubfp, x - y)
VF2(vmaxfp, (x != x || y != y) ? (x != x ? x : y) : (x > y ? x : y))
VF2(vminfp, (x != x || y != y) ? (x != x ? x : y) : (x < y ? x : y))
VF1(vrefp, 1.0f / x)
VF1(vrsqrtefp, 1.0f / sqrtf(x))
VF1(vexptefp, exp2f(x))
VF1(vlogefp, log2f(x))
VF1(vrfin, nearbyintf(x))
VF1(vrfiz, truncf(x))
VF1(vrfip, ceilf(x))
VF1(vrfim, floorf(x))
FI v128 v_vmaddfp(const v128& a, const v128& c, const v128& b) {
    v128 r;
    for (int i = 0; i < 4; i++) r.f[i] = vftz(fmaf(vftz(a.f[i]), vftz(c.f[i]), vftz(b.f[i])));
    return r;
}
FI v128 v_vnmsubfp(const v128& a, const v128& c, const v128& b) {
    v128 r;
    for (int i = 0; i < 4; i++) r.f[i] = vftz(-fmaf(vftz(a.f[i]), vftz(c.f[i]), -vftz(b.f[i])));
    return r;
}
FI v128 v_vcfux(const v128& b, u32 u) {
    v128 r; for (int i = 0; i < 4; i++) r.f[i] = (f32)((f64)b.w[i] / (f64)(1ULL << u)); return r;
}
FI v128 v_vcfsx(const v128& b, u32 u) {
    v128 r; for (int i = 0; i < 4; i++) r.f[i] = (f32)((f64)b.sw[i] / (f64)(1ULL << u)); return r;
}
FI v128 v_vctuxs(u32& sat, const v128& b, u32 u) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        f64 x = (f64)b.f[i] * (f64)(1ULL << u);
        if (x != x) { r.w[i] = 0; sat = 1; continue; }
        if (x >= 4294967295.0) { r.w[i] = 0xFFFFFFFFu; sat = 1; }
        else if (x < 0) { r.w[i] = 0; if (x <= -1.0) sat = 1; }
        else r.w[i] = (u32)x;
    }
    return r;
}
FI v128 v_vctsxs(u32& sat, const v128& b, u32 u) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        f64 x = (f64)b.f[i] * (f64)(1ULL << u);
        if (x != x) { r.sw[i] = 0; sat = 1; continue; }
        if (x >= 2147483647.0) { r.sw[i] = INT32_MAX; sat = 1; }
        else if (x <= -2147483648.0) { r.sw[i] = INT32_MIN; sat = 1; }
        else r.sw[i] = (s32)x;
    }
    return r;
}

// ---- compares ----------------------------------------------------------------
VEW(vcmpequb, 16, b, x == y ? 0xFF : 0)
VEW(vcmpequh, 8, h, x == y ? 0xFFFF : 0)
VEW(vcmpequw, 4, w, x == y ? 0xFFFFFFFFu : 0)
VEW(vcmpgtub, 16, b, x > y ? 0xFF : 0)
VEW(vcmpgtuh, 8, h, x > y ? 0xFFFF : 0)
VEW(vcmpgtuw, 4, w, x > y ? 0xFFFFFFFFu : 0)
VEW(vcmpgtsb, 16, sb, x > y ? -1 : 0)
VEW(vcmpgtsh, 8, sh, x > y ? -1 : 0)
VEW(vcmpgtsw, 4, sw, x > y ? -1 : 0)
#define VFC(NAME, EXPR)                                                 \
    FI v128 v_##NAME(const v128& a, const v128& b) {                    \
        v128 r;                                                         \
        for (int i = 0; i < 4; i++) {                                   \
            f32 x = vftz(a.f[i]), y = vftz(b.f[i]);                     \
            r.w[i] = (EXPR) ? 0xFFFFFFFFu : 0;                          \
        }                                                               \
        return r;                                                       \
    }
VFC(vcmpeqfp, x == y)
VFC(vcmpgefp, x >= y)
VFC(vcmpgtfp, x > y)
FI v128 v_vcmpbfp(const v128& a, const v128& b) {
    v128 r;
    for (int i = 0; i < 4; i++) {
        f32 x = vftz(a.f[i]), y = vftz(b.f[i]);
        u32 v = 0;
        if (!(x <= y)) v |= 0x80000000u;
        if (!(x >= -y)) v |= 0x40000000u;
        r.w[i] = v;
    }
    return r;
}
FI void vcr6(PPUContext& c, const v128& v, bool bounds = false) {
    bool all1 = v.d[0] == ~0ULL && v.d[1] == ~0ULL;
    bool all0 = v.d[0] == 0 && v.d[1] == 0;
    c.cr[24] = bounds ? 0 : all1;
    c.cr[25] = 0;
    c.cr[26] = all0;
    c.cr[27] = 0;
}
FI v128 v_mfvscr(PPUContext& c) {
    v128 r{};
    GW(r, 3) = (c.vscr_nj << 16) | c.vscr_sat;
    return r;
}
FI void v_mtvscr(PPUContext& c, const v128& b) {
    u32 w = GW(b, 3);
    c.vscr_nj = (w >> 16) & 1;
    c.vscr_sat = w & 1;
}
