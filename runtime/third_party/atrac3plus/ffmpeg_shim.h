// Stands in for the parts of FFmpeg the ATRAC3+ files below use. FFmpeg's files here are LGPL 2.1+.
#pragma once
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <utility>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#define av_cold
#define av_assert0(c) do { if (!(c)) abort(); } while (0)
#define AV_LOG_ERROR 0
#define av_log(...) do {} while (0)
#define AVERROR_INVALIDDATA (-1)
#define AVERROR_PATCHWELCOME (-2)
#define avpriv_report_missing_feature(...) do {} while (0)
#define FFMAX(a, b) ((a) > (b) ? (a) : (b))
#define FFMIN(a, b) ((a) > (b) ? (b) : (a))
#define FFABS(a) ((a) >= 0 ? (a) : (-(a)))
#define FFSWAP(type, a, b) do { type swap_tmp = (b); (b) = (a); (a) = swap_tmp; } while (0)
#define FF_ARRAY_ELEMS(a) (sizeof(a) / sizeof((a)[0]))
#define DECLARE_ALIGNED(n, t, v) __attribute__((aligned(n))) t v
#define LOCAL_ALIGNED_32(t, v, ...) __attribute__((aligned(32))) t v __VA_ARGS__
#define LOCAL_ALIGNED(n, t, v, ...) __attribute__((aligned(n))) t v __VA_ARGS__
static inline int av_log2(unsigned v) { return v ? 31 - __builtin_clz(v) : 0; }
static inline unsigned av_zero_extend(unsigned v, unsigned n) { return v & ((1u << n) - 1); }
static inline int sign_extend(int v, unsigned bits) { unsigned s = 32 - bits; return (int)((unsigned)v << s) >> s; }
struct AVCodecContext {};
typedef int AVOnce;
#define AV_ONCE_INIT 0
#define ff_thread_once(once, fn) fn()

struct GetBitContext {
    const uint8_t* buf;
    int index, size_bits;
};
static inline unsigned gb_peek(const GetBitContext* g, int n) {  // n <= 25; zeros past the end
    unsigned v = 0;
    const int byte = g->index >> 3, size = g->size_bits >> 3;
    for (int i = 0; i < 4; i++) v = v << 8 | (byte + i < size ? g->buf[byte + i] : 0);
    return (v << (g->index & 7)) >> (32 - n);
}
static inline unsigned get_bits(GetBitContext* g, int n) {
    if (!n) return 0;
    unsigned v = gb_peek(g, n);
    g->index += n;
    return v;
}
static inline unsigned get_bits1(GetBitContext* g) { return get_bits(g, 1); }
static inline unsigned get_bitsz(GetBitContext* g, int n) { return n ? get_bits(g, n) : 0; }
static inline int get_bits_left(const GetBitContext* g) { return g->size_bits - g->index; }

struct VLCElem {
    int16_t sym;
    int16_t len;
};
struct VLC {
    int bits;
    VLCElem* table;
    int table_size, table_allocated;
};
#define VLC_INIT_USE_STATIC 1
// Canonical codes in the order given, one table of nb_bits index bits.
static inline int ff_vlc_init_from_lengths(VLC* vlc, int nb_bits, int nb_codes, const uint8_t* lens, int lens_wrap, const uint8_t* symbols,
                                           int symbols_wrap, int symbols_size, int offset, int flags, void* log) {
    vlc->bits = nb_bits;
    vlc->table_size = 1 << nb_bits;
    for (int i = 0; i < vlc->table_size; i++) vlc->table[i] = {-1, 0};
    uint32_t code = 0;
    for (int i = 0; i < nb_codes; i++) {
        const int len = lens[i * lens_wrap];
        const int sym = symbols ? symbols[i * symbols_wrap] : i;
        const uint32_t start = code >> (32 - nb_bits), n = 1u << (nb_bits - len);
        for (uint32_t k = 0; k < n; k++) vlc->table[start + k] = {(int16_t)(sym + offset), (int16_t)len};
        code += 1u << (32 - len);
    }
    return 0;
}
static inline int get_vlc2(GetBitContext* g, const VLCElem* table, int bits, int depth) {
    const VLCElem& e = table[gb_peek(g, bits)];
    g->index += e.len;
    return e.sym;
}

struct AVFloatDSPContext {
    void (*vector_fmul)(float* dst, const float* a, const float* b, int len);
    void (*vector_fmul_scalar)(float* dst, const float* src, float mul, int len);
    void (*vector_fmac_scalar)(float* dst, const float* src, float mul, int len);
    void (*vector_fmul_reverse)(float* dst, const float* a, const float* b, int len);
};
struct AVTXContext;
typedef void (*av_tx_fn)(AVTXContext* s, void* out, void* in, ptrdiff_t stride);
extern float ff_sine_64[64], ff_sine_128[128];
void ff_init_ff_sine_windows(int bits);
