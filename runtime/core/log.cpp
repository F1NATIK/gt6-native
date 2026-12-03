#include "core/common.h"

#include <chrono>
#include <cstdlib>
#include <windows.h>

int g_log_level = LOG_INFO;
static std::mutex g_log_mtx;
static FILE* g_log_file;

static const char* lvl_tag(int l) {
    switch (l) {
    case LOG_TRACE: return "T";
    case LOG_INFO: return "I";
    case LOG_WARN: return "W";
    default: return "E";
    }
}

static void vlog(int level, const char* fmt, va_list ap) {
    char buf[4096];
    vsnprintf(buf, sizeof(buf), fmt, ap);
    double t = host_time_us() / 1e6;
    std::lock_guard<std::mutex> lk(g_log_mtx);
    if (!g_log_file) {  // a restart keeps its log; GT6_LOG_FILE: another name (the shader cache builds, run side by side)
        const char* name = getenv("GT6_LOG_FILE");
        g_log_file = fopen(name && *name ? name : "gt6.log", getenv("GT6_RESPAWNS") ? "a" : "w");
    }
    fprintf(stderr, "%10.4f %s %s\n", t, lvl_tag(level), buf);
    if (g_log_file) {
        fprintf(g_log_file, "%10.4f %s %s\n", t, lvl_tag(level), buf);
        if (level >= LOG_WARN) fflush(g_log_file);
    }
}

void log_msg(int level, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(level, fmt, ap);
    va_end(ap);
}

[[noreturn]] void fatal(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(LOG_ERROR, fmt, ap);
    va_end(ap);
    {
        std::lock_guard<std::mutex> lk(g_log_mtx);
        if (g_log_file) fflush(g_log_file);
    }
    fflush(stderr);
    TerminateProcess(GetCurrentProcess(), 1);
    abort();
}

u64 host_time_us() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    static LARGE_INTEGER start = [] { LARGE_INTEGER s; QueryPerformanceCounter(&s); return s; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (u64)((now.QuadPart - start.QuadPart) * 1000000.0 / freq.QuadPart);
}

u64 ppu_timebase_freq() { return 79800000; }

u64 ppu_mftb() {
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (u64)((u128)now.QuadPart * 79800000 / (u64)freq.QuadPart);
}
