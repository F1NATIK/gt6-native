// Shared runtime definitions: guest memory access, logging, LV2 error codes.
#pragma once
#include "ppu_rt.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

extern u8* g_mem;

enum LogLevel { LOG_TRACE = 0, LOG_INFO = 1, LOG_WARN = 2, LOG_ERROR = 3 };
extern int g_log_level;
void log_msg(int level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
[[noreturn]] void fatal(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
#define LOGT(...) do { if (g_log_level <= LOG_TRACE) log_msg(LOG_TRACE, __VA_ARGS__); } while (0)
#define LOGI(...) log_msg(LOG_INFO, __VA_ARGS__)
#define LOGW(...) log_msg(LOG_WARN, __VA_ARGS__)
#define LOGE(...) log_msg(LOG_ERROR, __VA_ARGS__)

// ---- guest memory helpers for runtime code -----------------------------------
inline u8* vm_ptr(u32 a) { return g_mem + a; }
inline u8 vm_r8(u32 a) { return ld8(g_mem, a); }
inline u16 vm_r16(u32 a) { return ld16(g_mem, a); }
inline u32 vm_r32(u32 a) { return ld32(g_mem, a); }
inline u64 vm_r64(u32 a) { return ld64(g_mem, a); }
inline void vm_w8(u32 a, u8 v) { st8(g_mem, a, v); }
inline void vm_w16(u32 a, u16 v) { st16(g_mem, a, v); }
inline void vm_w32(u32 a, u32 v) { st32(g_mem, a, v); }
inline void vm_w64(u32 a, u64 v) { st64(g_mem, a, v); }
inline std::string vm_str(u32 a, size_t max = 4096) {
    if (!a) return std::string();
    const char* p = (const char*)(g_mem + a);
    size_t n = strnlen(p, max);
    return std::string(p, n);
}
inline void vm_wstr(u32 a, const std::string& s, size_t max = SIZE_MAX) {
    size_t n = s.size() < max ? s.size() : max - 1;
    memcpy(g_mem + a, s.data(), n);
    g_mem[a + n] = 0;
}

// ---- LV2 / cell error codes ----------------------------------------------------
enum : u32 {
    CELL_OK = 0,
    CELL_EAGAIN = 0x80010001,
    CELL_EINVAL = 0x80010002,
    CELL_ENOSYS = 0x80010003,
    CELL_ENOMEM = 0x80010004,
    CELL_ESRCH = 0x80010005,
    CELL_ENOENT = 0x80010006,
    CELL_ENOEXEC = 0x80010007,
    CELL_EDEADLK = 0x80010008,
    CELL_EPERM = 0x80010009,
    CELL_EBUSY = 0x8001000A,
    CELL_ETIMEDOUT = 0x8001000B,
    CELL_EABORT = 0x8001000C,
    CELL_EFAULT = 0x8001000D,
    CELL_ESTAT = 0x8001000F,
    CELL_EALIGN = 0x80010010,
    CELL_EKRESOURCE = 0x80010011,
    CELL_EISDIR = 0x80010012,
    CELL_ECANCELED = 0x80010013,
    CELL_EEXIST = 0x80010014,
    CELL_EISCONN = 0x80010015,
    CELL_ENOTCONN = 0x80010016,
    CELL_EBADF = 0x8001002A,
    CELL_EIO = 0x8001002B,
    CELL_EMFILE = 0x8001002C,
    CELL_ENOTDIR = 0x8001002E,
    CELL_ENOTEMPTY = 0x80010036,
    CELL_ENOTSUP = 0x80010037,
    CELL_ENOSPC = 0x80010023,
    CELL_EROFS = 0x80010026,
    CELL_ENAMETOOLONG = 0x80010034,
};

// Return a 32-bit status in r3 the way the PPU ABI does (sign-extended).
#define RET(v) do { c.r[3] = (u64)(s64)(s32)(u32)(v); return; } while (0)
#define ARG(n) (c.r[3 + (n)])
#define ARG32(n) ((u32)c.r[3 + (n)])

u64 host_time_us();   // monotonic microseconds
// Name the calling host thread for the sampling profiler (GT6_PROFILE).
void profile_register_thread(const char* name);
u64 ppu_timebase_freq();
