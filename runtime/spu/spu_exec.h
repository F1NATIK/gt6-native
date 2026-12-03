// SPU instruction semantics: exec<OP> runs one instruction of opcode OP. The interpreter calls it
// through a table; compiled blocks call it with constant instruction words, so the operand
// decoding folds away and only the operation is left.
// Registers are only ever touched as whole __m128i values (never through the other members of v128):
// a compiled block's registers then stay plain vector values for the compiler, which keeps them in host
// registers; element-wise access to them made it split registers into scalar pieces and glue them back.
#pragma once
#include <cmath>

#include "spu/spu.h"
#include "spu/spu_channels.h"

namespace spu {

// ---- operand helpers ----------------------------------------------------------------
#define RT (w & 0x7F)
#define RA ((w >> 7) & 0x7F)
#define RB ((w >> 14) & 0x7F)
#define RC (w & 0x7F)
#define RT4 ((w >> 21) & 0x7F)
#define I7 ((s32)((w >> 14) & 0x7F) << 25 >> 25)
#define U7 ((w >> 14) & 0x7F)
#define I8 ((w >> 14) & 0xFF)
#define I10 ((s32)((w >> 14) & 0x3FF) << 22 >> 22)
#define I16 ((s32)((w >> 7) & 0xFFFF) << 16 >> 16)
#define U16 ((w >> 7) & 0xFFFF)
#define U18 ((w >> 7) & 0x3FFFF)

#if defined(__AVX512F__) && defined(__AVX512VL__) && defined(__AVX512BW__) && defined(__AVX512DQ__)
#define SPU_AVX512 1
#else
#define SPU_AVX512 0
#endif

// The preferred slot (SPU word 0) is host lane 3.
static inline u32 pref(__m128i v) { return (u32)_mm_extract_epi32(v, 3); }
static inline __m128i pref_only(u32 x) { return _mm_set_epi32((int)x, 0, 0, 0); }
static inline __m128i ls_load(const u8* ls, u32 a) {
    return _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + (a & 0x3FFF0))), vrev_mask());
}
static inline void ls_store(Thread& t, u8* ls, u32 a, __m128i v) {
    const u32 p = (a & 0x3FFF0) >> 12;
    // (before the store: the page may have to be looked at as it was written from outside)
    if (__builtin_expect((t.live_lines[p] >> ((a >> 6) & 63)) & 1, 0)) store_into_code(t, p, (a >> 6) & 63);
    _mm_storeu_si128((__m128i*)(ls + (a & 0x3FFF0)), _mm_shuffle_epi8(v, vrev_mask()));
}
// 2^e for the conversion scales (an exact double, without a library call)
static inline f64 pow2(int e) {
    u64 b = (u64)(1023 + e) << 52;
    f64 d;
    memcpy(&d, &b, 8);
    return d;
}
static inline __m128 fv(__m128i v) { return _mm_castsi128_ps(v); }
static inline __m128i iv(__m128 v) { return _mm_castps_si128(v); }

// ---- instruction ids ------------------------------------------------------------------
enum Op : u8 {
    O_UNK, O_STOP, O_LNOP, O_SYNC, O_DSYNC, O_MFSPR, O_RDCH, O_RCHCNT, O_SF, O_OR, O_BG, O_SFH, O_NOR, O_ABSDB,
    O_ROT, O_ROTM, O_ROTMA, O_SHL, O_ROTH, O_ROTHM, O_ROTMAH, O_SHLH, O_ROTI, O_ROTMI, O_ROTMAI, O_SHLI,
    O_ROTHI, O_ROTHMI, O_ROTMAHI, O_SHLHI, O_A, O_AND, O_CG, O_AH, O_NAND, O_AVGB, O_MTSPR, O_WRCH, O_BIZ,
    O_BINZ, O_BIHZ, O_BIHNZ, O_STOPD, O_STQX, O_BI, O_BISL, O_IRET, O_BISLED, O_HBR, O_GB, O_GBH, O_GBB, O_FSM,
    O_FSMH, O_FSMB, O_FREST, O_FRSQEST, O_LQX, O_ROTQBYBI, O_ROTQMBYBI, O_SHLQBYBI, O_CBX, O_CHX, O_CWX, O_CDX,
    O_ROTQBI, O_ROTQMBI, O_SHLQBI, O_ROTQBY, O_ROTQMBY, O_SHLQBY, O_ORX, O_CBD, O_CHD, O_CWD, O_CDD, O_ROTQBII,
    O_ROTQMBII, O_SHLQBII, O_ROTQBYI, O_ROTQMBYI, O_SHLQBYI, O_NOP, O_CGT, O_XOR, O_CGTH, O_EQV, O_CGTB, O_SUMB,
    O_HGT, O_CLZ, O_XSWD, O_XSHW, O_CNTB, O_XSBH, O_CLGT, O_ANDC, O_FCGT, O_DFCGT, O_FA, O_FS, O_FM, O_CLGTH,
    O_ORC, O_FCMGT, O_DFCMGT, O_DFA, O_DFS, O_DFM, O_CLGTB, O_HLGT, O_DFMA, O_DFMS, O_DFNMS, O_DFNMA, O_CEQ,
    O_MPYHHU, O_ADDX, O_SFX, O_CGX, O_BGX, O_MPYHHA, O_MPYHHAU, O_FSCRRD, O_FESD, O_FRDS, O_FSCRWR, O_DFTSV,
    O_FCEQ, O_DFCEQ, O_MPY, O_MPYH, O_MPYHH, O_MPYS, O_CEQH, O_FCMEQ, O_DFCMEQ, O_MPYU, O_CEQB, O_FI, O_HEQ,
    O_CFLTS, O_CFLTU, O_CSFLT, O_CUFLT, O_BRZ, O_STQA, O_BRNZ, O_BRHZ, O_BRHNZ, O_STQR, O_BRA, O_LQA, O_BRASL,
    O_BR, O_FSMBI, O_BRSL, O_LQR, O_IL, O_ILHU, O_ILH, O_IOHL, O_ORI, O_ORHI, O_ORBI, O_SFI, O_SFHI, O_ANDI,
    O_ANDHI, O_ANDBI, O_AI, O_AHI, O_STQD, O_LQD, O_XORI, O_XORHI, O_XORBI, O_CGTI, O_CGTHI, O_CGTBI, O_HGTI,
    O_CLGTI, O_CLGTHI, O_CLGTBI, O_HLGTI, O_MPYI, O_MPYUI, O_CEQI, O_CEQHI, O_CEQBI, O_HEQI, O_HBRA, O_HBRR,
    O_ILA, O_SELB, O_SHUFB, O_MPYA, O_FNMS, O_FMA, O_FMS, O_COUNT,
};

// Per-lane scalar forms for the rare operations SIMD has no short form for: they work on copies, so
// the registers themselves stay vector values.
template <class F>
static inline __m128i lanes32(__m128i a, __m128i b, __m128i d, F f) {
    alignas(16) u32 x[4], y[4], z[4], r[4];
    _mm_store_si128((__m128i*)x, a);
    _mm_store_si128((__m128i*)y, b);
    _mm_store_si128((__m128i*)z, d);
    for (int i = 0; i < 4; i++) r[i] = f(x[i], y[i], z[i]);
    return _mm_load_si128((const __m128i*)r);
}
template <class F>
static inline __m128i lanes16(__m128i a, __m128i b, F f) {
    alignas(16) u16 x[8], y[8], r[8];
    _mm_store_si128((__m128i*)x, a);
    _mm_store_si128((__m128i*)y, b);
    for (int i = 0; i < 8; i++) r[i] = f(x[i], y[i]);
    return _mm_load_si128((const __m128i*)r);
}

// Unsigned compares
static inline __m128i gtu32(__m128i a, __m128i b) {
    __m128i s = _mm_set1_epi32((int)0x80000000);
    return _mm_cmpgt_epi32(_mm_xor_si128(a, s), _mm_xor_si128(b, s));
}
static inline __m128i gtu16(__m128i a, __m128i b) {
    __m128i s = _mm_set1_epi16((short)0x8000);
    return _mm_cmpgt_epi16(_mm_xor_si128(a, s), _mm_xor_si128(b, s));
}
static inline __m128i gtu8(__m128i a, __m128i b) {
    __m128i s = _mm_set1_epi8((char)0x80);
    return _mm_cmpgt_epi8(_mm_xor_si128(a, s), _mm_xor_si128(b, s));
}
static inline __m128i not128(__m128i a) { return _mm_xor_si128(a, _mm_set1_epi32(-1)); }

// Masks from bits: host element k takes bit k of m (host element k is SPU element N-1-k, and the SPU
// masks are written most significant bit first).
static inline __m128i mask_bytes(u32 m) {
    __m128i bits = _mm_setr_epi8(1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128);
    __m128i rep = _mm_shuffle_epi8(_mm_set1_epi16((short)m), _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1));
    return _mm_cmpeq_epi8(_mm_and_si128(rep, bits), bits);
}
static inline __m128i mask_halves(u32 m) {
    __m128i bits = _mm_setr_epi16(1, 2, 4, 8, 16, 32, 64, 128);
    return _mm_cmpeq_epi16(_mm_and_si128(_mm_set1_epi16((short)m), bits), bits);
}
static inline __m128i mask_words(u32 m) {
    __m128i bits = _mm_setr_epi32(1, 2, 4, 8);
    return _mm_cmpeq_epi32(_mm_and_si128(_mm_set1_epi32((int)m), bits), bits);
}

// Shuffle controls of the generate-controls-for-insertion instructions: SPU byte i is 0x10 + i outside
// the inserted element, the element's own byte numbers inside it (host byte order: reversed).
struct InsertControls {
    alignas(16) u8 b[16][16], h[8][16], w[4][16], d[2][16];
    constexpr InsertControls() : b(), h(), w(), d() {
        for (int k = 0; k < 16; k++)
            for (int i = 0; i < 16; i++) b[k][15 - i] = (u8)(i == k ? 3 : 0x10 + i);
        for (int k = 0; k < 8; k++)
            for (int i = 0; i < 16; i++) h[k][15 - i] = (u8)((i & ~1) == k * 2 ? 2 + (i & 1) : 0x10 + i);
        for (int k = 0; k < 4; k++)
            for (int i = 0; i < 16; i++) w[k][15 - i] = (u8)((i & ~3) == k * 4 ? (i & 3) : 0x10 + i);
        for (int k = 0; k < 2; k++)
            for (int i = 0; i < 16; i++) d[k][15 - i] = (u8)((i & ~7) == k * 8 ? (i & 7) : 0x10 + i);
    }
};
inline constexpr InsertControls k_insert{};

// Quadword shifts in SIMD. Host byte j holds SPU byte 15 - j, so shifting the SPU quadword left
// moves bytes to higher host indices: whole bytes via PSHUFB (indices below 0 or past 15 give 0),
// 0-7 bits via 64-bit shifts with the carry from the other half.
static inline __m128i iota8() { return _mm_setr_epi8(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15); }
static inline __m128i qby_shl(__m128i x, u32 n) {  // n 0-31
    return _mm_shuffle_epi8(x, _mm_sub_epi8(iota8(), _mm_set1_epi8((char)n)));
}
static inline __m128i qby_rotl(__m128i x, u32 n) {  // n 0-15
    return _mm_shuffle_epi8(x, _mm_and_si128(_mm_sub_epi8(iota8(), _mm_set1_epi8((char)n)), _mm_set1_epi8(15)));
}
static inline __m128i qby_shr(__m128i x, u32 n) {  // n 0-31 (+0x70 sets bit 7 past the end)
    return _mm_shuffle_epi8(x, _mm_add_epi8(iota8(), _mm_set1_epi8((char)(n + 0x70))));
}
static inline __m128i qbi_shl(__m128i x, u32 s) {  // s 0-7
    return _mm_or_si128(_mm_sll_epi64(x, _mm_cvtsi32_si128((int)s)),
                        _mm_srl_epi64(_mm_slli_si128(x, 8), _mm_cvtsi32_si128((int)(64 - s))));
}
static inline __m128i qbi_rotl(__m128i x, u32 s) {
    return _mm_or_si128(_mm_sll_epi64(x, _mm_cvtsi32_si128((int)s)),
                        _mm_srl_epi64(_mm_shuffle_epi32(x, 0x4E), _mm_cvtsi32_si128((int)(64 - s))));
}
static inline __m128i qbi_shr(__m128i x, u32 s) {
    return _mm_or_si128(_mm_srl_epi64(x, _mm_cvtsi32_si128((int)s)),
                        _mm_sll_epi64(_mm_srli_si128(x, 8), _mm_cvtsi32_si128((int)(64 - s))));
}

static inline s32 sat_s32(f64 x) {
    if (x != x) return 0;
    if (x >= 2147483647.0) return INT32_MAX;
    if (x <= -2147483648.0) return INT32_MIN;
    return (s32)x;
}
static inline u32 sat_u32(f64 x) {
    if (x != x || x <= 0) return 0;
    if (x >= 4294967295.0) return 0xFFFFFFFFu;
    return (u32)x;
}

// ---- SPU single precision: the extended range ------------------------------------------------
// The SPU has no infinities or NaNs: exponent 255 is an ordinary binade (up to "Smax", 0x7FFFFFFF =
// 2^129 - 2^105), results past it saturate to +-Smax, and denormal inputs and results are zero.
// GT6 relies on it (it seeds min/max searches and marks unused matrices with 0x7FFFFFFF). The host's
// IEEE floats agree on everything else as long as neither an operand nor a result leaves their range,
// which can only happen with an operand of 2^63 or more (smaller products stay below 2^126; for a plain
// sum, 2^127): such lanes are then looked at, and redone in double precision where needed.
static inline f64 xf_to_d(u32 b) {  // exact: every SPU exponent fits a double's
    if (!(b & 0x7F800000)) return 0.0;
    u64 d = (u64)(b >> 31) << 63 | (u64)(((b >> 23) & 0xFF) + 896) << 52 | (u64)(b & 0x7FFFFF) << 29;
    f64 r;
    memcpy(&r, &d, 8);
    return r;
}
static inline u32 xf_from_d(f64 v) {  // truncating, as the SPU rounds
    u64 d;
    memcpy(&d, &v, 8);
    u32 s = (u32)(d >> 32) & 0x80000000u;
    int e = (int)((d >> 52) & 0x7FF) - 1023;
    if (e < -126) return 0;                   // below the smallest normal: zero
    if (e > 128) return s | 0x7FFFFFFFu;      // 2^129 and up: Smax
    return s | (u32)(e + 127) << 23 | (u32)(d >> 29) & 0x7FFFFFu;
}
enum { XF_A, XF_S, XF_M, XF_MA, XF_MS, XF_NMS };
// Four lanes at once (AVX2): GT6 runs some loops on extended-range words for every vertex.
static inline __m256d xf_to_d4(__m128i x) {
    __m256i v = _mm256_cvtepu32_epi64(x);
    __m256i d = _mm256_add_epi64(_mm256_slli_epi64(_mm256_and_si256(v, _mm256_set1_epi64x(0x7FFFFFFF)), 29), _mm256_set1_epi64x(896ll << 52));
    d = _mm256_or_si256(d, _mm256_slli_epi64(_mm256_srli_epi64(v, 31), 63));
    __m256i zero = _mm256_cmpeq_epi64(_mm256_and_si256(v, _mm256_set1_epi64x(0x7F800000)), _mm256_setzero_si256());
    return _mm256_castsi256_pd(_mm256_andnot_si256(zero, d));
}
static inline __m128i xf_from_d4(__m256d r) {
    __m256i d = _mm256_castpd_si256(r);
    __m256i m = _mm256_sub_epi64(_mm256_srli_epi64(_mm256_and_si256(d, _mm256_set1_epi64x(0x7FFFFFFFFFFFFFFFll)), 29), _mm256_set1_epi64x(896ll << 23));
    m = _mm256_andnot_si256(_mm256_cmpgt_epi64(_mm256_set1_epi64x(1 << 23), m), m);                   // below Smin: +0
    __m256i big = _mm256_cmpgt_epi64(m, _mm256_set1_epi64x(0x7FFFFFFF));                               // past Smax
    m = _mm256_or_si256(_mm256_andnot_si256(big, m), _mm256_and_si256(big, _mm256_set1_epi64x(0x7FFFFFFF)));
    __m256i nz = _mm256_cmpgt_epi64(m, _mm256_setzero_si256());
    m = _mm256_or_si256(m, _mm256_and_si256(nz, _mm256_and_si256(_mm256_srli_epi64(d, 32), _mm256_set1_epi64x(0x80000000))));
    return _mm256_castsi256_si128(_mm256_permutevar8x32_epi32(m, _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6)));
}
// The same through the CPU's own conversions, which do most of it (the thread runs truncating, with denormals as zero
// in and out, like the SPU): an operand in the top binade is converted one binade down and doubled; a result of
// 2^128 or more is converted halved and gets its exponent back, and from 2^129 it is Smax. A zero result may come
// out as -0 here: the caller's xf_pos0 sees to that. (GT6_XF_SELFTEST compares the two on random operands.)
static inline __m256d xf_to_d4_fast(__m128i x) {
    const __m128i e = _mm_set1_epi32(0x7F800000);
    const __m128i top = _mm_cmpeq_epi32(_mm_and_si128(x, e), e);
    const __m256d d = _mm256_cvtps_pd(_mm_castsi128_ps(_mm_sub_epi32(x, _mm_and_si128(top, _mm_set1_epi32(0x00800000)))));
    return _mm256_mul_pd(d, _mm256_blendv_pd(_mm256_set1_pd(1.0), _mm256_set1_pd(2.0), _mm256_castsi256_pd(_mm256_cvtepi32_epi64(top))));
}
static inline __m128i xf_narrow_mask(__m256d m) {  // 4 x 64-bit masks -> 4 x 32-bit
    return _mm_castps_si128(_mm_shuffle_ps(_mm256_castps256_ps128(_mm256_castpd_ps(m)), _mm256_extractf128_ps(_mm256_castpd_ps(m), 1), _MM_SHUFFLE(2, 0, 2, 0)));
}
static inline __m128i xf_from_d4_fast(__m256d r) {
    const __m256d ar = _mm256_andnot_pd(_mm256_set1_pd(-0.0), r);
    const __m256d big = _mm256_cmp_pd(ar, _mm256_set1_pd(0x1p128), _CMP_GE_OQ), huge = _mm256_cmp_pd(ar, _mm256_set1_pd(0x1p129), _CMP_GE_OQ);
    __m128i f = _mm_castps_si128(_mm256_cvtpd_ps(_mm256_mul_pd(r, _mm256_blendv_pd(_mm256_set1_pd(1.0), _mm256_set1_pd(0.5), big))));
    f = _mm_add_epi32(f, _mm_and_si128(xf_narrow_mask(big), _mm_set1_epi32(0x00800000)));
    return _mm_blendv_epi8(f, _mm_or_si128(f, _mm_set1_epi32(0x7FFFFFFF)), xf_narrow_mask(huge));
}
static inline __m128i xf_op4_ref(int op, __m128i a, __m128i b, __m128i c);
static inline __m128i xf_op4(int op, __m128i a, __m128i b, __m128i c) {
    const __m256d x = xf_to_d4_fast(a), y = xf_to_d4_fast(b), z = xf_to_d4_fast(c);
    __m256d r;
    switch (op) {
    case XF_A: r = _mm256_add_pd(x, y); break;
    case XF_S: r = _mm256_sub_pd(x, y); break;
    case XF_M: r = _mm256_mul_pd(x, y); break;
    case XF_MA: r = _mm256_fmadd_pd(x, y, z); break;
    case XF_MS: r = _mm256_fmsub_pd(x, y, z); break;
    default: r = _mm256_fnmadd_pd(x, y, z); break;
    }
    return xf_from_d4_fast(r);
}
static inline __m128i xf_op4_ref(int op, __m128i a, __m128i b, __m128i c) {
    __m256d x = xf_to_d4(a), y = xf_to_d4(b), z = xf_to_d4(c), r;
    switch (op) {
    case XF_A: r = _mm256_add_pd(x, y); break;
    case XF_S: r = _mm256_sub_pd(x, y); break;
    case XF_M: r = _mm256_mul_pd(x, y); break;
    case XF_MA: r = _mm256_fmadd_pd(x, y, z); break;
    case XF_MS: r = _mm256_fmsub_pd(x, y, z); break;
    default: r = _mm256_fnmadd_pd(x, y, z); break;
    }
    return xf_from_d4(r);
}
static inline __m128i xf_any_mask(__m128i x) {  // lanes in the extended range (exponent 255)
    __m128i e = _mm_set1_epi32(0x7F800000);
    return _mm_cmpeq_epi32(_mm_and_si128(x, e), e);
}
// (for xf_finish_ref: lanes with an operand in the extended range or a result at FLT_MAX or past it)
static inline __m128i xf_redo_lanes(__m128i r, __m128i a, __m128i b, __m128i c) {
    const __m128i big = _mm_cmpgt_epi32(_mm_and_si128(r, _mm_set1_epi32(0x7FFFFFFF)), _mm_set1_epi32(0x7F7FFFFE));
    return _mm_or_si128(_mm_or_si128(xf_any_mask(a), xf_any_mask(b)), _mm_or_si128(xf_any_mask(c), big));
}
static inline __m128i xf_pos0(__m128i r);
// The native result says by itself which lanes need redoing, so the operands are not looked at on the way:
// - an operand in the extended range is an infinity or a NaN to the CPU, and every add, subtract, multiply and
//   multiply-add with one gives an infinity or a NaN (exponent 255) again;
// - operands inside the range whose true result is 2^128 or more give FLT_MAX natively (the thread truncates).
// So the lanes are those whose magnitude is FLT_MAX or above as an integer. (A result that is exactly FLT_MAX and
// right is redone too, and comes out the same.) The key is the result doubled, which drops the sign.
static inline __m128i xf_out_lanes(__m128i r) {
    const __m128i rr = _mm_add_epi32(r, r), k = _mm_set1_epi32((int)0xFEFFFFFEu);
    return _mm_cmpeq_epi32(_mm_max_epu32(rr, k), rr);
}
static inline bool xf_out(__m128i r) {
#if SPU_AVX512
    return _mm_cmpgt_epu32_mask(_mm_add_epi32(r, r), _mm_set1_epi32((int)0xFEFFFFFDu)) != 0;
#else
    const __m128i m = xf_out_lanes(r);
    return !_mm_testz_si128(m, m);
#endif
}
template <int OPN>
__attribute__((noinline, cold)) static __m128i xf_redo(__m128i r, __m128i a, __m128i b, __m128i c) {
    const __m128i sp = xf_out_lanes(r);
    static thread_local u32 n;  // (diagnostics only: counted per thread, folded into the shared total every 4096)
    if (!(++n & 0xFFF)) {
        g_xf_slow.fetch_add(0x1000, std::memory_order_relaxed);
        if (!(n & 0xFFFF)) xf_sample();
    }
    return _mm_blendv_epi8(r, xf_pos0(xf_op4(OPN, a, b, c)), sp);
}
// What follows every single-precision add, subtract, multiply and multiply-add: a zero result is +0 on the SPU
// (x - x, -0 + -0, -1 * 0, underflow), and lanes outside the IEEE range are redone in double. Adding +0 does the
// first in one step: the thread truncates, where -0 + +0 is +0, and every other value comes back as it was (results
// are never denormal, the thread flushes them; a NaN may change, but its lane is redone).
// NOXF: tools\spu_gen.py has shown that the block's floats stay inside the range, so only the zero rule is left.
template <int OPN, bool NOXF>
static inline __attribute__((always_inline)) __m128i xf_finish(__m128 native, __m128i a, __m128i b, __m128i c) {
    __m128i r = _mm_castps_si128(_mm_add_ps(native, _mm_setzero_ps()));
    if constexpr (!NOXF) {
        if (__builtin_expect(xf_out(r), 0)) r = xf_redo<OPN>(r, a, b, c);
    }
    return r;
}
// Any lane of the key (operand * 2: sign dropped, exponent on top) at the exponent limit or past it?
static inline bool xf_check(__m128i key, u32 limit) {
#if SPU_AVX512
    return _mm_cmpge_epu32_mask(key, _mm_set1_epi32((int)(limit << 24))) != 0;
#else
    __m128i s = _mm_set1_epi32((int)0x80000000);
    __m128i sp = _mm_cmpgt_epi32(_mm_xor_si128(key, s), _mm_xor_si128(_mm_set1_epi32((int)((limit << 24) - 1)), s));
    return !_mm_testz_si128(sp, sp);
#endif
}
static inline bool xf_any(__m128i v) {
    __m128i m = xf_any_mask(v);
    return !_mm_testz_si128(m, m);
}
// ordering keys, four lanes: comparisons are on sign and magnitude (there is no NaN to order),
// denormals are zero and negatives count down from it
static inline __m128i xf_mag4(__m128i x) {
    __m128i m = _mm_and_si128(x, _mm_set1_epi32(0x7FFFFFFF));
    __m128i den = _mm_cmpeq_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), _mm_setzero_si128());
    return _mm_andnot_si128(den, m);
}
static inline __m128i xf_key4(__m128i x) {
    __m128i s = _mm_srai_epi32(x, 31);
    return _mm_sub_epi32(_mm_xor_si128(xf_mag4(x), s), s);
}
// A zero result is always +0 on the SPU (x - x, -0 + -0, -1 * 0, underflow).
static inline __m128i xf_pos0(__m128i r) {
#if SPU_AVX512
    return _mm_maskz_mov_epi32(_mm_test_epi32_mask(r, _mm_set1_epi32(0x7FFFFFFF)), r);
#else
    __m128i z = _mm_cmpeq_epi32(_mm_add_epi32(r, r), _mm_setzero_si128());
    return _mm_andnot_si128(_mm_and_si128(z, _mm_set1_epi32((int)0x80000000)), r);
#endif
}
// xf_finish as it was first written, from the operands: a key (the operands' largest magnitude * 2) at 2^63 or
// more (2^127 for add and subtract) sends the lanes with an operand in the extended range, or a result at FLT_MAX,
// through double. Kept as the reference: GT6_XF_SELFTEST compares the two on random operands.
template <int OPN>
static inline __m128i xf_finish_ref(__m128 native, __m128i a, __m128i b, __m128i c) {
    __m128i o = _mm_castps_si128(native);
    __m128i key = _mm_max_epu32(_mm_add_epi32(a, a), _mm_add_epi32(b, b));
    if (OPN != XF_A && OPN != XF_S && OPN != XF_M) key = _mm_max_epu32(key, _mm_add_epi32(c, c));
    if (xf_check(key, OPN == XF_A || OPN == XF_S ? 0xFE : 0xBE)) {
        const __m128i l = xf_redo_lanes(o, a, b, OPN == XF_A || OPN == XF_S || OPN == XF_M ? _mm_setzero_si128() : c);
        if (!_mm_testz_si128(l, l)) o = _mm_blendv_epi8(o, xf_op4(OPN, a, b, c), l);
    }
    return xf_pos0(o);
}

// ---- estimates: FREST / FRSQEST give a base and a step, FI interpolates -------------------------
// An estimate word is sign | exponent | 13-bit base fraction | 10-bit step. The fraction comes from a
// table on the top fraction bits (FRSQEST also on the exponent's low bit). The exponent is FREST: 253 - e,
// 255 for a zero operand, 0 from 2^126 up; FRSQEST: 190 - ceil(e / 2), 255 for zero. FI takes the base
// minus step * (the operand's low 19 bits) / 2^19, truncated. The tables are the PS3's (they satisfy
// every accuracy bound and edge case in the SPU ISA, checked exhaustively).
alignas(64) inline constexpr u32 k_frest_frac[32] = {
    0x7FFBE0, 0x7F87A6, 0x70EF72, 0x708B40, 0x638B12, 0x633AEA, 0x5792C4, 0x574AA0,
    0x4CCA7E, 0x4C9262, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E4, 0x31F1D2,
    0x2AA9BE, 0x2A85AC, 0x23D59A, 0x23BD8E, 0x1D8576, 0x1D8576, 0x17AD5A, 0x17AD5A,
    0x124543, 0x124543, 0x0D392D, 0x0D392D, 0x08851A, 0x08851A, 0x041D07, 0x041D07};
alignas(64) inline constexpr u32 k_frsqest_frac[64] = {
    0x350160, 0x34E954, 0x2F993D, 0x2F993D, 0x2AA523, 0x2AA523, 0x26190D, 0x26190D,
    0x21E4F9, 0x21E4F9, 0x1E00E9, 0x1E00E9, 0x1A5CD9, 0x1A5CD9, 0x16F8CB, 0x16F8CB,
    0x13CCC0, 0x13CCC0, 0x10CCB3, 0x10CCB3, 0x0E00AA, 0x0E00AA, 0x0B58A1, 0x0B58A1,
    0x08D498, 0x08D498, 0x067491, 0x067491, 0x043089, 0x043089, 0x020C83, 0x020C83,
    0x7FFDF4, 0x7FD1DE, 0x7859C8, 0x783DBA, 0x71559C, 0x71559C, 0x6AE57C, 0x6AE57C,
    0x64F561, 0x64F561, 0x5F7149, 0x5F7149, 0x5A4D33, 0x5A4D33, 0x55811F, 0x55811F,
    0x51050F, 0x51050F, 0x4CC8FE, 0x4CC8FE, 0x48D0F0, 0x48D0F0, 0x4510E4, 0x4510E4,
    0x4180D7, 0x4180D7, 0x3E24CC, 0x3E24CC, 0x3AF4C3, 0x3AF4C3, 0x37E8BA, 0x37E8BA};
static inline __m128i est_exp(__m128i x) { return _mm_srli_epi32(_mm_and_si128(x, _mm_set1_epi32(0x7F800000)), 23); }
static inline __m128i frest4(__m128i x) {
    __m128i e = est_exp(x);
    __m128i ne = _mm_max_epi32(_mm_sub_epi32(_mm_set1_epi32(253), e), _mm_setzero_si128());
    ne = _mm_blendv_epi8(ne, _mm_set1_epi32(255), _mm_cmpeq_epi32(e, _mm_setzero_si128()));
    __m128i idx = _mm_and_si128(_mm_srli_epi32(x, 18), _mm_set1_epi32(31));
#if SPU_AVX512  // a table lookup in registers (the two table halves stay in registers across a loop)
    __m128i fr = _mm512_castsi512_si128(_mm512_permutex2var_epi32(_mm512_load_si512(k_frest_frac), _mm512_zextsi128_si512(idx),
                                                                  _mm512_load_si512(k_frest_frac + 16)));
#else
    __m128i fr = _mm_i32gather_epi32((const int*)k_frest_frac, idx, 4);
#endif
    return _mm_or_si128(_mm_or_si128(_mm_and_si128(x, _mm_set1_epi32((int)0x80000000)), _mm_slli_epi32(ne, 23)), fr);
}
static inline __m128i frsqest4(__m128i x) {
    __m128i e = est_exp(x);
    __m128i ne = _mm_sub_epi32(_mm_set1_epi32(190), _mm_srli_epi32(_mm_add_epi32(e, _mm_set1_epi32(1)), 1));
    ne = _mm_blendv_epi8(ne, _mm_set1_epi32(255), _mm_cmpeq_epi32(e, _mm_setzero_si128()));
    __m128i fr = _mm_i32gather_epi32((const int*)k_frsqest_frac, _mm_and_si128(_mm_srli_epi32(x, 18), _mm_set1_epi32(63)), 4);
    return _mm_or_si128(_mm_slli_epi32(ne, 23), fr);
}
// One lane of FI, in full: an operand that is not an estimate can drop below the base's binade.
static inline u32 fi1(u32 a, u32 b) {
    u64 v = (1ull << 32) + ((u64)((b >> 10) & 0x1FFF) << 19) - (u64)(b & 0x3FF) * (a & 0x7FFFF);
    int x = (int)((b >> 23) & 0xFF);
    u32 f;
    if (v >> 32) f = (u32)(v >> 9) & 0x7FFFFF;
    else { f = (u32)(v >> 8) & 0x7FFFFF; x--; }
    return x <= 0 ? 0 : (b & 0x80000000u) | (u32)x << 23 | f;  // below the smallest normal: +0
}
__attribute__((noinline, cold)) static __m128i fi_under(__m128i r, __m128i a, __m128i b, __m128i under) {
    alignas(16) u32 ro[4], ao[4], bo[4], mo[4];
    _mm_store_si128((__m128i*)ro, r);
    _mm_store_si128((__m128i*)ao, a);
    _mm_store_si128((__m128i*)bo, b);
    _mm_store_si128((__m128i*)mo, under);
    for (int i = 0; i < 4; i++)
        if (mo[i]) ro[i] = fi1(ao[i], bo[i]);
    return _mm_load_si128((const __m128i*)ro);
}
static inline __m128i fi4(__m128i a, __m128i b) {
    __m128i p = _mm_mullo_epi32(_mm_and_si128(b, _mm_set1_epi32(0x3FF)), _mm_and_si128(a, _mm_set1_epi32(0x7FFFF)));
    __m128i f = _mm_sub_epi32(_mm_and_si128(b, _mm_set1_epi32(0x7FFC00)), _mm_srli_epi32(_mm_add_epi32(p, _mm_set1_epi32(511)), 9));
    __m128i r = _mm_or_si128(_mm_and_si128(b, _mm_set1_epi32((int)0xFF800000)), f);
    r = _mm_andnot_si128(_mm_cmpeq_epi32(est_exp(b), _mm_setzero_si128()), r);
    __m128i under = _mm_cmpgt_epi32(_mm_setzero_si128(), f);
    if (__builtin_expect(!_mm_testz_si128(under, under), 0)) return fi_under(r, a, b, under);
    return r;
}

// The conversions per lane in double, for scales or operands outside the IEEE range.
#define XF_COLD __attribute__((noinline, cold)) static
XF_COLD __m128i cflts_lanes(__m128i x, int e) {
    f64 sc = pow2(e);
    return lanes32(x, x, x, [sc](u32 a, u32, u32) { return (u32)sat_s32(xf_to_d(a) * sc); });
}
XF_COLD __m128i cfltu_lanes(__m128i x, int e) {
    f64 sc = pow2(e);
    return lanes32(x, x, x, [sc](u32 a, u32, u32) { return sat_u32(xf_to_d(a) * sc); });
}
XF_COLD __m128i csflt_lanes(__m128i x, int e) {
    f64 sc = pow2(e);
    return lanes32(x, x, x, [sc](u32 a, u32, u32) { return xf_from_d((f64)(s32)a * sc); });
}
XF_COLD __m128i cuflt_lanes(__m128i x, int e) {
    f64 sc = pow2(e);
    return lanes32(x, x, x, [sc](u32 a, u32, u32) { return xf_from_d((f64)a * sc); });
}
#undef XF_COLD

// SPU double precision rounds to nearest (the FPSCR's reset mode; GT6 never writes the FPSCR), while the
// thread runs single precision truncating: the double instructions switch for their duration.
struct DpRound {
    u32 csr;
    DpRound() : csr(_mm_getcsr()) { _mm_setcsr(csr & ~0x6000u); }
    ~DpRound() { _mm_setcsr(csr); }
};
enum { DP_A, DP_S, DP_M, DP_MA, DP_MS, DP_NMS, DP_NMA, DP_RDS };
static __attribute__((noinline)) void dp_exec(int op, v128& d, const v128& a, const v128& b) {
#pragma STDC FENV_ACCESS ON
    DpRound rn;
    f64 x[2], y[2], z[2];
    memcpy(x, a.d, 16);
    memcpy(y, b.d, 16);
    memcpy(z, d.d, 16);
    v128 r;
    if (op == DP_RDS) {
        r.q = 0;
        for (int i = 0; i < 2; i++) GF(r, 2 * i) = (f32)x[1 - i];
        d = r;
        return;
    }
    for (int i = 0; i < 2; i++) {
        f64 v;
        switch (op) {
        case DP_A: v = x[i] + y[i]; break;
        case DP_S: v = x[i] - y[i]; break;
        case DP_M: v = x[i] * y[i]; break;
        case DP_MA: v = fma(x[i], y[i], z[i]); break;
        case DP_MS: v = fma(x[i], y[i], -z[i]); break;
        case DP_NMS: v = -fma(x[i], y[i], -z[i]); break;
        default: v = -fma(x[i], y[i], z[i]); break;
        }
        memcpy(&r.d[i], &v, 8);
    }
    d = r;
}
// The double instructions on register values (the registers' addresses stay untaken).
static inline __m128i dp_call(int op, __m128i d, __m128i a, __m128i b) {
    v128 vd, va, vb;
    vd.i = d;
    va.i = a;
    vb.i = b;
    dp_exec(op, vd, va, vb);
    return vd.i;
}

[[noreturn]] inline void spu_fault(Thread& t, u32 w, const char* what) {
    fatal("SPU %s (thread %08x '%s'): %s at pc %05x (word %08x)", t.group ? t.group->name.c_str() : "?", t.id,
          t.name.c_str(), what, t.pc, w);
}

// Returns false when the thread has to leave run() (stop, exit, termination).
// NOXF: the block's float operands and results are proven to stay inside the IEEE range (no exponent
// 255: tools\spu_gen.py lists such blocks), so the extended-range check is left out; everything
// else, the +0 rule included, is unchanged.
template <int OP, bool NOXF = false>
static inline __attribute__((always_inline)) bool exec(Thread& t, u8* ls, v128* g, u32 w, u32 pc, u32& npc) {
    constexpr Op op = (Op)OP;
    (void)pc;
    (void)npc;
    (void)ls;
    switch (op) {
#define D g[RT].i
#define A g[RA].i
#define B g[RB].i
#define C g[RC].i
#define T4 g[RT4].i
        // ---- loads / stores
        case O_LQD: D = ls_load(ls, pref(A) + (I10 << 4)); break;
        case O_LQX: D = ls_load(ls, pref(A) + pref(B)); break;
        case O_LQA: D = ls_load(ls, (u32)(I16 << 2)); break;
        case O_LQR: D = ls_load(ls, pc + (u32)(I16 << 2)); break;
        case O_STQD: ls_store(t, ls, pref(A) + (I10 << 4), D); break;
        case O_STQX: ls_store(t, ls, pref(A) + pref(B), D); break;
        case O_STQA: ls_store(t, ls, (u32)(I16 << 2), D); break;
        case O_STQR: ls_store(t, ls, pc + (u32)(I16 << 2), D); break;
        case O_CBD: D = _mm_load_si128((const __m128i*)k_insert.b[(pref(A) + (u32)I7) & 15]); break;
        case O_CHD: D = _mm_load_si128((const __m128i*)k_insert.h[((pref(A) + (u32)I7) & 14) >> 1]); break;
        case O_CWD: D = _mm_load_si128((const __m128i*)k_insert.w[((pref(A) + (u32)I7) & 12) >> 2]); break;
        case O_CDD: D = _mm_load_si128((const __m128i*)k_insert.d[((pref(A) + (u32)I7) & 8) >> 3]); break;
        case O_CBX: D = _mm_load_si128((const __m128i*)k_insert.b[(pref(A) + pref(B)) & 15]); break;
        case O_CHX: D = _mm_load_si128((const __m128i*)k_insert.h[((pref(A) + pref(B)) & 14) >> 1]); break;
        case O_CWX: D = _mm_load_si128((const __m128i*)k_insert.w[((pref(A) + pref(B)) & 12) >> 2]); break;
        case O_CDX: D = _mm_load_si128((const __m128i*)k_insert.d[((pref(A) + pref(B)) & 8) >> 3]); break;
        // ---- constants
        case O_IL: D = _mm_set1_epi32(I16); break;
        case O_ILH: D = _mm_set1_epi16((short)U16); break;
        case O_ILHU: D = _mm_set1_epi32((int)(U16 << 16)); break;
        case O_ILA: D = _mm_set1_epi32((int)U18); break;
        case O_IOHL: D = _mm_or_si128(D, _mm_set1_epi32((int)U16)); break;
        case O_FSMBI: D = mask_bytes(U16); break;
        // ---- integer
        case O_AH: D = _mm_add_epi16(A, B); break;
        case O_AHI: D = _mm_add_epi16(A, _mm_set1_epi16((short)I10)); break;
        case O_A: D = _mm_add_epi32(A, B); break;
        case O_AI: D = _mm_add_epi32(A, _mm_set1_epi32(I10)); break;
        case O_SFH: D = _mm_sub_epi16(B, A); break;
        case O_SFHI: D = _mm_sub_epi16(_mm_set1_epi16((short)I10), A); break;
        case O_SF: D = _mm_sub_epi32(B, A); break;
        case O_SFI: D = _mm_sub_epi32(_mm_set1_epi32(I10), A); break;
        case O_ADDX: D = _mm_add_epi32(_mm_add_epi32(A, B), _mm_and_si128(D, _mm_set1_epi32(1))); break;
        case O_CG: {  // the carry out: the sum wrapped below an operand
            __m128i s = _mm_add_epi32(A, B);
            D = _mm_srli_epi32(gtu32(A, s), 31);
            break;
        }
        case O_CGX: D = lanes32(A, B, D, [](u32 a, u32 b, u32 d) { return (u32)(((u64)a + b + (d & 1)) >> 32); }); break;
        case O_SFX: D = _mm_sub_epi32(_mm_sub_epi32(B, A), _mm_andnot_si128(D, _mm_set1_epi32(1))); break;
        case O_BG: D = _mm_srli_epi32(not128(gtu32(A, B)), 31); break;
        case O_BGX: D = lanes32(A, B, D, [](u32 a, u32 b, u32 d) {
                u64 x = (u64)b - a - ((d & 1) ? 0 : 1);
                return (x >> 63) ? 0u : 1u;
            }); break;
        // (madd of the low halves: the high halves are masked to 0, so their product adds nothing)
#define LO16(x) _mm_and_si128((x), _mm_set1_epi32(0xFFFF))
        case O_MPY: D = _mm_madd_epi16(LO16(A), LO16(B)); break;
        case O_MPYU: D = _mm_mullo_epi32(LO16(A), LO16(B)); break;
        case O_MPYI: D = _mm_madd_epi16(LO16(A), _mm_set1_epi32(I10 & 0xFFFF)); break;
        case O_MPYUI: D = _mm_mullo_epi32(LO16(A), _mm_set1_epi32(I10 & 0xFFFF)); break;
        case O_MPYA: T4 = _mm_add_epi32(_mm_madd_epi16(LO16(g[RA].i), LO16(g[RB].i)), g[RC].i); break;
        case O_MPYH: D = _mm_slli_epi32(_mm_mullo_epi16(_mm_srli_epi32(A, 16), B), 16); break;
        case O_MPYS: D = _mm_srai_epi32(_mm_madd_epi16(LO16(A), LO16(B)), 16); break;
        case O_MPYHH: D = _mm_madd_epi16(_mm_srli_epi32(A, 16), _mm_srli_epi32(B, 16)); break;
        case O_MPYHHA: D = _mm_add_epi32(D, _mm_madd_epi16(_mm_srli_epi32(A, 16), _mm_srli_epi32(B, 16))); break;
        case O_MPYHHU: D = _mm_mullo_epi32(_mm_srli_epi32(A, 16), _mm_srli_epi32(B, 16)); break;
        case O_MPYHHAU: D = _mm_add_epi32(D, _mm_mullo_epi32(_mm_srli_epi32(A, 16), _mm_srli_epi32(B, 16))); break;
        case O_CLZ:
#if SPU_AVX512 && defined(__AVX512CD__)
            D = _mm_lzcnt_epi32(A);
#else
            D = lanes32(A, A, A, [](u32 a, u32, u32) { return a ? (u32)__builtin_clz(a) : 32u; });
#endif
            break;
        case O_CNTB:
#if SPU_AVX512 && defined(__AVX512BITALG__)
            D = _mm_popcnt_epi8(A);
#else
            {
                __m128i lut = _mm_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4), nib = _mm_set1_epi8(15);
                D = _mm_add_epi8(_mm_shuffle_epi8(lut, _mm_and_si128(A, nib)), _mm_shuffle_epi8(lut, _mm_and_si128(_mm_srli_epi16(A, 4), nib)));
            }
#endif
            break;
        case O_FSMB: D = mask_bytes(pref(A) & 0xFFFF); break;
        case O_FSMH: D = mask_halves(pref(A) & 0xFF); break;
        case O_FSM: D = mask_words(pref(A) & 0xF); break;
        // gather bits: SPU element 0 goes to the top, so bit k takes host element k
        case O_GBB: D = pref_only((u32)_mm_movemask_epi8(_mm_slli_epi16(A, 7))); break;
        case O_GBH: D = pref_only((u32)_mm_movemask_epi8(_mm_packs_epi16(_mm_slli_epi16(A, 15), _mm_setzero_si128()))); break;
        case O_GB: D = pref_only((u32)_mm_movemask_ps(_mm_castsi128_ps(_mm_slli_epi32(A, 31)))); break;
        case O_AVGB: D = _mm_avg_epu8(A, B); break;
        case O_ABSDB: D = _mm_or_si128(_mm_subs_epu8(A, B), _mm_subs_epu8(B, A)); break;
        case O_SUMB: {
            // per word: the sum of rb's bytes in the upper halfword, of ra's in the lower one
            __m128i one8 = _mm_set1_epi8(1), one16 = _mm_set1_epi16(1);
            __m128i sa = _mm_madd_epi16(_mm_maddubs_epi16(A, one8), one16);
            __m128i sb = _mm_madd_epi16(_mm_maddubs_epi16(B, one8), one16);
            D = _mm_or_si128(_mm_slli_epi32(sb, 16), sa);
            break;
        }
        case O_XSBH: D = _mm_srai_epi16(_mm_slli_epi16(A, 8), 8); break;
        case O_XSHW: D = _mm_srai_epi32(_mm_slli_epi32(A, 16), 16); break;
        case O_XSWD: D = _mm_cvtepi32_epi64(_mm_shuffle_epi32(A, _MM_SHUFFLE(2, 0, 2, 0))); break;
        // ---- logical
        case O_AND: D = _mm_and_si128(A, B); break;
        case O_ANDC: D = _mm_andnot_si128(B, A); break;
        case O_OR: D = _mm_or_si128(A, B); break;
        case O_ORC: D = _mm_or_si128(A, not128(B)); break;
        case O_XOR: D = _mm_xor_si128(A, B); break;
        case O_NAND: D = not128(_mm_and_si128(A, B)); break;
        case O_NOR: D = not128(_mm_or_si128(A, B)); break;
        case O_EQV: D = not128(_mm_xor_si128(A, B)); break;
        case O_ANDI: D = _mm_and_si128(A, _mm_set1_epi32(I10)); break;
        case O_ANDHI: D = _mm_and_si128(A, _mm_set1_epi16((short)I10)); break;
        case O_ANDBI: D = _mm_and_si128(A, _mm_set1_epi8((char)(I10 & 0xFF))); break;
        case O_ORI: D = _mm_or_si128(A, _mm_set1_epi32(I10)); break;
        case O_ORHI: D = _mm_or_si128(A, _mm_set1_epi16((short)I10)); break;
        case O_ORBI: D = _mm_or_si128(A, _mm_set1_epi8((char)(I10 & 0xFF))); break;
        case O_XORI: D = _mm_xor_si128(A, _mm_set1_epi32(I10)); break;
        case O_XORHI: D = _mm_xor_si128(A, _mm_set1_epi16((short)I10)); break;
        case O_XORBI: D = _mm_xor_si128(A, _mm_set1_epi8((char)(I10 & 0xFF))); break;
        case O_ORX: {  // the or of all four words, in the preferred slot
            __m128i o = _mm_or_si128(A, _mm_shuffle_epi32(A, 0x4E));
            o = _mm_or_si128(o, _mm_shuffle_epi32(o, 0xB1));
            D = _mm_and_si128(o, _mm_set_epi32(-1, 0, 0, 0));
            break;
        }
        case O_SELB: T4 = _mm_or_si128(_mm_and_si128(g[RB].i, g[RC].i), _mm_andnot_si128(g[RC].i, g[RA].i)); break;
        case O_SHUFB: {
            // Host byte j is SPU byte 15 - j, so selector k picks host byte (k & 15) ^ 15 of ra (k < 16) or
            // rb; selectors with bit 7 set give constants: 10x -> 0x00, 110 -> 0xFF, 111 -> 0x80.
            // Adding 0x70 to the 5-bit index sets bit 7 (PSHUFB gives 0) for selectors into the other
            // source, so the two lookups are or-ed; constant selectors are rare and handled apart.
            __m128i c = g[RC].i;
#ifdef __AVX512VBMI__  // one two-source byte permute (index bit 4 picks rb; it reads no index bit above that)
            __m128i r = _mm_permutex2var_epi8(g[RA].i, _mm_xor_si128(c, _mm_set1_epi8(0x0F)), g[RB].i);
#else
            __m128i x = _mm_xor_si128(_mm_and_si128(c, _mm_set1_epi8(0x1F)), _mm_set1_epi8(0x0F));
            __m128i ia = _mm_add_epi8(x, _mm_set1_epi8(0x70));
            __m128i ib = _mm_add_epi8(_mm_xor_si128(x, _mm_set1_epi8(0x10)), _mm_set1_epi8(0x70));
            __m128i r = _mm_or_si128(_mm_shuffle_epi8(g[RA].i, ia), _mm_shuffle_epi8(g[RB].i, ib));
#endif
            if (_mm_movemask_epi8(c)) {
                __m128i top = _mm_and_si128(_mm_srli_epi16(c, 5), _mm_set1_epi8(7));
                __m128i k = _mm_shuffle_epi8(_mm_setr_epi8(0, 0, 0, 0, 0, 0, (char)0xFF, (char)0x80, 0, 0, 0, 0, 0, 0, 0, 0), top);
                r = _mm_blendv_epi8(r, k, c);
            }
            T4 = r;
            break;
        }
        // ---- shifts and rotates (element): a count past the element width gives 0 (sign fill for the
        // arithmetic forms), as the host's shifts do
#define CNT(n) _mm_cvtsi32_si128((int)(n))
#define S16 _mm_set1_epi16
#define S32 _mm_set1_epi32
        case O_SHLH:
#if SPU_AVX512
            D = _mm_sllv_epi16(A, _mm_and_si128(B, S16(0x1F)));
#else
            D = lanes16(A, B, [](u16 a, u16 b) { return (u16)((b & 0x1F) > 15 ? 0 : a << (b & 0x1F)); });
#endif
            break;
        case O_SHLHI: D = _mm_sll_epi16(A, CNT(U7 & 0x1F)); break;
        case O_SHL: D = _mm_sllv_epi32(A, _mm_and_si128(B, S32(0x3F))); break;
        case O_SHLI: D = _mm_sll_epi32(A, CNT(U7 & 0x3F)); break;
        case O_ROTH:
#if SPU_AVX512 && defined(__AVX512VBMI2__)
            D = _mm_shldv_epi16(A, A, B);
#else
            D = lanes16(A, B, [](u16 a, u16 b) { return (u16)((a << (b & 15)) | (a >> ((16 - (b & 15)) & 15))); });
#endif
            break;
        case O_ROTHI: D = _mm_or_si128(_mm_sll_epi16(A, CNT(U7 & 15)), _mm_srl_epi16(A, CNT((16 - (U7 & 15)) & 15))); break;
        case O_ROT:
#if SPU_AVX512
            D = _mm_rolv_epi32(A, B);
#else
            {
                __m128i c = _mm_and_si128(B, S32(31));
                D = _mm_or_si128(_mm_sllv_epi32(A, c), _mm_srlv_epi32(A, _mm_and_si128(_mm_sub_epi32(S32(32), c), S32(31))));
            }
#endif
            break;
        case O_ROTI: D = _mm_or_si128(_mm_sll_epi32(A, CNT(U7 & 31)), _mm_srl_epi32(A, CNT(32 - (U7 & 31)))); break;
        case O_ROTHM:
#if SPU_AVX512
            D = _mm_srlv_epi16(A, _mm_and_si128(_mm_sub_epi16(_mm_setzero_si128(), B), S16(0x1F)));
#else
            D = lanes16(A, B, [](u16 a, u16 b) { u32 s = (0u - b) & 0x1F; return (u16)(s > 15 ? 0 : a >> s); });
#endif
            break;
        case O_ROTHMI: D = _mm_srl_epi16(A, CNT((0 - U7) & 0x1F)); break;
        case O_ROTM: D = _mm_srlv_epi32(A, _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), B), S32(0x3F))); break;
        case O_ROTMI: D = _mm_srl_epi32(A, CNT((0 - U7) & 0x3F)); break;
        case O_ROTMAH:
#if SPU_AVX512
            D = _mm_srav_epi16(A, _mm_and_si128(_mm_sub_epi16(_mm_setzero_si128(), B), S16(0x1F)));
#else
            D = lanes16(A, B, [](u16 a, u16 b) { u32 s = (0u - b) & 0x1F; return (u16)((s16)a >> (s > 15 ? 15 : s)); });
#endif
            break;
        case O_ROTMAHI: D = _mm_sra_epi16(A, CNT((0 - U7) & 0x1F)); break;
        case O_ROTMA: D = _mm_srav_epi32(A, _mm_and_si128(_mm_sub_epi32(_mm_setzero_si128(), B), S32(0x3F))); break;
        case O_ROTMAI: D = _mm_sra_epi32(A, CNT((0 - U7) & 0x3F)); break;
        // ---- quadword shifts
        // (in SIMD: qby_* move whole bytes, qbi_* 0-7 bits; checked against the 128-bit integer forms)
        case O_SHLQBI: D = qbi_shl(A, pref(B) & 7); break;
        case O_SHLQBII: D = qbi_shl(A, U7 & 7); break;
        case O_SHLQBY: D = qby_shl(A, pref(B) & 0x1F); break;
        case O_SHLQBYI: D = qby_shl(A, U7 & 0x1F); break;
        case O_SHLQBYBI: D = qby_shl(A, (pref(B) >> 3) & 0x1F); break;
        case O_ROTQBI: D = qbi_rotl(A, pref(B) & 7); break;
        case O_ROTQBII: D = qbi_rotl(A, U7 & 7); break;
        case O_ROTQBY: D = qby_rotl(A, pref(B) & 15); break;
        case O_ROTQBYI: D = qby_rotl(A, U7 & 15); break;
        case O_ROTQBYBI: D = qby_rotl(A, (pref(B) >> 3) & 15); break;
        case O_ROTQMBI: D = qbi_shr(A, (0 - pref(B)) & 7); break;
        case O_ROTQMBII: D = qbi_shr(A, (0 - U7) & 7); break;
        case O_ROTQMBY: D = qby_shr(A, (0 - pref(B)) & 0x1F); break;
        case O_ROTQMBYI: D = qby_shr(A, (0 - U7) & 0x1F); break;
        case O_ROTQMBYBI: D = qby_shr(A, (0 - (pref(B) >> 3)) & 0x1F); break;
        // ---- compares
        case O_CEQ: D = _mm_cmpeq_epi32(A, B); break;
        case O_CEQH: D = _mm_cmpeq_epi16(A, B); break;
        case O_CEQB: D = _mm_cmpeq_epi8(A, B); break;
        case O_CGT: D = _mm_cmpgt_epi32(A, B); break;
        case O_CGTH: D = _mm_cmpgt_epi16(A, B); break;
        case O_CGTB: D = _mm_cmpgt_epi8(A, B); break;
        case O_CLGT: D = gtu32(A, B); break;
        case O_CLGTH: D = gtu16(A, B); break;
        case O_CLGTB: D = gtu8(A, B); break;
        case O_CEQI: D = _mm_cmpeq_epi32(A, S32(I10)); break;
        case O_CEQHI: D = _mm_cmpeq_epi16(A, S16((short)I10)); break;
        case O_CEQBI: D = _mm_cmpeq_epi8(A, _mm_set1_epi8((char)I10)); break;
        case O_CGTI: D = _mm_cmpgt_epi32(A, S32(I10)); break;
        case O_CGTHI: D = _mm_cmpgt_epi16(A, S16((short)I10)); break;
        case O_CGTBI: D = _mm_cmpgt_epi8(A, _mm_set1_epi8((char)I10)); break;
        case O_CLGTI: D = gtu32(A, S32(I10)); break;
        case O_CLGTHI: D = gtu16(A, S16((short)I10)); break;
        case O_CLGTBI: D = gtu8(A, _mm_set1_epi8((char)I10)); break;
        case O_HEQ: if (pref(A) == pref(B)) spu_fault(t, w, "halt (heq)"); break;
        case O_HEQI: if ((s32)pref(A) == I10) spu_fault(t, w, "halt (heqi)"); break;
        case O_HGT: if ((s32)pref(A) > (s32)pref(B)) spu_fault(t, w, "halt (hgt)"); break;
        case O_HGTI: if ((s32)pref(A) > I10) spu_fault(t, w, "halt (hgti)"); break;
        case O_HLGT: if (pref(A) > pref(B)) spu_fault(t, w, "halt (hlgt)"); break;
        case O_HLGTI: if (pref(A) > (u32)I10) spu_fault(t, w, "halt (hlgti)"); break;
        // ---- branches
        case O_BR: npc = pc + (u32)(I16 << 2); break;
        case O_BRA: npc = (u32)(I16 << 2); break;
        case O_BRSL: D = pref_only(pc + 4); npc = pc + (u32)(I16 << 2); break;
        case O_BRASL: D = pref_only(pc + 4); npc = (u32)(I16 << 2); break;
        case O_BI: npc = pref(A); irq_flags(t, w); break;
        case O_BISL: { u32 tgt = pref(A); D = pref_only(pc + 4); npc = tgt; irq_flags(t, w); break; }
        case O_IRET: npc = t.srr0; irq_flags(t, w); break;
        case O_BISLED: {
            u32 tgt = pref(A);
            D = pref_only(pc + 4);
            bool pending;
            {
                std::lock_guard<std::mutex> lk(t.mtx);
                update_events(t);
                pending = (t.event_stat & t.event_mask) != 0;
            }
            if (pending) npc = tgt;
            irq_flags(t, w);
            break;
        }
        // (halfword forms test SPU halfword 1 of the preferred word: host halfword 6)
#define PREF_H(x) ((u16)_mm_extract_epi16((x), 6))
        case O_BRZ: if (pref(D) == 0) npc = pc + (u32)(I16 << 2); break;
        case O_BRNZ: if (pref(D) != 0) npc = pc + (u32)(I16 << 2); break;
        case O_BRHZ: if (PREF_H(D) == 0) npc = pc + (u32)(I16 << 2); break;
        case O_BRHNZ: if (PREF_H(D) != 0) npc = pc + (u32)(I16 << 2); break;
        case O_BIZ: if (pref(D) == 0) { npc = pref(A); irq_flags(t, w); } break;
        case O_BINZ: if (pref(D) != 0) { npc = pref(A); irq_flags(t, w); } break;
        case O_BIHZ: if (PREF_H(D) == 0) { npc = pref(A); irq_flags(t, w); } break;
        case O_BIHNZ: if (PREF_H(D) != 0) { npc = pref(A); irq_flags(t, w); } break;
        case O_HBR: case O_HBRA: case O_HBRR: case O_LNOP: case O_NOP: case O_SYNC: case O_DSYNC: break;
        // ---- floating point (single)
        // Four lanes natively (truncating, DAZ/FTZ flush like the SPU); lanes whose result leaves the IEEE
        // range are redone in double, and zero results are +0 (xf_finish). No NaN reaches a register, so
        // compiled blocks and the interpreter agree bit for bit.
        case O_FA: { __m128i a_ = A, b_ = B; D = xf_finish<XF_A, NOXF>(_mm_add_ps(fv(a_), fv(b_)), a_, b_, _mm_setzero_si128()); break; }
        case O_FS: { __m128i a_ = A, b_ = B; D = xf_finish<XF_S, NOXF>(_mm_sub_ps(fv(a_), fv(b_)), a_, b_, _mm_setzero_si128()); break; }
        case O_FM: { __m128i a_ = A, b_ = B; D = xf_finish<XF_M, NOXF>(_mm_mul_ps(fv(a_), fv(b_)), a_, b_, _mm_setzero_si128()); break; }
        case O_FMA: { __m128i a_ = g[RA].i, b_ = g[RB].i, c_ = g[RC].i; T4 = xf_finish<XF_MA, NOXF>(_mm_fmadd_ps(fv(a_), fv(b_), fv(c_)), a_, b_, c_); break; }
        case O_FMS: { __m128i a_ = g[RA].i, b_ = g[RB].i, c_ = g[RC].i; T4 = xf_finish<XF_MS, NOXF>(_mm_fmsub_ps(fv(a_), fv(b_), fv(c_)), a_, b_, c_); break; }
        case O_FNMS: { __m128i a_ = g[RA].i, b_ = g[RB].i, c_ = g[RC].i; T4 = xf_finish<XF_NMS, NOXF>(_mm_fnmadd_ps(fv(a_), fv(b_), fv(c_)), a_, b_, c_); break; }
        case O_FCGT: D = _mm_cmpgt_epi32(xf_key4(A), xf_key4(B)); break;
        case O_FCMGT: D = _mm_cmpgt_epi32(xf_mag4(A), xf_mag4(B)); break;
        case O_FCEQ: D = _mm_cmpeq_epi32(xf_key4(A), xf_key4(B)); break;
        case O_FCMEQ: D = _mm_cmpeq_epi32(xf_mag4(A), xf_mag4(B)); break;
        // Estimates, as the hardware has them (frest4 / frsqest4 / fi4 above)
        case O_FREST: D = frest4(A); break;
        case O_FRSQEST: D = frsqest4(A); break;
        case O_FI: D = fi4(A, B); break;
        // Conversions: in SIMD when the scale is a normal float (the scale is exact, so scaling after
        // the conversion rounds the same; DAZ/FTZ flush as the SPU does), else per lane in double.
        // Checked against the per-lane versions on random inputs.
        case O_CFLTS: {
            int e = 173 - (int)I8;
            if (__builtin_expect(e < -126 || e > 127 || xf_any(A), 0)) { D = cflts_lanes(A, e); break; }
            __m128 x = _mm_mul_ps(fv(A), _mm_set1_ps((f32)pow2(e)));
            __m128i r = _mm_cvttps_epi32(x);  // 0x80000000 out of range: flipped to INT32_MAX above it
            r = _mm_xor_si128(r, iv(_mm_cmpge_ps(x, _mm_set1_ps(2147483648.0f))));
            D = _mm_and_si128(r, iv(_mm_cmpord_ps(x, x)));
            break;
        }
        case O_CFLTU: {
            int e = 173 - (int)I8;
            if (__builtin_expect(e < -126 || e > 127 || xf_any(A), 0)) { D = cfltu_lanes(A, e); break; }
            __m128 x = _mm_max_ps(_mm_mul_ps(fv(A), _mm_set1_ps((f32)pow2(e))), _mm_setzero_ps());
#if SPU_AVX512  // (out of range gives all ones, as saturating wants)
            D = _mm_cvttps_epu32(x);
#else
            __m128 two31 = _mm_set1_ps(2147483648.0f);
            __m128i lo = _mm_cvttps_epi32(x);
            __m128i hi = _mm_add_epi32(_mm_cvttps_epi32(_mm_sub_ps(x, two31)), _mm_set1_epi32((int)0x80000000));
            __m128i r = _mm_blendv_epi8(lo, hi, iv(_mm_cmpge_ps(x, two31)));
            D = _mm_or_si128(r, iv(_mm_cmpge_ps(x, _mm_set1_ps(4294967296.0f))));
#endif
            break;
        }
        case O_CSFLT: {
            int e = (int)I8 - 155;
            // (past 2^95 a 32-bit integer can scale beyond the IEEE range: those go through double)
            if (e < -126 || e > 95) { D = csflt_lanes(A, e); break; }
            D = iv(_mm_mul_ps(_mm_cvtepi32_ps(A), _mm_set1_ps((f32)pow2(e))));
            break;
        }
        case O_CUFLT: {
            int e = (int)I8 - 155;
            if (e < -126 || e > 95) { D = cuflt_lanes(A, e); break; }
#if SPU_AVX512  // (one truncation, as the sum below has)
            __m128 u = _mm_cvtepu32_ps(A);
#else
            __m128 hi = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(A, 16)), _mm_set1_ps(65536.0f));
            __m128 lo = _mm_cvtepi32_ps(_mm_and_si128(A, _mm_set1_epi32(0xFFFF)));
            __m128 u = _mm_add_ps(hi, lo);
#endif
            D = iv(_mm_mul_ps(u, _mm_set1_ps((f32)pow2(e))));
            break;
        }
        // FESD and FRDS are IEEE conversions (exponent 255 is infinity / NaN there, SPU ISA 9.2.1)
        case O_FESD: {
            __m128 x = fv(A);
            D = _mm_castpd_si128(_mm_cvtps_pd(_mm_shuffle_ps(x, x, _MM_SHUFFLE(3, 1, 3, 1))));
            break;
        }
        case O_FRDS: D = dp_call(DP_RDS, D, A, B); break;
        case O_FSCRRD: D = _mm_setzero_si128(); break;
        case O_FSCRWR: break;
        // ---- floating point (double)
        case O_DFA: D = dp_call(DP_A, D, A, B); break;
        case O_DFS: D = dp_call(DP_S, D, A, B); break;
        case O_DFM: D = dp_call(DP_M, D, A, B); break;
        case O_DFMA: D = dp_call(DP_MA, D, A, B); break;
        case O_DFMS: D = dp_call(DP_MS, D, A, B); break;
        case O_DFNMS: D = dp_call(DP_NMS, D, A, B); break;
        case O_DFNMA: D = dp_call(DP_NMA, D, A, B); break;
        case O_DFCEQ: case O_DFCGT: case O_DFCMEQ: case O_DFCMGT: {
            alignas(16) f64 a2[2], b2[2];
            alignas(16) u64 r[2];
            _mm_store_si128((__m128i*)a2, A);
            _mm_store_si128((__m128i*)b2, B);
            for (int i = 0; i < 2; i++) {
                bool c = op == O_DFCEQ ? a2[i] == b2[i] : op == O_DFCGT ? a2[i] > b2[i] : op == O_DFCMEQ ? fabs(a2[i]) == fabs(b2[i]) : fabs(a2[i]) > fabs(b2[i]);
                r[i] = c ? ~0ULL : 0;
            }
            D = _mm_load_si128((const __m128i*)r);
            break;
        }
        case O_DFTSV: {
            alignas(16) f64 a2[2];
            alignas(16) u64 r[2];
            _mm_store_si128((__m128i*)a2, A);
            u32 m = I7 & 0x7F;
            for (int i = 0; i < 2; i++) {
                f64 x = a2[i]; bool res = false;
                if ((m & 0x40) && x != x) res = true;
                if ((m & 0x20) && std::isinf(x) && x > 0) res = true;
                if ((m & 0x10) && std::isinf(x) && x < 0) res = true;
                if ((m & 0x08) && x == 0 && !std::signbit(x)) res = true;
                if ((m & 0x04) && x == 0 && std::signbit(x)) res = true;
                if ((m & 0x02) && std::fpclassify(x) == FP_SUBNORMAL && x > 0) res = true;
                if ((m & 0x01) && std::fpclassify(x) == FP_SUBNORMAL && x < 0) res = true;
                r[i] = res ? ~0ULL : 0;
            }
            D = _mm_load_si128((const __m128i*)r);
            break;
        }
        // ---- channels / special
        case O_RDCH: { u32 v = read_channel(t, RA); if (t.stop_requested) return false; D = pref_only(v); break; }
        case O_RCHCNT: { u32 v = channel_count(t, RA); D = pref_only(v); break; }
        case O_WRCH: write_channel(t, RA, pref(D)); if (t.stop_requested) return false; break;
        case O_MFSPR: D = _mm_setzero_si128(); break;
        case O_MTSPR: break;
        case O_STOP: {
            t.pc = npc;
            if (!stop_and_signal(t, w & 0x3FFF)) return false;
            npc = t.pc;
            break;
        }
        case O_STOPD: spu_fault(t, w, "stopd");
#undef D
#undef A
#undef B
#undef C
#undef T4
#undef S16
#undef S32
#undef CNT
#undef LO16
#undef PREF_H
        default:
            spu_fault(t, w, "unknown instruction");
    }
    return true;
}

// A compiled block (generated\spu): runs the instructions from pc up to and including the first
// one that can change the flow, returns the next pc (~0u: leave run()).
struct BlockInfo {
    u64 hash;
    u32 pc, n;
    const u32* words;  // as stored in LS (big-endian), to check the code is still there
    BlockFn fn;
};
extern const BlockInfo g_spu_blocks[];
extern const u32 g_spu_block_count;

}  // namespace spu
