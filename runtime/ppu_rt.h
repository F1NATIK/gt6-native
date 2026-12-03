// Runtime interface for translated PPU code (generated/ppu/*.cpp).
// Guest memory is a flat 4 GB window at `m`; guest addresses are 32-bit and big-endian.
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <climits>
#include <immintrin.h>
#include <type_traits>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef float f32;
typedef double f64;
typedef unsigned __int128 u128;
typedef __int128 s128;

#define FI static inline __attribute__((always_inline))

// Vector registers are kept byte-reversed relative to guest memory, so host lane k
// holds guest element (N-1-k) with host endianness. Element-wise ops map directly.
union alignas(16) v128 {
    u8 b[16];
    s8 sb[16];
    u16 h[8];
    s16 sh[8];
    u32 w[4];
    s32 sw[4];
    u64 d[2];
    f32 f[4];
    u128 q;
    __m128i i;
    __m128 ps;
};

union fpr {
    f64 d;
    u64 u;
};

struct PPUContext {
    u64 r[32];
    fpr f[32];
    v128 v[32];
    u64 lr, ctr;
    u8 cr[32];  // one byte per CR bit, CR bit n = cr[n]
    u8 so, ov, ca, xcnt;
    u32 fpscr;
    u32 vscr_sat, vscr_nj;
    u32 vrsave;
    u32 raddr;  // lwarx/ldarx reservation
    u32 rsize;
    u64 rdata;
    void* thread;  // owning runtime thread
    u32 hpos;      // ring buffer of recently entered guest functions (crash diagnostics)
    u32 hist[64];
};
// Guest functions that call a runtime hook on entry (diagnostics and fixes), see ppu_hooks.h.
// The check is resolved at compile time, so other functions pay nothing.
void ppu_hook(PPUContext& c, u32 addr);
constexpr u32 k_ppu_hooks[] = {
    0,  // (keeps the array non-empty)
#include "ppu_hooks.h"
};
constexpr bool ppu_is_hooked(u32 a) {
    for (u32 h : k_ppu_hooks)
        if (h && h == a) return true;
    return false;
}
template <u32 A>
inline void ppu_enter(PPUContext& c) {
    c.hist[c.hpos++ & 63] = A;
    if constexpr (ppu_is_hooked(A)) ppu_hook(c, A);
}
#define PPU_ENTER(c, addr) ppu_enter<(addr)>(c)

typedef void (*ppu_fn)(PPUContext&, u8*);

struct PPUFuncEntry {
    u32 addr;
    ppu_fn fn;
};
struct PPUImport {
    const char* lib;
    u32 nid;
    u32 stub;
};
struct PPUExport {
    const char* lib;
    u32 nid;
    u32 addr;  // function descriptor (or variable) address
    u32 is_var;
};
struct PPUModuleImage {
    const char* name;
    const char* file;  // relocated image written by recomp/prx.py
    u32 base, size;
    u32 import_offset;  // first import slot index used by this module's stubs
};
struct PPUModule {
    const PPUModuleImage* image;
    const PPUFuncEntry* funcs;
    u32 func_count;
    const PPUImport* imports;
    u32 import_count;
    const PPUExport* exports;
    u32 export_count;
    u32 toc;
};
void ppu_register_module(const PPUModule* m);
struct PPUModuleRegistrar {
    explicit PPUModuleRegistrar(const PPUModule* m) { ppu_register_module(m); }
};

// longjmp: thrown after the guest longjmp restored registers; caught by the function that
// called the matching setjmp (generated code compares the 16-byte-aligned jmp_buf address).
struct PPULongJmp {
    u32 buf;
};
[[noreturn]] inline void ppu_longjmp_throw(u32 buf) { throw PPULongJmp{buf}; }

// ---- runtime services (runtime/*.cpp) ---------------------------------------
void ppu_syscall(PPUContext& c, u8* m);
void hle_call(PPUContext& c, u8* m, u32 index);
void ppu_call(PPUContext& c, u8* m, u32 addr);
ppu_fn ppu_lookup(u32 addr);
void ppu_trap(PPUContext& c, u8* m, u32 pc);
void ppu_illegal(PPUContext& c, u8* m, u32 pc, u32 word);
void ppu_bad_branch(PPUContext& c, u8* m, u32 target);
void ppu_bad_jump(PPUContext& c, u8* m, u32 pc, u32 target);
u64 ppu_mftb();
u64 ppu_mfspr(PPUContext& c, u32 spr);
void ppu_mtspr(PPUContext& c, u32 spr, u64 v);
u64 ppu_lwarx(PPUContext& c, u8* m, u32 a);
u64 ppu_ldarx(PPUContext& c, u8* m, u32 a);
void ppu_stwcx(PPUContext& c, u8* m, u32 a, u32 v);
void ppu_stdcx(PPUContext& c, u8* m, u32 a, u64 v);
void ppu_lswi(PPUContext& c, u8* m, u32 a, int rd, int n);
void ppu_stswi(PPUContext& c, u8* m, u32 a, int rs, int n);
void ppu_lswx(PPUContext& c, u8* m, u32 a, int rd);
void ppu_stswx(PPUContext& c, u8* m, u32 a, int rs);

extern const PPUFuncEntry g_ppu_funcs[];
extern const u32 g_ppu_func_count;
extern const PPUImport g_ppu_imports[];
extern const u32 g_ppu_import_count;
extern const u32 g_ppu_entry;
extern const u32 g_ppu_toc;

// ---- memory ------------------------------------------------------------------
extern bool g_st_scan;   // debug: GT6_ST_SCAN (core/hooks.cpp)
void st_scan_hit(u32 a);
FI u8 ld8(u8* m, u32 a) { return m[a]; }
FI u16 ld16(u8* m, u32 a) { u16 v; memcpy(&v, m + a, 2); return __builtin_bswap16(v); }
FI u32 ld32(u8* m, u32 a) { u32 v; memcpy(&v, m + a, 4); return __builtin_bswap32(v); }
FI u64 ld64(u8* m, u32 a) { u64 v; memcpy(&v, m + a, 8); return __builtin_bswap64(v); }
FI u16 ld16r(u8* m, u32 a) { u16 v; memcpy(&v, m + a, 2); return v; }
FI u32 ld32r(u8* m, u32 a) { u32 v; memcpy(&v, m + a, 4); return v; }
FI u64 ld64r(u8* m, u32 a) { u64 v; memcpy(&v, m + a, 8); return v; }
FI void st8(u8* m, u32 a, u8 v) { m[a] = v; }
FI void st16(u8* m, u32 a, u16 v) { v = __builtin_bswap16(v); memcpy(m + a, &v, 2); }
FI void st32(u8* m, u32 a, u32 v) {
    if (__builtin_expect(g_st_scan, 0) && v == 0x7FFFFFFFu) st_scan_hit(a);
    v = __builtin_bswap32(v);
    memcpy(m + a, &v, 4);
}
FI void st64(u8* m, u32 a, u64 v) {
    if (__builtin_expect(g_st_scan, 0) && ((u32)v == 0x7FFFFFFFu || (u32)(v >> 32) == 0x7FFFFFFFu)) st_scan_hit(a);
    v = __builtin_bswap64(v);
    memcpy(m + a, &v, 8);
}
FI void st16r(u8* m, u32 a, u16 v) { memcpy(m + a, &v, 2); }
FI void st32r(u8* m, u32 a, u32 v) { memcpy(m + a, &v, 4); }
FI void st64r(u8* m, u32 a, u64 v) { memcpy(m + a, &v, 8); }
FI f32 ldf32(u8* m, u32 a) { u32 v = ld32(m, a); f32 f; memcpy(&f, &v, 4); return f; }
FI void stf32(u8* m, u32 a, f32 f) { u32 v; memcpy(&v, &f, 4); st32(m, a, v); }
FI void ppu_dcbz(u8* m, u32 a) { memset(m + (a & ~127u), 0, 128); }
FI void ppu_fence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

// ---- integer / condition register --------------------------------------------
FI void cmps(PPUContext& c, int f, s64 a, s64 b) {
    u8* p = &c.cr[f * 4];
    p[0] = a < b; p[1] = a > b; p[2] = a == b; p[3] = c.so;
}
FI void cmpu(PPUContext& c, int f, u64 a, u64 b) {
    u8* p = &c.cr[f * 4];
    p[0] = a < b; p[1] = a > b; p[2] = a == b; p[3] = c.so;
}
FI void cr0(PPUContext& c, s64 v) { cmps(c, 0, v, 0); }
FI void cr1(PPUContext& c) {
    u32 f = c.fpscr;
    c.cr[4] = (f >> 31) & 1; c.cr[5] = (f >> 30) & 1; c.cr[6] = (f >> 29) & 1; c.cr[7] = (f >> 28) & 1;
}
FI u64 mfcr(PPUContext& c) {
    u32 v = 0;
    for (int i = 0; i < 32; i++) v |= (u32)(c.cr[i] & 1) << (31 - i);
    return v;
}
FI void mtcrf(PPUContext& c, u32 crm, u32 v) {
    for (int f = 0; f < 8; f++)
        if (crm & (0x80u >> f))
            for (int k = 0; k < 4; k++) c.cr[f * 4 + k] = (v >> (31 - (f * 4 + k))) & 1;
}
FI u64 mfxer(PPUContext& c) { return ((u64)c.so << 31) | ((u64)c.ov << 30) | ((u64)c.ca << 29) | c.xcnt; }
FI void mtxer(PPUContext& c, u64 v) { c.so = (v >> 31) & 1; c.ov = (v >> 30) & 1; c.ca = (v >> 29) & 1; c.xcnt = v & 0x7f; }
FI u64 rotl64(u64 x, u32 n) { n &= 63; return n ? (x << n) | (x >> (64 - n)) : x; }
FI u64 rotl32x(u64 x, u32 n) { u64 d = (u32)x; d |= d << 32; return rotl64(d, n); }
FI u64 cntlz32(u32 x) { return x ? __builtin_clz(x) : 32; }
FI u64 cntlz64(u64 x) { return x ? __builtin_clzll(x) : 64; }
FI u64 divdu(u64 a, u64 b) { return b ? a / b : 0; }
FI u64 divwu(u64 a, u64 b) { u32 x = (u32)a, y = (u32)b; return y ? x / y : 0; }
FI u64 divd(u64 a, u64 b) {
    s64 x = (s64)a, y = (s64)b;
    if (!y || (x == INT64_MIN && y == -1)) return 0;
    return (u64)(x / y);
}
FI u64 divw(u64 a, u64 b) {
    s32 x = (s32)a, y = (s32)b;
    if (!y || (x == INT32_MIN && y == -1)) return 0;
    return (u64)(u32)(x / y);
}
FI u64 sraw(PPUContext& c, u64 rs, u32 n) {
    s32 v = (s32)rs;
    if (n & 32) { c.ca = v < 0; return (u64)(s64)(v < 0 ? -1 : 0); }
    c.ca = v < 0 && n && ((u32)v & ((1u << n) - 1));
    return (u64)((s64)v >> n);
}
FI u64 srad(PPUContext& c, u64 rs, u32 n) {
    s64 v = (s64)rs;
    if (n & 64) { c.ca = v < 0; return (u64)(v < 0 ? -1 : 0); }
    c.ca = v < 0 && n && ((u64)v & ((1ULL << n) - 1));
    return (u64)(v >> n);
}

// ---- floating point ----------------------------------------------------------
FI void fcmp(PPUContext& c, int f, f64 a, f64 b) {
    u8* p = &c.cr[f * 4];
    bool un = a != a || b != b;
    p[0] = a < b; p[1] = a > b; p[2] = a == b; p[3] = un;
    c.fpscr = (c.fpscr & ~0xF000u) | ((u32)p[0] << 15) | ((u32)p[1] << 14) | ((u32)p[2] << 13) | ((u32)un << 12);
}
FI s32 fctiwz(f64 x) {
    if (x != x) return INT32_MIN;
    if (x >= 2147483647.0) return INT32_MAX;
    if (x <= -2147483648.0) return INT32_MIN;
    return (s32)x;
}
FI s32 fctiw(f64 x) { return fctiwz(nearbyint(x)); }
FI s64 fctidz(f64 x) {
    if (x != x) return INT64_MIN;
    if (x >= 9223372036854775807.0) return INT64_MAX;
    if (x <= -9223372036854775808.0) return INT64_MIN;
    return (s64)x;
}
FI s64 fctid(f64 x) { return fctidz(nearbyint(x)); }
FI void mtfsf(PPUContext& c, u32 fm, u32 v) {
    for (int i = 0; i < 8; i++)
        if (fm & (0x80u >> i)) {
            u32 msk = 0xF0000000u >> (i * 4);
            c.fpscr = (c.fpscr & ~msk) | (v & msk);
        }
}
FI void mtfsfi(PPUContext& c, u32 f, u32 imm) {
    u32 sh = 28 - f * 4;
    c.fpscr = (c.fpscr & ~(0xFu << sh)) | (imm << sh);
}
FI void mcrfs(PPUContext& c, u32 fd, u32 fs) {
    u32 v = (c.fpscr >> (28 - fs * 4)) & 15;
    for (int k = 0; k < 4; k++) c.cr[fd * 4 + k] = (v >> (3 - k)) & 1;
}

#include "ppu_vmx.h"
