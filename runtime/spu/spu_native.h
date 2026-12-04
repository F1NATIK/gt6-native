// Native versions of the hottest SPU kernels of GT6's final-image job. They write exactly the bytes the
// SPU code writes (GT6_NATIVE_VERIFY=<n> compares every n-th call against the compiled SPU code;
// GT6_NATIVE=0 turns them off). A kernel only runs natively when its code and mask data are the expected ones.
// Included by spu_interp.cpp, after find_block.
alignas(16) static u8 k_ov_code[716];  // read from the game at start (natives_load)
alignas(16) static u8 k_ov_masks0[48];  // read from the game at start (natives_load)
alignas(16) static u8 k_ov_masks1[144];  // read from the game at start (natives_load)

// ---- 0x07520: the overlay kernel. For each of $4 qwords of the 3D row at $3 (in place), tone-maps the
// pixel by its alpha and adds the overlay, bilinear between the rows at $5 and $6: x from $7 in Q.14,
// y weights from $9. The output word is {00, R, G, B}. All float ops keep the SPU's order: thread MXCSR
// is RZ + FTZ, the values stay in the IEEE range (see NOXF_BLOCKS in tools\spu_gen.py).
alignas(32) static float g_ov_s[256];
static BlockFn g_ov_orig;

static void ov_init() {
    for (int i = 0; i < 256; i++) {
        __m128 a = _mm_set1_ps((float)i / 256.0f);
        // the exact constants of the SPU code
        __m128 d = _mm_fmadd_ps(a, _mm_castsi128_ps(_mm_set1_epi32(0x4538c007)), _mm_castsi128_ps(_mm_set1_epi32(0x45c0c722)));
        d = _mm_fmadd_ps(a, d, _mm_castsi128_ps(_mm_set1_epi32(0x43d07e7f)));
        d = _mm_fmadd_ps(a, d, _mm_castsi128_ps(_mm_set1_epi32(0x3f800000)));
        __m128 n = _mm_fmadd_ps(a, _mm_castsi128_ps(_mm_set1_epi32(0x45e8465f)), _mm_castsi128_ps(_mm_set1_epi32(0x45012423)));
        n = _mm_fmadd_ps(a, n, _mm_castsi128_ps(_mm_set1_epi32(0x41ccf255)));
        __m128i di = _mm_castps_si128(d);
        __m128 r = _mm_castsi128_ps(fi4(di, frest4(di)));
        __m128 nr = _mm_mul_ps(n, r);
        __m128 e = _mm_fnmadd_ps(d, r, _mm_castsi128_ps(_mm_set1_epi32(0x3f800001)));
        g_ov_s[i] = _mm_cvtss_f32(_mm_fmadd_ps(e, nr, nr));
    }
}

static inline __m256i ov_chan_r(__m256i w, __m256i one) { return _mm256_or_si256(one, _mm256_and_si256(w, _mm256_set1_epi32(0xFF00))); }
static inline __m256i ov_chan_g(__m256i w, __m256i one) { return _mm256_or_si256(one, _mm256_and_si256(_mm256_srli_epi32(w, 8), _mm256_set1_epi32(0xFF00))); }
static inline __m256i ov_chan_b(__m256i w, __m256i one) { return _mm256_or_si256(one, _mm256_and_si256(_mm256_srli_epi32(w, 16), _mm256_set1_epi32(0xFF00))); }
#define OV_F(x) _mm256_castsi256_ps(x)

// The output byte: the top byte of cfltu(v, 134), so trunc(v * 2^15) in 0..255.
static inline __m256i ov_byte(__m256 v) {
    __m256 s = _mm256_min_ps(_mm256_mul_ps(v, _mm256_set1_ps(32768.0f)), _mm256_set1_ps(255.0f));
    return _mm256_andnot_si256(_mm256_srai_epi32(_mm256_castps_si256(s), 31), _mm256_cvttps_epi32(s));
}

static void ov_native(const u8* src, u8* dst, const u8* r5, const u8* r6, u32 pairs, u32 pos, __m128 wy) {
    const __m256 wy8 = _mm256_broadcast_ps(&wy);
    const __m256 k129 = _mm256_set1_ps(129.0f), k128 = _mm256_set1_ps(128.0f);
    const __m256 w23 = _mm256_mul_ps(wy8, k129), w36 = _mm256_mul_ps(wy8, k128);
    const __m256 w30 = _mm256_sub_ps(k129, w23), w29 = _mm256_sub_ps(k128, w36);
    const __m256i one = _mm256_set1_epi32(0x3F800000);
    const __m256 kk = _mm256_castsi256_ps(_mm256_set1_epi32(0x3F800001));
    const __m256i step8 = _mm256_setr_epi32(0, 0x17FF, 0x2FFE, 0x47FD, 0x5FFC, 0x77FB, 0x8FFA, 0xA7F9);
    const __m256i i1 = _mm256_set1_epi32(1);
    for (u32 i = 0; i < pairs; i++, src += 32, dst += 32, pos += 0xBFF8) {
        __m256i px = _mm256_loadu_si256((const __m256i*)src);
        __m256 s = _mm256_i32gather_ps(g_ov_s, _mm256_and_si256(px, _mm256_set1_epi32(0xFF)), 4);
        __m256i p = _mm256_add_epi32(_mm256_set1_epi32((int)pos), step8);
        u32 k0 = pos >> 14;
        __m256i rel = _mm256_sub_epi32(_mm256_srli_epi32(p, 14), _mm256_set1_epi32((int)k0));
        __m256i rel1 = _mm256_add_epi32(rel, i1);
        __m256i win5 = _mm256_loadu_si256((const __m256i*)(r5 + k0 * 4)), win6 = _mm256_loadu_si256((const __m256i*)(r6 + k0 * 4));
        __m256i ta = _mm256_permutevar8x32_epi32(win5, rel), tb = _mm256_permutevar8x32_epi32(win5, rel1);
        __m256i tc = _mm256_permutevar8x32_epi32(win6, rel), td = _mm256_permutevar8x32_epi32(win6, rel1);
        __m256 xf = OV_F(_mm256_or_si256(one, _mm256_slli_epi32(_mm256_and_si256(_mm256_srli_epi32(p, 6), _mm256_set1_epi32(0xFC)), 8)));
        __m256 wa = _mm256_fnmadd_ps(xf, w29, w30), wb = _mm256_fmsub_ps(xf, w29, w29);
        __m256 wc = _mm256_fnmadd_ps(xf, w36, w23), wd = _mm256_fmsub_ps(xf, w36, w36);
#define OV_CH(F) _mm256_add_ps(_mm256_fmsub_ps(OV_F(F(px, one)), s, s), \
        _mm256_fmadd_ps(wd, OV_F(F(td, one)), _mm256_fmadd_ps(wc, OV_F(F(tc, one)), \
        _mm256_fmadd_ps(wb, OV_F(F(tb, one)), _mm256_fmsub_ps(wa, OV_F(F(ta, one)), kk)))))
        __m256i r = ov_byte(OV_CH(ov_chan_r)), g = ov_byte(OV_CH(ov_chan_g)), b = ov_byte(OV_CH(ov_chan_b));
#undef OV_CH
        __m256i out = _mm256_or_si256(_mm256_slli_epi32(r, 8), _mm256_or_si256(_mm256_slli_epi32(g, 16), _mm256_slli_epi32(b, 24)));
        _mm256_storeu_si256((__m256i*)dst, out);
    }
}

static const int g_nat_verify = getenv("GT6_NATIVE_VERIFY") ? atoi(getenv("GT6_NATIVE_VERIFY")) : 0;
static std::atomic<u64> g_nat_calls, g_nat_fallbacks, g_nat_checked, g_nat_bad, g_nat_tsc_n, g_nat_tsc_s;

// The SPU code of the kernel, from its entry until it returns (verification only).
static u32 run_spu_to(Thread& t, BlockFn entry, u32 ret) {
    u32 pc = entry(t) & 0x3FFFC;
    while (pc != ret) {
        const BlockInfo* b = find_block(t, pc);
        if (!b) return pc;
        pc = b->fn(t) & 0x3FFFC;
    }
    return pc;
}

__attribute__((preserve_none)) static u32 ov_entry(Thread& t) {
    const u8* ls = t.ls;
    u32 a3 = pref(t.gpr[3].i), n = pref(t.gpr[4].i), a5 = pref(t.gpr[5].i), a6 = pref(t.gpr[6].i), pos = pref(t.gpr[7].i);
    u32 ret = pref(t.gpr[0].i) & 0x3FFFC;
    __m128i steps = _mm_shuffle_epi32(t.gpr[8].i, 0x1B);  // SPU word order
    bool ok = !((a3 | a5 | a6) & 15) && n >= 2 && n <= 0x400 && !(n & 1) && a3 + n * 16 <= LS_SIZE &&
              !_mm_movemask_epi8(_mm_xor_si128(_mm_cmpeq_epi32(steps, _mm_setr_epi32(0x5FFC, 0x17FF, 0x2FFE, 0x47FD)), _mm_set1_epi32(-1)));
    if (ok) {
        u64 last = ((u64)pos + (u64)n * 4 * 0x17FF) >> 14;
        ok = last < 0x10000 && (u64)a5 + last * 4 + 64 <= LS_SIZE && (u64)a6 + last * 4 + 64 <= LS_SIZE &&
             memcmp(ls + 0x07520, k_ov_code, sizeof(k_ov_code)) == 0 && memcmp(ls + 0x08000, k_ov_masks0, sizeof(k_ov_masks0)) == 0 &&
             memcmp(ls + 0x08080, k_ov_masks1, sizeof(k_ov_masks1)) == 0;
    }
    if (!ok) {
        g_nat_fallbacks++;
        return g_ov_orig(t);
    }
    g_nat_calls++;
    __m128 wy = _mm_castsi128_ps(_mm_shuffle_epi32(t.gpr[9].i, 0x1B));
    if (g_nat_verify && (g_nat_calls.load(std::memory_order_relaxed) % g_nat_verify) == 0) {
        alignas(32) u8 out[0x400 * 16];
        u64 t0 = __rdtsc();
        ov_native(ls + a3, out, ls + a5, ls + a6, n / 2, pos, wy);
        u64 t1 = __rdtsc();
        if (run_spu_to(t, g_ov_orig, ret) != ret) return ret;  // left the kernel in the interpreter: not expected
        g_nat_tsc_n += t1 - t0;
        g_nat_tsc_s += __rdtsc() - t1;
        u64 checks = ++g_nat_checked;
        if (memcmp(out, ls + a3, n * 16)) {
            u64 bad = ++g_nat_bad;
            if (bad <= 8)
                for (u32 i = 0; i < n * 16; i += 4)
                    if (memcmp(out + i, ls + a3 + i, 4)) {
                        LOGI("NATIVE overlay MISMATCH row %05x px %u native %02x%02x%02x%02x spu %02x%02x%02x%02x pos %08x", a3, i / 4,
                             out[i], out[i + 1], out[i + 2], out[i + 3], ls[a3 + i], ls[a3 + i + 1], ls[a3 + i + 2], ls[a3 + i + 3], pos);
                        break;
                    }
        }
        if ((checks & 0x3FFF) == 0)
            LOGI("NATIVE overlay: %llu rows checked, %llu differ, %llu fell back; cycles per row native %llu, SPU code %llu", (unsigned long long)checks,
                 (unsigned long long)g_nat_bad.load(), (unsigned long long)g_nat_fallbacks.load(),
                 (unsigned long long)(g_nat_tsc_n.load() / checks), (unsigned long long)(g_nat_tsc_s.load() / checks));
        return ret;
    }
    ov_native(ls + a3, t.ls + a3, ls + a5, ls + a6, n / 2, pos, wy);
    ls_written(t, a3, n * 16);
    return ret;
}

static BlockInfo g_nat_ov_block;

// ---- 0x06bb0: the edge filter, one row at a time.
alignas(16) static u8 k_f1_code[1684];  // read from the game at start (natives_load)
alignas(16) static u8 k_f1_data0[160];  // read from the game at start (natives_load)
alignas(16) static u8 k_f1_data1[256];  // read from the game at start (natives_load)

static inline __m128i nf_absdb(__m128i a, __m128i b) { return _mm_or_si128(_mm_subs_epu8(a, b), _mm_subs_epu8(b, a)); }
static inline __m128i nf_sumb(__m128i a, __m128i b) {
    __m128i one8 = _mm_set1_epi8(1), one16 = _mm_set1_epi16(1);
    __m128i sa = _mm_madd_epi16(_mm_maddubs_epi16(a, one8), one16), sb = _mm_madd_epi16(_mm_maddubs_epi16(b, one8), one16);
    return _mm_or_si128(_mm_slli_epi32(sb, 16), sa);
}
static inline __m128i nf_selb(__m128i a, __m128i b, __m128i c) { return _mm_or_si128(_mm_and_si128(b, c), _mm_andnot_si128(c, a)); }
static inline __m128i nf_blend(__m128i a, __m128i b, __m128i m) { return iv(_mm_blendv_ps(fv(a), fv(b), fv(m))); }
template <int N>
static inline __m128i nf_rotqbi(__m128i v) {  // the whole register, N bits to the left
    return _mm_or_si128(_mm_slli_epi64(v, N), _mm_shuffle_epi32(_mm_srli_epi64(v, 64 - N), 0x4E));
}
static inline void nf_store(u8* ls, u32 a, __m128i v) { _mm_storeu_si128((__m128i*)(ls + (a & 0x3FFF0)), _mm_shuffle_epi8(v, vrev_mask())); }
// A fm by an estimate. An estimate of 1/0 has exponent 255, which the SPU multiplies as a huge value; only cfltu
// (which saturates) reads the result, so FLT_MAX with the sign of the product does the same, and 0 stays 0.
static inline __m128i nf_fm_est(__m128i a, __m128i est) {
    __m128 r = _mm_mul_ps(fv(a), fv(est));
    __m128 ext = fv(_mm_cmpeq_epi32(_mm_and_si128(est, _mm_set1_epi32(0x7F800000)), _mm_set1_epi32(0x7F800000)));
    if (__builtin_expect(_mm_movemask_ps(ext), 0)) {
        __m128 big = _mm_or_ps(_mm_and_ps(fv(a), fv(_mm_set1_epi32((int)0x80000000))), fv(_mm_set1_epi32(0x7F7FFFFF)));
        big = _mm_andnot_ps(_mm_cmpeq_ps(fv(a), _mm_setzero_ps()), big);
        r = _mm_blendv_ps(r, big, ext);
    }
    return iv(r);
}
static inline __m128i nf_cfltu(__m128i a, float scale) {
    __m128 x = _mm_max_ps(_mm_mul_ps(fv(a), _mm_set1_ps(scale)), _mm_setzero_ps());
#if SPU_AVX512
    return _mm_cvttps_epu32(x);
#else
    __m128 two31 = _mm_set1_ps(2147483648.0f);
    __m128i lo = _mm_cvttps_epi32(x);
    __m128i hi = _mm_add_epi32(_mm_cvttps_epi32(_mm_sub_ps(x, two31)), _mm_set1_epi32((int)0x80000000));
    __m128i r = _mm_blendv_epi8(lo, hi, iv(_mm_cmpge_ps(x, two31)));
    return _mm_or_si128(r, iv(_mm_cmpge_ps(x, _mm_set1_ps(4294967296.0f))));
#endif
}
static inline __m128i nf_cuflt(__m128i a, int scale_bits) {
#if SPU_AVX512
    __m128 u = _mm_cvtepu32_ps(a);
#else
    __m128 hi = _mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(a, 16)), _mm_set1_ps(65536.0f));
    __m128 lo = _mm_cvtepi32_ps(_mm_and_si128(a, _mm_set1_epi32(0xFFFF)));
    __m128 u = _mm_add_ps(hi, lo);
#endif
    return iv(_mm_mul_ps(u, fv(_mm_set1_epi32(scale_bits))));
}
#include "spu/spu_native_f1.inc"

static BlockFn g_f1_orig;
static std::atomic<u64> g_f1_calls, g_f1_fallbacks, g_f1_checked, g_f1_bad, g_f1_tsc_n, g_f1_tsc_s;
__attribute__((preserve_none)) static u32 f1_entry(Thread& t) {
    u8* ls = t.ls;
    if (memcmp(ls + 0x06bb0, k_f1_code, sizeof(k_f1_code)) || memcmp(ls + 0x07fe0, k_f1_data0, sizeof(k_f1_data0)) ||
        memcmp(ls + 0x08380, k_f1_data1, sizeof(k_f1_data1))) {
        g_f1_fallbacks++;
        return g_f1_orig(t);
    }
    u32 ret = pref(t.gpr[0].i) & 0x3FFFC;
    u64 call = ++g_f1_calls;
    if (g_nat_verify && call % ((u64)g_nat_verify * 8) == 0) {
        static thread_local u8* copy = (u8*)_aligned_malloc(LS_SIZE + 0x100, 128);
        memcpy(copy, ls, LS_SIZE);
        u64 t0 = __rdtsc();
        f1_kernel(copy, t.gpr);
        u64 t1 = __rdtsc();
        u32 sp = pref(t.gpr[1].i) & 0x3FFF0;
        if (run_spu_to(t, g_f1_orig, ret) != ret) return ret;
        g_f1_tsc_n += t1 - t0;
        g_f1_tsc_s += __rdtsc() - t1;
        u64 checks = ++g_f1_checked;
        // (below the stack pointer the SPU code saves registers, which nothing reads)
        memcpy(copy + sp - 48, ls + sp - 48, 48);
        if (memcmp(copy, ls, LS_SIZE)) {
            u64 bad = ++g_f1_bad;
            if (bad <= 8)
                for (u32 i = 0; i < LS_SIZE; i += 4)
                    if (memcmp(copy + i, ls + i, 4)) {
                        LOGI("NATIVE edge filter MISMATCH at %05x native %02x%02x%02x%02x spu %02x%02x%02x%02x (out %05x center %05x)", i,
                             copy[i], copy[i + 1], copy[i + 2], copy[i + 3], ls[i], ls[i + 1], ls[i + 2], ls[i + 3], pref(t.gpr[3].i), 0);
                        break;
                    }
        }
        if ((checks & 0x7FF) == 0)
            LOGI("NATIVE edge filter: %llu rows checked, %llu differ, %llu fell back; cycles per row native %llu, SPU code %llu", (unsigned long long)checks,
                 (unsigned long long)g_f1_bad.load(), (unsigned long long)g_f1_fallbacks.load(),
                 (unsigned long long)(g_f1_tsc_n.load() / checks), (unsigned long long)(g_f1_tsc_s.load() / checks));
        return ret;
    }
    u32 n = pref(t.gpr[4].i);
    f1_kernel(ls, t.gpr);
    ls_written(t, pref(t.gpr[3].i), (n + 2) * 16);
    ls_written(t, pref(t.gpr[11].i), (n + 2) * 16);
    ls_written(t, pref(t.gpr[12].i), (n + 2) * 16);
    return ret;
}
static BlockInfo g_nat_f1_block;


// ---- 0x09318 and 0x09878: the audio job's biquad filter loops (CellSpursKernel0), one sample per pass, in place
// (09318) or from one buffer into another (09878). Only the preferred word of each register is a sample or state;
// the other lanes are never stored or read again (the states go back with cwd + shufb of the preferred word), so
// those lanes are left as they were. Each pass is done in the SPU's order of fused operations on the preferred
// word; a pass with an operand of 2^63 or more, or a result past that, is left to the SPU code from its start.
alignas(16) static u8 k_bq1_code[88];  // read from the game at start (natives_load)
alignas(16) static u8 k_bq2_code[88];  // read from the game at start (natives_load)
static BlockFn g_bq1_orig, g_bq2_orig;
static std::atomic<u64> g_bq_calls, g_bq_bail, g_bq_checked, g_bq_bad;

static inline float gpf(const Thread& t, int r) { u32 v = pref(t.gpr[r].i); float f; memcpy(&f, &v, 4); return f; }
static inline void spr(Thread& t, int r, u32 v) { t.gpr[r].i = _mm_insert_epi32(t.gpr[r].i, (int)v, 3); }
static inline void spf(Thread& t, int r, float f) { u32 v; memcpy(&v, &f, 4); spr(t, r, v); }
static inline u32 fbits(float f) { u32 v; memcpy(&v, &f, 4); return v; }
// one SPU single op's result: +0 for a zero, and whether it stays in the range plain host floats handle exactly
static inline float bq_fix(float r, bool& ok) {
    u32 v = fbits(r);
    if ((v & 0x7FFFFFFF) == 0) return 0.0f;
    if (((v >> 23) & 0xFF) >= 190) ok = false;
    return r;
}
static inline bool bq_small(float f) { return ((fbits(f) >> 23) & 0xFF) < 190; }
static inline float fm1(float a, float b, bool& ok) { return bq_fix(_mm_cvtss_f32(_mm_mul_ss(_mm_set_ss(a), _mm_set_ss(b))), ok); }
static inline float fma1(float a, float b, float c, bool& ok) { return bq_fix(_mm_cvtss_f32(_mm_fmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c))), ok); }
static inline float fnms1(float a, float b, float c, bool& ok) { return bq_fix(_mm_cvtss_f32(_mm_fnmadd_ss(_mm_set_ss(a), _mm_set_ss(b), _mm_set_ss(c))), ok); }
static inline float ls_f32(const u8* ls, u32 a) { u32 v; memcpy(&v, ls + (a & 0x3FFFC), 4); v = __builtin_bswap32(v); float f; memcpy(&f, &v, 4); return f; }
static inline void ls_wf32(u8* ls, u32 a, float f) { u32 v = __builtin_bswap32(fbits(f)); memcpy(ls + (a & 0x3FFFC), &v, 4); }

// Returns the pc to go on at: 0x09370 when done, 0x09318 to let the SPU code do the rest.
static u32 bq1_native(Thread& t) {
    u8* ls = t.ls;
    u32 a7 = pref(t.gpr[7].i);
    const u32 a14 = pref(t.gpr[14].i), a22 = pref(t.gpr[22].i);
    const float b1 = gpf(t, 19), b0 = gpf(t, 21), b2 = gpf(t, 18), a1 = gpf(t, 17), a2 = gpf(t, 20);
    float x1 = gpf(t, 13), x2 = gpf(t, 16), y1 = gpf(t, 10), y2 = gpf(t, 11);
    float t57 = 0, t56 = 0, t55 = 0, t54 = 0, x = 0, x1_old = gpf(t, 12), y1_old = gpf(t, 15), y = gpf(t, 9);
    if (!(bq_small(b0) && bq_small(b1) && bq_small(b2) && bq_small(a1) && bq_small(a2) && bq_small(x1) && bq_small(x2) && bq_small(y1) && bq_small(y2)))
        return 0x09318;
    bool done = false, any = false;
    const u32 first = a7;
    while (!done) {
        const u32 ea = a7 + a14;
        const float xi = ls_f32(ls, ea);
        if (!bq_small(xi)) break;
        bool ok = true;
        const float r57 = fm1(x1, b1, ok);
        const float r56 = fma1(b0, xi, r57, ok);
        const float r55 = fma1(x2, b2, r56, ok);
        const float r54 = fnms1(y1, a1, r55, ok);
        const float r9 = fnms1(y2, a2, r54, ok);
        if (!ok) break;
        ls_wf32(ls, ea, r9);
        t57 = r57, t56 = r56, t55 = r55, t54 = r54, x = xi;
        x1_old = x1;      // ori $12,$13
        y1_old = y1;      // shlqbyi $15,$10
        x2 = x1;          // shlqbyi $16,$12
        x1 = xi;          // ori $13,$8
        y2 = y1;          // ori $11,$10
        y1 = y = r9;      // ori $10,$9
        a7 += 4;
        any = true;
        done = a7 == a22;
    }
    if (!any) return 0x09318;
    const u32 last_ea = a7 - 4 + a14;
    ls_written(t, first + a14, a7 - first);
    spf(t, 57, t57), spf(t, 56, t56), spf(t, 55, t55), spf(t, 54, t54);
    spf(t, 8, x), spf(t, 9, y), spf(t, 10, y1), spf(t, 11, y2), spf(t, 12, x1_old), spf(t, 13, x1), spf(t, 15, y1_old), spf(t, 16, x2);
    t.gpr[58].i = t.gpr[51].i = ls_load(ls, last_ea);  // (the stored qword: the loaded one with the result in it)
    spr(t, 59, last_ea);
    spr(t, 7, a7);
    spr(t, 50, done ? 0xFFFFFFFFu : 0);
    return done ? 0x09370 : 0x09318;
}

static u32 bq2_native(Thread& t) {
    u8* ls = t.ls;
    u32 a7 = pref(t.gpr[7].i);
    const u32 a14 = pref(t.gpr[14].i), a17 = pref(t.gpr[17].i), a22 = pref(t.gpr[22].i);
    const float b1 = gpf(t, 20), b0 = gpf(t, 23), b2 = gpf(t, 19), a1 = gpf(t, 18), a2 = gpf(t, 21);
    float x1 = gpf(t, 13), x2 = gpf(t, 15), y1 = gpf(t, 10), y2 = gpf(t, 11);
    float t74 = 0, t86 = 0, t85 = 0, t83 = 0, x = 0, x1_old = gpf(t, 12), y1_old = gpf(t, 16), y = gpf(t, 8);
    if (!(bq_small(b0) && bq_small(b1) && bq_small(b2) && bq_small(a1) && bq_small(a2) && bq_small(x1) && bq_small(x2) && bq_small(y1) && bq_small(y2)))
        return 0x09878;
    bool done = false, any = false;
    const u32 first = a7;
    while (!done) {
        const float xi = ls_f32(ls, a7 + a17);
        if (!bq_small(xi)) break;
        bool ok = true;
        const float r74 = fm1(b1, x1, ok);
        const float r86 = fma1(b0, xi, r74, ok);
        const float r85 = fma1(b2, x2, r86, ok);
        const float r83 = fnms1(a1, y1, r85, ok);
        const float r8 = fnms1(a2, y2, r83, ok);
        if (!ok) break;
        ls_wf32(ls, a7 + a14, r8);
        t74 = r74, t86 = r86, t85 = r85, t83 = r83, x = xi;
        x1_old = x1;      // ori $12,$13
        y1_old = y1;      // ori $16,$10
        x1 = xi;          // shlqbyi $13,$9
        x2 = x1_old;      // shlqbyi $15,$12
        y2 = y1;          // ori $11,$10
        y1 = y = r8;      // ori $10,$8
        a7 += 4;
        any = true;
        done = a7 == a22;
    }
    if (!any) return 0x09878;
    ls_written(t, first + a14, a7 - first);
    spf(t, 74, t74), spf(t, 86, t86), spf(t, 85, t85), spf(t, 83, t83);
    spf(t, 9, x), spf(t, 8, y), spf(t, 10, y1), spf(t, 11, y2), spf(t, 12, x1_old), spf(t, 13, x1), spf(t, 15, x2), spf(t, 16, y1_old);
    const u32 last = a7 - 4;
    t.gpr[89].i = ls_load(ls, last + a17);
    t.gpr[80].i = t.gpr[77].i = ls_load(ls, last + a14);
    spr(t, 90, last + a17);
    spr(t, 7, a7);
    spr(t, 79, done ? 0xFFFFFFFFu : 0);
    return done ? 0x098d0 : 0x09878;
}

template <int K>
__attribute__((preserve_none)) static u32 bq_entry(Thread& t) {
    const u8* code = K == 1 ? k_bq1_code : k_bq2_code;
    const u32 pc = K == 1 ? 0x09318 : 0x09878;
    BlockFn orig = K == 1 ? g_bq1_orig : g_bq2_orig;
    const u32 a7 = pref(t.gpr[7].i), a22 = pref(t.gpr[22].i);
    if (memcmp(t.ls + pc, code, sizeof(k_bq1_code)) || ((a22 - a7) & 3) || a22 - a7 > 0x40000 || a22 == a7) return orig(t);
    const u64 call = ++g_bq_calls;
    if (g_nat_verify && call % ((u64)g_nat_verify * 16) == 0) {
        static thread_local u8* copy = (u8*)_aligned_malloc(LS_SIZE + 0x100, 128);
        static thread_local v128 regs[128];
        memcpy(copy, t.ls, LS_SIZE);
        memcpy(regs, t.gpr, sizeof(regs));
        u32 npc_n = K == 1 ? bq1_native(t) : bq2_native(t);
        // the SPU code from the same start, on the copy
        u8* mine = t.ls;
        static thread_local v128 nat_regs[128];
        memcpy(nat_regs, t.gpr, sizeof(nat_regs));
        static thread_local u8* nat_ls = (u8*)_aligned_malloc(LS_SIZE + 0x100, 128);
        memcpy(nat_ls, mine, LS_SIZE);
        memcpy(mine, copy, LS_SIZE);
        memcpy(t.gpr, regs, sizeof(regs));
        u32 npc_s = orig(t) & 0x3FFFC;
        while (npc_s == pc) npc_s = orig(t) & 0x3FFFC;
        g_bq_checked++;
        bool bad = npc_n != pc && npc_n != npc_s;
        if (npc_n != pc) {
            bad = bad || memcmp(nat_ls, mine, LS_SIZE) != 0;
            static const int live1[] = {7, 8, 9, 10, 11, 12, 13, 15, 16, 50, 51, 54, 55, 56, 57, 58, 59};
            static const int live2[] = {7, 8, 9, 10, 11, 12, 13, 15, 16, 74, 77, 79, 80, 83, 85, 86, 89, 90};
            const int* lv = K == 1 ? live1 : live2;
            const int nl = K == 1 ? 17 : 18;
            for (int i = 0; i < nl; i++)
                if (pref(nat_regs[lv[i]].i) != pref(t.gpr[lv[i]].i)) {
                    if (g_bq_bad.load() < 8) LOGI("NATIVE biquad %05x MISMATCH reg %d native %08x spu %08x", pc, lv[i], pref(nat_regs[lv[i]].i), pref(t.gpr[lv[i]].i));
                    bad = true;
                }
        } else g_bq_bail++;
        if (bad) g_bq_bad++;
        if ((g_bq_checked & 0x3FF) == 0)
            LOGI("NATIVE biquad: %llu checked, %llu differ, %llu left to the SPU code, of %llu calls", (unsigned long long)g_bq_checked.load(),
                 (unsigned long long)g_bq_bad.load(), (unsigned long long)g_bq_bail.load(), (unsigned long long)g_bq_calls.load());
        return npc_s;  // (the SPU code's result stays)
    }
    const u32 npc = K == 1 ? bq1_native(t) : bq2_native(t);
    if (npc == pc) {
        g_bq_bail++;
        return orig(t);
    }
    return npc;
}
static BlockInfo g_nat_bq1_block, g_nat_bq2_block;


// ---- 0x090c4: the audio job's 4-tap resampling loop, one output sample a pass. The only state carried from pass to
// pass is $11 (output offset) and $12 (position, every lane stepped by $21); all else is read fresh. So the native
// code does every pass but the last, stepping those two registers as the SPU would, and the SPU code does the last
// pass itself, which leaves every register exactly as it would have. A pass with an operand of 2^63 or more goes
// to the SPU code from there.
alignas(16) static u8 k_rs_code[140];  // read from the game at start (natives_load)
static BlockFn g_rs_orig;
static std::atomic<u64> g_rs_calls, g_rs_checked, g_rs_bad;

static inline __m128i raw_lq(const u8* ls, u32 a) { return _mm_loadu_si128((const __m128i*)(ls + (a & 0x3FFF0))); }
// SPU shufb on vectors in memory byte order
static inline __m128i raw_shufb(__m128i a, __m128i b, __m128i c) {
    const __m128i lo = _mm_and_si128(c, _mm_set1_epi8(0x0F));
    const __m128i from_b = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8(0x10)), _mm_set1_epi8(0x10));
    __m128i r = _mm_blendv_epi8(_mm_shuffle_epi8(a, lo), _mm_shuffle_epi8(b, lo), from_b);
    const __m128i sp = _mm_cmplt_epi8(c, _mm_setzero_si128());  // bit 7: a constant
    if (__builtin_expect(_mm_movemask_epi8(sp), 0)) {
        const __m128i ff = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8((char)0xE0)), _mm_set1_epi8((char)0xC0));
        const __m128i h80 = _mm_cmpeq_epi8(_mm_and_si128(c, _mm_set1_epi8((char)0xE0)), _mm_set1_epi8((char)0xE0));
        const __m128i k = _mm_or_si128(ff, _mm_and_si128(h80, _mm_set1_epi8((char)0x80)));
        r = _mm_blendv_epi8(r, k, sp);
    }
    return r;
}
static inline __m128 raw_f4(__m128i v) {  // words in SPU order, as floats
    return _mm_castsi128_ps(_mm_shuffle_epi8(v, _mm_setr_epi8(3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12)));
}
static inline bool f4_small(__m128 v) {  // every lane below 2^63
    const __m128i e = _mm_srli_epi32(_mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7F800000)), 23);
    return _mm_movemask_epi8(_mm_cmpgt_epi32(e, _mm_set1_epi32(189))) == 0;
}
static inline __m128 f4_pos0(__m128 v) { return _mm_castsi128_ps(xf_pos0(_mm_castps_si128(v))); }

static u32 rs_native(Thread& t) {
    u8* ls = t.ls;
    const u32 a17 = pref(t.gpr[17].i), a21 = pref(t.gpr[21].i), a19 = pref(t.gpr[19].i), a15 = pref(t.gpr[15].i);
    const u32 a14 = pref(t.gpr[14].i), a20 = pref(t.gpr[20].i), a16 = pref(t.gpr[16].i), a13 = pref(t.gpr[13].i);
    const __m128i m18 = _mm_shuffle_epi8(t.gpr[18].i, vrev_mask());  // (in memory byte order)
    u32 a11 = pref(t.gpr[11].i), a12 = pref(t.gpr[12].i);
    u32 done = 0;
    const u32 first = a11;
    while (a11 + 4 != a15) {
        const u32 p26 = a17 + a12;
        const u32 r33 = p26 & a19;
        const s32 r24 = (s32)p26 >> 14, r68 = (s32)r33 >> 2;
        const u32 r71 = p26 >> 8;
        const u32 r28 = (u32)r24 << 4, r70 = a15 - (u32)r68, r29 = r71 & 48, r30 = r70 << 4, r69 = a14 + r28, r65 = (u32)r68 << 4;
        const __m128i r37 = raw_lq(ls, r29 + a20), r35 = raw_lq(ls, a14 + r28), r36 = raw_lq(ls, r69 + 16), r67 = raw_lq(ls, r30 + a16);
        const __m128i r38 = raw_lq(ls, r69 + 32), r62 = raw_lq(ls, r65 + a16);
        const __m128 f44 = raw_f4(raw_shufb(r35, r36, r37)), f64v = raw_f4(raw_shufb(r67, r67, m18)), f63 = raw_f4(raw_shufb(r36, r38, r37)), f62 = raw_f4(r62);
        if (!(f4_small(f44) && f4_small(f64v) && f4_small(f63) && f4_small(f62))) break;
        const __m128 f61 = f4_pos0(_mm_mul_ps(f63, f64v));
        const __m128 f59 = f4_pos0(_mm_fmadd_ps(f44, f62, f61));
        if (!f4_small(f59)) break;
        alignas(16) float l[4];
        _mm_store_ps(l, f59);
        const float s0 = _mm_cvtss_f32(f4_pos0(_mm_add_ss(_mm_set_ss(l[0]), _mm_set_ss(l[2]))));
        const float s1 = _mm_cvtss_f32(f4_pos0(_mm_add_ss(_mm_set_ss(l[1]), _mm_set_ss(l[3]))));
        const float s = _mm_cvtss_f32(f4_pos0(_mm_add_ss(_mm_set_ss(s0), _mm_set_ss(s1))));
        ls_wf32(ls, a11 + a13, s);
        a11 += 4;
        a12 += a21;
        done++;
    }
    if (!done) return 0x090c4;
    ls_written(t, first + a13, done * 4);
    t.gpr[11].i = _mm_add_epi32(t.gpr[11].i, _mm_set1_epi32((int)(done * 4)));
    t.gpr[12].i = _mm_add_epi32(t.gpr[12].i, _mm_mullo_epi32(t.gpr[21].i, _mm_set1_epi32((int)done)));
    return 0x090c4;
}

__attribute__((preserve_none)) static u32 rs_entry(Thread& t) {
    const u32 a11 = pref(t.gpr[11].i), a15 = pref(t.gpr[15].i);
    if (memcmp(t.ls + 0x090c4, k_rs_code, sizeof(k_rs_code)) || ((a15 - a11) & 3) || a15 - a11 > 0x40000 || a15 - a11 < 8) return g_rs_orig(t);
    const u64 call = ++g_rs_calls;
    if (g_nat_verify && call % ((u64)g_nat_verify * 16) == 0) {
        static thread_local u8* copy = (u8*)_aligned_malloc(LS_SIZE + 0x100, 128);
        static thread_local u8* nat_ls = (u8*)_aligned_malloc(LS_SIZE + 0x100, 128);
        static thread_local v128 regs[128], nat_regs[128];
        memcpy(copy, t.ls, LS_SIZE);
        memcpy(regs, t.gpr, sizeof(regs));
        rs_native(t);
        u32 npc = g_rs_orig(t) & 0x3FFFC;
        while (npc == 0x090c4) npc = g_rs_orig(t) & 0x3FFFC;
        memcpy(nat_ls, t.ls, LS_SIZE);
        memcpy(nat_regs, t.gpr, sizeof(nat_regs));
        memcpy(t.ls, copy, LS_SIZE);
        memcpy(t.gpr, regs, sizeof(regs));
        u32 npc_s = g_rs_orig(t) & 0x3FFFC;
        while (npc_s == 0x090c4) npc_s = g_rs_orig(t) & 0x3FFFC;
        g_rs_checked++;
        if (npc != npc_s || memcmp(nat_ls, t.ls, LS_SIZE) || memcmp(nat_regs, t.gpr, sizeof(nat_regs))) {
            if (g_rs_bad++ < 8) {
                for (int r = 0; r < 128; r++)
                    if (memcmp(&nat_regs[r], &t.gpr[r], 16)) { LOGI("NATIVE resampler MISMATCH reg %d native %08x spu %08x", r, pref(nat_regs[r].i), pref(t.gpr[r].i)); break; }
                for (u32 i = 0; i < LS_SIZE; i += 4)
                    if (memcmp(nat_ls + i, t.ls + i, 4)) { LOGI("NATIVE resampler MISMATCH at %05x", i); break; }
            }
        }
        if ((g_rs_checked & 0x3FF) == 0)
            LOGI("NATIVE resampler: %llu checked, %llu differ, of %llu calls", (unsigned long long)g_rs_checked.load(), (unsigned long long)g_rs_bad.load(), (unsigned long long)g_rs_calls.load());
        return npc_s;
    }
    rs_native(t);
    return g_rs_orig(t);  // (the last pass, or the rest after a pass left to it)
}
static BlockInfo g_nat_rs_block;

// The kernels' expected code and data are not kept here: they are read from the game program itself (EMAIN-1.22.elf,
// loaded in guest memory before the first SPU job: its read-only segment holds both SPU programs the kernels belong to,
// LS 0 at 0x1473000 for the final-image job and at 0x153eb80 for the audio job). Each run is checked against its
// FNV-1a fingerprint; a kernel whose runs don't match is not installed, and the SPU code runs it as before.
struct NativeRun { u8* buf; u32 len; u32 va; u64 fp; const char* name; };
static bool natives_load(const NativeRun* runs, int n) {
    bool ok = true;
    for (int i = 0; i < n; i++) {
        const u8* src = vm_ptr(runs[i].va);
        u64 h = 0xcbf29ce484222325ull;
        for (u32 j = 0; j < runs[i].len; j++) h = (h ^ src[j]) * 0x100000001b3ull;
        if (h != runs[i].fp) {
            LOGI("SPU: %s at %08x is not the expected one (fingerprint %016llx): its native kernel stays off", runs[i].name, runs[i].va, (unsigned long long)h);
            ok = false;
            continue;
        }
        memcpy(runs[i].buf, src, runs[i].len);
    }
    return ok;
}
static const NativeRun k_ov_runs[] = {{k_ov_code, sizeof(k_ov_code), 0x147a520, 0x3c71ee051ac2fdedull, "overlay code"},
                                      {k_ov_masks0, sizeof(k_ov_masks0), 0x147b000, 0x771606101a1daa55ull, "overlay masks 0"},
                                      {k_ov_masks1, sizeof(k_ov_masks1), 0x147b080, 0x092ccfe928ff2886ull, "overlay masks 1"}};
static const NativeRun k_f1_runs[] = {{k_f1_code, sizeof(k_f1_code), 0x1479bb0, 0x8b71f1831cb01efdull, "edge filter code"},
                                      {k_f1_data0, sizeof(k_f1_data0), 0x147afe0, 0xf8874e602f5c1635ull, "edge filter data 0"},
                                      {k_f1_data1, sizeof(k_f1_data1), 0x147b380, 0x4f0b87717be0f825ull, "edge filter data 1"}};
static const NativeRun k_bq1_runs[] = {{k_bq1_code, sizeof(k_bq1_code), 0x1547e98, 0x65f32a2882b054f5ull, "audio filter 1 code"}};
static const NativeRun k_bq2_runs[] = {{k_bq2_code, sizeof(k_bq2_code), 0x15483f8, 0xedab6bcb9d222f0eull, "audio filter 2 code"}};
static const NativeRun k_rs_runs[] = {{k_rs_code, sizeof(k_rs_code), 0x1547c44, 0xea80cfed23a86abcull, "audio resampler code"}};

// Under g_blk_mtx, from blocks_init.
static void natives_install(std::unordered_map<u64, const BlockInfo*>& map) {
    if (const char* e = getenv("GT6_NATIVE"); e && atoi(e) == 0) return;
    if (natives_load(k_ov_runs, 3))
    for (u32 i = 0; i < g_spu_block_count; i++) {
        const BlockInfo& b = g_spu_blocks[i];
        if (b.pc == 0x07520 && b.fn && b.n * 4 <= sizeof(k_ov_code) && memcmp(b.words, k_ov_code, b.n * 4) == 0) {
            ov_init();
            g_ov_orig = b.fn;
            g_nat_ov_block = b;
            g_nat_ov_block.fn = ov_entry;
            map[b.hash] = &g_nat_ov_block;
            LOGI("SPU: native overlay kernel in place%s", g_nat_verify ? " (verifying)" : "");
            break;
        }
    }
    if (const char* e = getenv("GT6_NATIVE_BQ"); !e || atoi(e) != 0) {
        const bool bq1 = natives_load(k_bq1_runs, 1), bq2 = natives_load(k_bq2_runs, 1);
        for (u32 i = 0; i < g_spu_block_count; i++) {
            const BlockInfo& b = g_spu_blocks[i];
            if (!b.fn) continue;
            if (bq1 && b.pc == 0x09318 && b.n * 4 == sizeof(k_bq1_code) && !memcmp(b.words, k_bq1_code, sizeof(k_bq1_code))) {
                g_bq1_orig = b.fn;
                g_nat_bq1_block = b;
                g_nat_bq1_block.fn = bq_entry<1>;
                map[b.hash] = &g_nat_bq1_block;
                LOGI("SPU: native audio filter 1 in place");
            }
            if (bq2 && b.pc == 0x09878 && b.n * 4 == sizeof(k_bq2_code) && !memcmp(b.words, k_bq2_code, sizeof(k_bq2_code))) {
                g_bq2_orig = b.fn;
                g_nat_bq2_block = b;
                g_nat_bq2_block.fn = bq_entry<2>;
                map[b.hash] = &g_nat_bq2_block;
                LOGI("SPU: native audio filter 2 in place");
            }
        }
    }
    if (const char* e = getenv("GT6_NATIVE_RS"); (!e || atoi(e) != 0) && natives_load(k_rs_runs, 1))
        for (u32 i = 0; i < g_spu_block_count; i++) {
            const BlockInfo& b = g_spu_blocks[i];
            if (b.fn && b.pc == 0x090c4 && b.n * 4 == sizeof(k_rs_code) && !memcmp(b.words, k_rs_code, sizeof(k_rs_code))) {
                g_rs_orig = b.fn;
                g_nat_rs_block = b;
                g_nat_rs_block.fn = rs_entry;
                map[b.hash] = &g_nat_rs_block;
                LOGI("SPU: native audio resampler in place");
            }
        }
    if (const char* e = getenv("GT6_NATIVE_F1"); e && atoi(e) == 0) return;
    if (natives_load(k_f1_runs, 3))
    for (u32 i = 0; i < g_spu_block_count; i++) {
        const BlockInfo& b = g_spu_blocks[i];
        if (b.pc == 0x06bb0 && b.fn && b.n * 4 <= sizeof(k_f1_code) && memcmp(b.words, k_f1_code, b.n * 4) == 0) {
            g_f1_orig = b.fn;
            g_nat_f1_block = b;
            g_nat_f1_block.fn = f1_entry;
            map[b.hash] = &g_nat_f1_block;
            LOGI("SPU: native edge filter in place%s", g_nat_verify ? " (verifying)" : "");
            break;
        }
    }
}