// GT6 native runtime entry point.
#include <windows.h>
#include <dbghelp.h>

#include "core/hle.h"
#include "core/loader.h"
#include "core/memory.h"
#include "core/camera_view.h"
#include "core/cheats.h"
#include "core/freelook.h"
#include "core/fuelmap.h"
#include "core/hud.h"
#include "core/phone.h"
#include "core/live_settings.h"
void opponents_init();  // core/opponents.cpp
#include "core/ppu_thread.h"
#include "core/settings.h"
#include "core/triple.h"
#include "lv2/vfs.h"
#include "rsx/renderer.h"
#include "rsx/rsx.h"
#include "rsx/vk/vk_backend.h"
#include "spu/spu.h"

#include <algorithm>
#include <map>
#include <thread>

bool lv2_handle_page_fault(u32 addr, bool write);

static const u64 g_start_ms = GetTickCount64();

// Name of the host function at `addr` (translated functions are named f_<guest address>).
static std::string host_symbol(u64 addr) {
    static bool inited = false;
    HANDLE proc = GetCurrentProcess();
    if (!inited) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(proc, nullptr, TRUE);
        inited = true;
    }
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO* si = (SYMBOL_INFO*)buf;
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(proc, addr, &disp, si)) {
        std::string s = std::string(si->Name) + "+" + std::to_string(disp);
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD ldisp = 0;
        if (SymGetLineFromAddr64(proc, addr, &ldisp, &line))
            s += std::string(" (") + line.FileName + ":" + std::to_string(line.LineNumber) + ")";
        return s;
    }
    // fall back to the translated-function tables: nearest host entry point below addr
    u64 best = 0;
    u32 guest = 0;
    auto scan = [&](const PPUFuncEntry* f, u32 n) {
        for (u32 i = 0; i < n; i++) {
            u64 h = (u64)(uintptr_t)f[i].fn;
            if (h <= addr && h > best) {
                best = h;
                guest = f[i].addr;
            }
        }
    };
    scan(g_ppu_funcs, g_ppu_func_count);
    for (const PPUModule* m : ppu_modules()) scan(m->funcs, m->func_count);
    if (!best || addr - best > 0x100000) return "?";
    char b[64];
    snprintf(b, sizeof(b), "f_%08x+0x%llx", guest, (unsigned long long)(addr - best));
    return b;
}

// Debug write watch (--watch <addr>[:<len>]): the guest page holding the range is made read-only;
// each write to it traps, is single-stepped with the page writable, then the page is re-protected.
// Writes that touch the range are logged with the writer and the old/new value.
static u32 g_watch_page, g_watch_lo, g_watch_hi;
static thread_local bool t_watch_step, t_watch_hit;
static thread_local u32 t_watch_addr, t_watch_old;

static void watch_protect(bool on) {
    DWORD old;
    VirtualProtect(g_mem + g_watch_page, 0x1000, on ? PAGE_READONLY : PAGE_READWRITE, &old);
}

// Debug: start watching writes to [lo, lo + len) from now on (one watch per run; GT6_GET_SCAN_WATCH
// arms it on the first block an SPU reads with the scanned pattern).
void debug_watch_arm(u32 lo, u32 len) {
    if (g_watch_page) return;
    g_watch_lo = lo;
    g_watch_hi = lo + len;
    g_watch_page = lo & ~0xFFFu;
    watch_protect(true);
    LOGI("watch armed on %08x-%08x", g_watch_lo, g_watch_hi);
}

static void watch_log_writer(u32 ga, u64 rip) {
    PPUThread* t = ppu_current();
    spu::Thread* s = spu::current();
    if (t) {
        const PPUContext& c = t->ctx;
        LOGI("watch: %08x = %08x written by PPU '%s' lr %08x, recent%s%08x %08x %08x %08x, host %s", ga,
             vm_r32(ga & ~3u), t->name.c_str(), (u32)c.lr, " ", c.hist[(c.hpos - 4) & 63], c.hist[(c.hpos - 3) & 63],
             c.hist[(c.hpos - 2) & 63], c.hist[(c.hpos - 1) & 63], host_symbol(rip).c_str());
    } else if (s) {
        LOGI("watch: %08x = %08x written by SPU '%s' pc %05x, host %s", ga, vm_r32(ga & ~3u), s->name.c_str(), s->pc,
             host_symbol(rip).c_str());
    } else {
        LOGI("watch: %08x = %08x written by host thread %lu, host %s", ga, vm_r32(ga & ~3u), GetCurrentThreadId(),
             host_symbol(rip).c_str());
    }
}

// "module+offset" for a host code address (for code outside GT6.exe), else the symbol.
static std::string host_location(u64 addr) {
    HMODULE mod = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)(uintptr_t)addr, &mod)) {
        if (mod == GetModuleHandleA(nullptr)) return host_symbol(addr);
        GetModuleFileNameA(mod, path, sizeof(path));
    }
    const char* name = strrchr(path, '\\') ? strrchr(path, '\\') + 1 : path;
    char b[MAX_PATH + 32];
    snprintf(b, sizeof(b), "%s+0x%llx", name, (unsigned long long)(addr - (u64)(uintptr_t)mod));
    return b;
}

// Host call stack of an exception context.
static void log_host_stack(const CONTEXT* ctx) {
    CONTEXT c = *ctx;
    STACKFRAME64 f{};
    f.AddrPC.Offset = c.Rip;
    f.AddrPC.Mode = AddrModeFlat;
    f.AddrFrame.Offset = c.Rbp;
    f.AddrFrame.Mode = AddrModeFlat;
    f.AddrStack.Offset = c.Rsp;
    f.AddrStack.Mode = AddrModeFlat;
    host_symbol(0);  // makes sure the symbol handler is initialised
    for (int i = 0; i < 20; i++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &f, &c, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr) ||
            !f.AddrPC.Offset)
            break;
        LOGE("  host #%d %s", i, host_location(f.AddrPC.Offset).c_str());
    }
}

// Host threads that are neither PPU nor SPU threads but worth profiling (RSX FIFO, display, ...).
static std::mutex g_named_mtx;
static std::vector<std::pair<std::string, void*>> g_named_threads;
void profile_register_thread(const char* name) {
    HANDLE h = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS);
    std::lock_guard<std::mutex> lk(g_named_mtx);
    g_named_threads.push_back({name, h});
}

static bool is_wait(const std::string& s) {
    static const char* const k[] = {"condvar", "wait", "Wait", "sleep", "Sleep", "SwitchToThread", "yield"};
    for (const char* w : k)
        if (s.find(w) != std::string::npos) return true;
    return false;
}

// Sampling profile of host threads (GT6_PROFILE=<run seconds>): per thread, how much of its time is
// spent outside waits and in which functions (a sample in a system DLL is named with its first
// GT6.exe caller). Threads sharing a name are counted together.
static void profile_threads(DWORD ms) {
    std::map<std::string, std::map<std::string, int>> hits;  // thread -> where -> samples
    host_symbol(0);
    for (DWORD t0 = GetTickCount(); GetTickCount() - t0 < ms;) {
        std::vector<std::pair<std::string, void*>> list = ppu_host_threads();
        int k = 0;
        for (void* h : spu::host_threads()) list.push_back({"SPU" + std::to_string(k++), h});
        {
            std::lock_guard<std::mutex> lk(g_named_mtx);
            list.insert(list.end(), g_named_threads.begin(), g_named_threads.end());
        }
        for (auto& th : list) {
            void* h = th.second;
            if (SuspendThread((HANDLE)h) == (DWORD)-1) continue;
            CONTEXT c{};
            c.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext((HANDLE)h, &c)) {
                auto name = [](u64 a) {
                    std::string s = host_location(a);
                    size_t paren = s.find(" (");  // source location
                    if (paren != std::string::npos) s.resize(paren);
                    size_t plus = s.rfind('+');
                    if (plus != std::string::npos) s.resize(plus);
                    return s;
                };
                std::string s = name(c.Rip);
                HMODULE mod = nullptr;
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   (LPCSTR)(uintptr_t)c.Rip, &mod);
                if (mod != GetModuleHandleA(nullptr)) {  // in a system DLL: name our caller too
                    STACKFRAME64 f{};
                    f.AddrPC.Offset = c.Rip;
                    f.AddrPC.Mode = AddrModeFlat;
                    f.AddrFrame.Offset = c.Rbp;
                    f.AddrFrame.Mode = AddrModeFlat;
                    f.AddrStack.Offset = c.Rsp;
                    f.AddrStack.Mode = AddrModeFlat;
                    CONTEXT wc = c;
                    for (int i = 0; i < 16; i++) {
                        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), (HANDLE)h, &f, &wc, nullptr,
                                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr))
                            break;
                        HMODULE m2 = nullptr;
                        GetModuleHandleExA(
                            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)(uintptr_t)f.AddrPC.Offset, &m2);
                        if (m2 == GetModuleHandleA(nullptr)) {
                            std::string caller = name(f.AddrPC.Offset);
                            s += " <- " + caller;
                            // lock wrappers say little: name who took the lock too
                            if (caller.find("mutex") == std::string::npos && caller.find("lock") == std::string::npos) break;
                        }
                    }
                }
                hits[th.first][s]++;
            }
            ResumeThread((HANDLE)h);
        }
        Sleep(1);
    }
    struct Row {
        std::string name;
        int total, busy;
    };
    std::vector<Row> rows;
    for (auto& kv : hits) {
        Row r{kv.first, 0, 0};
        for (auto& e : kv.second) {
            r.total += e.second;
            if (!is_wait(e.first)) r.busy += e.second;
        }
        rows.push_back(r);
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.busy > b.busy; });
    LOGI("profile over %lu ms, busiest threads first (busy = not in a wait):", ms);
    for (size_t i = 0; i < rows.size() && i < 16; i++) {
        const Row& r = rows[i];
        std::vector<std::pair<int, std::string>> v;
        for (auto& e : hits[r.name])
            if (!is_wait(e.first)) v.push_back({e.second, e.first});
        std::sort(v.rbegin(), v.rend());
        std::string top;
        static const size_t n_top = getenv("GT6_PROFILE_TOP") ? (size_t)atoi(getenv("GT6_PROFILE_TOP")) : 5;
        for (size_t j = 0; j < v.size() && j < n_top; j++) {
            char b[16];
            snprintf(b, sizeof(b), " %.0f%% ", 100.0 * v[j].first / r.total);
            top += b + v[j].second.substr(0, 70) + ";";
        }
        LOGI("  %-22s busy %3.0f%% (%d samples):%s", r.name.c_str(), 100.0 * r.busy / std::max(1, r.total), r.total,
             top.c_str());
    }
}

// Exceptions nobody handled (access violations in other modules are left to their own handlers first).
static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) {
    auto* er = ep->ExceptionRecord;
    PPUThread* t = ppu_current();
    LOGE("unhandled exception %08lx at %s (address %llx, thread %s)", er->ExceptionCode,
         host_location(ep->ContextRecord->Rip).c_str(),
         (unsigned long long)(er->NumberParameters > 1 ? er->ExceptionInformation[1] : 0), t ? t->name.c_str() : "?");
    log_host_stack(ep->ContextRecord);
    if (t) LOGE("  guest lr %08x, recent %08x %08x %08x %08x", (u32)t->ctx.lr, t->ctx.hist[(t->ctx.hpos - 4) & 63],
                t->ctx.hist[(t->ctx.hpos - 3) & 63], t->ctx.hist[(t->ctx.hpos - 2) & 63],
                t->ctx.hist[(t->ctx.hpos - 1) & 63]);
    fatal("crash");
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI crash_handler(EXCEPTION_POINTERS* ep) {
    auto* er = ep->ExceptionRecord;
    if (er->ExceptionCode == 0xE06D7363) return EXCEPTION_CONTINUE_SEARCH;  // C++ exception (thread exit)
    if (er->ExceptionCode == EXCEPTION_SINGLE_STEP && t_watch_step) {
        t_watch_step = false;
        u32 nv = vm_r32(t_watch_addr & ~3u);
        if (t_watch_hit) LOGI("watch:   %08x -> %08x (was %08x)", t_watch_addr & ~3u, nv, t_watch_old);
        watch_protect(true);
        ep->ContextRecord->EFlags &= ~0x100u;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        u64 addr = er->ExceptionInformation[1];
        u64 rip = ep->ContextRecord->Rip;
        PPUThread* t = ppu_current();
        if (g_watch_page && er->ExceptionInformation[0] == 1 && addr >= (u64)g_mem + g_watch_page &&
            addr < (u64)g_mem + g_watch_page + 0x1000) {
            u32 ga = (u32)(addr - (u64)g_mem);
            bool hit = ga + 16 > g_watch_lo && ga < g_watch_hi;  // stores are at most 16 bytes wide
            if (hit) watch_log_writer(ga, rip);
            t_watch_addr = hit ? std::max(ga, g_watch_lo) : ga;
            t_watch_old = vm_r32(t_watch_addr & ~3u);
            t_watch_hit = hit;
            t_watch_step = true;
            watch_protect(false);
            ep->ContextRecord->EFlags |= 0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (g_mem && addr >= (u64)g_mem && addr < (u64)g_mem + 0x100000000ULL + 0x100000) {  // (--hdr-calibrate has no guest memory)
            if (lv2_handle_page_fault((u32)(addr - (u64)g_mem), er->ExceptionInformation[0] != 0))
                return EXCEPTION_CONTINUE_EXECUTION;
            LOGE("guest memory fault: %s %08x (thread %s, host rip %llx, lr %08x)",
                 er->ExceptionInformation[0] ? "write" : "read", (u32)(addr - (u64)g_mem),
                 t ? t->name.c_str() : "?", (unsigned long long)rip, t ? (u32)t->ctx.lr : 0);
            LOGE("  host function: %s", host_symbol(rip).c_str());
            if (t) {
                PPUContext* fc = t->fiber_ctx.load();
                const PPUContext& c = fc ? *fc : t->ctx;
                for (int i = 0; i < 32; i += 8)
                    LOGE("  r%-2d %08llx %08llx %08llx %08llx %08llx %08llx %08llx %08llx", i,
                         (unsigned long long)c.r[i], (unsigned long long)c.r[i + 1], (unsigned long long)c.r[i + 2],
                         (unsigned long long)c.r[i + 3], (unsigned long long)c.r[i + 4], (unsigned long long)c.r[i + 5],
                         (unsigned long long)c.r[i + 6], (unsigned long long)c.r[i + 7]);
                LOGE("  lr=%08x ctr=%08x cr=%08x", (u32)c.lr, (u32)c.ctr, (u32)mfcr(const_cast<PPUContext&>(c)));
                std::string h;
                for (int i = 24; i >= 1; i--) {
                    char b[16];
                    snprintf(b, sizeof(b), " %08x", c.hist[(c.hpos - i) & 63]);
                    h += b;
                }
                LOGE("  recent functions (oldest first):%s", h.c_str());
                // walk the guest back chain: saved LR is at 16(frame)
                u32 sp = (u32)c.r[1];
                for (int i = 0; i < 12 && sp >= 0xD0000000 && sp < 0xE0000000; i++) {
                    u32 next = (u32)vm_r64(sp);
                    if (next <= sp || next >= 0xE0000000) break;
                    LOGE("  frame %08x lr %08x", next, (u32)vm_r64(next + 16));
                    sp = next;
                }
            }
        } else {
            // in another module (system DLL, GPU driver): it may handle this itself
            HMODULE mod = nullptr;
            GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)(uintptr_t)rip, &mod);
            if (mod != GetModuleHandleA(nullptr)) {
                static int logged;
                if (logged++ < 10)
                    LOGW("access violation at %llx in %s (thread %s), left to its handlers", (unsigned long long)addr,
                         host_location(rip).c_str(), t ? t->name.c_str() : "?");
                return EXCEPTION_CONTINUE_SEARCH;
            }
            LOGE("host access violation at %llx (rip %llx, thread %s)", (unsigned long long)addr,
                 (unsigned long long)rip, t ? t->name.c_str() : "?");
            log_host_stack(ep->ContextRecord);
        }
        fatal("crash");
    }
    if (er->ExceptionCode == EXCEPTION_STACK_OVERFLOW) fatal("host stack overflow");
    return EXCEPTION_CONTINUE_SEARCH;
}

static std::string arg_or(int argc, char** argv, const char* key, const char* def) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], key)) return argv[i + 1];
    return def;
}

void shader_precompile_run(const std::string& config);
void shader_precompile_one(const std::string& dir, unsigned threads, unsigned slice, unsigned slices);
void vk_hdr_setup_run(const std::string& config);
int main(int argc, char** argv) {
    timeBeginPeriod(1);
    {  // On a laptop or other hybrid CPU: no power-saving throttling of this process when Windows thinks it can be slowed
        struct Throttle { ULONG version, control, state; } off{1, 1, 0};  // PROCESS_POWER_THROTTLING_STATE: execution speed, not throttled
        using SetInfo = BOOL(WINAPI*)(HANDLE, int, void*, DWORD);
        if (const SetInfo set = (SetInfo)(void*)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation")) {
            set(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &off, sizeof(off));
        }
    }
    AddVectoredExceptionHandler(0, crash_handler);
    SetUnhandledExceptionFilter(unhandled_filter);
    // launcher settings (--config <gt6-launcher.ini>, passed by GT6 Launcher.exe); without it every
    // setting keeps its default, so plain test runs are unaffected by what the player picked
    std::string config = arg_or(argc, argv, "--config", "");
    bool have_config = !config.empty() && settings_load(config);
    g_log_level = g_settings.log_level;
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--trace")) g_log_level = LOG_TRACE;
    // command line first, then the launcher's setting, then the built-in default
    auto path = [&](const char* key, const std::string& set, const char* def) {
        return arg_or(argc, argv, key, set.empty() ? def : set.c_str());
    };

    // The project folder is the one holding build\GT6.exe, so copies of it keep to their own files
    // (save data, the game's disk cache) when several run at once.
    std::string root = "C:\\GT6 RECOMP";
    {
        wchar_t wexe[MAX_PATH];
        DWORD wn = GetModuleFileNameW(nullptr, wexe, MAX_PATH);
        char exe[MAX_PATH * 3];  // host paths are UTF-8 in the vfs
        int n = wn < MAX_PATH ? WideCharToMultiByte(CP_UTF8, 0, wexe, (int)wn, exe, sizeof(exe), nullptr, nullptr) : 0;
        std::string p(exe, n);
        size_t cut = p.rfind("\\build\\");
        if (cut != std::string::npos) root = p.substr(0, cut);
    }
    std::string elf = path("--elf", g_settings.elf, (root + "\\work\\self\\EMAIN-1.22.elf").c_str());
    vfs::Config fs;
    fs.iso = path("--iso", g_settings.iso,
                  "");
    fs.hdd0_read = path("--hdd0-read", g_settings.hdd0_read, "none");
    if (fs.hdd0_read == "none") fs.hdd0_read.clear();  // no read-only tree: everything comes from hdd0
    fs.hdd0_write = path("--hdd0", g_settings.hdd0, (root + "\\run\\dev_hdd0").c_str());
    fs.flash = path("--flash", g_settings.flash, "");
    if (g_settings.video_mode == 1) {  // 1080p output (experimental)
        rsx::g_gcm.resolution_id = 1;
        rsx::g_gcm.width = 1920;
        rsx::g_gcm.height = 1080;
    }
    {  // internal resolution: command line first, then the environment, then the launcher's setting
        float scale = g_settings.res_scale;
        int height = g_settings.res_height;
        if (const char* e = getenv("GT6_RES_SCALE")) scale = (float)atof(e), height = 0;
        if (const char* e = getenv("GT6_RES_HEIGHT")) height = atoi(e);
        std::string a = arg_or(argc, argv, "--res-scale", "");
        if (!a.empty()) scale = (float)atof(a.c_str()), height = 0;
        a = arg_or(argc, argv, "--res-height", "");
        if (!a.empty()) height = atoi(a.c_str());
        // GT6 draws 720p whatever the output: offered 1080p (video_mode 1) it still configures resolution 2
        if (height > 0) scale = (float)height / 720.0f;
        {  // Supersampling (anti_aliasing 15 / 20): the window's own height times 1.5 or 2, in place of res_height; the present
            // pass brings it down to the window (see rsx/aa.h)
            const char* e = getenv("GT6_AA");
            const int aa = e ? atoi(e) : g_settings.anti_aliasing;
            if (aa == 15 || aa == 20) {
                void present_monitor_size(int n, int* w, int* h);  // rsx/present_gdi.cpp
                int ww = g_settings.window_width, wh = g_settings.window_height;
                if (g_settings.window_mode == 1) present_monitor_size(g_settings.monitor, &ww, &wh);
                if (wh > 0) scale = (float)wh * (aa == 15 ? 1.5f : 2.0f) / 720.0f;
            }
        }
        // A wide screen: the game's 1280 columns have to hold the wider picture (see core/camera_view.cpp).
        const float wide = camera_view_wide_aspect();
        // Panorama across three screens (core/triple.cpp): its rows are the 3D view's height; up to 8 times, as the
        // middle third of the game's rows holds the picture at 48:9 (7680x4320 targets for 1440 rows)
        const bool panorama = triple_panorama();
        if (panorama || triple_true()) scale = (float)triple_rows() / 720.0f;  // (true triple: each screen's view at its rows)
        if (wide > 16.0f / 9.0f) scale = std::max(scale, (scale > 1.0f ? scale * 720.0f : 720.0f) * wide / 1280.0f);
        g_settings.hud_edges = g_settings.hud_position == 1 && wide > 16.0f / 9.0f;
        if (g_settings.hud_edges) LOGI("settings: HUD at the screen edges");
        const float most = panorama ? 8.0f : 4.0f;
        g_settings.res_scale = scale < 1.0f ? 1.0f : scale > most ? most : scale;
        if (const char* e = getenv("GT6_MIRROR_RES")) g_settings.mirror_res = atoi(e);
        if (const char* e = getenv("GT6_GLARE_RES")) g_settings.glare_res = atoi(e);
        if (const char* e = getenv("GT6_SHADOW_RES")) g_settings.shadow_res = atoi(e);
        auto limit = [](float v) { return v < 1.0f ? 1.0f : v > 4.0f ? 4.0f : v; };
        const int mirror = g_settings.mirror_res;
        g_settings.mirror_scale = limit(mirror == 1 ? g_settings.res_scale : (float)mirror);
        g_settings.glare_scale = limit((float)g_settings.glare_res);
        g_settings.shadow_scale = limit(g_settings.shadow_res / 1024.0f);
        g_settings.res_custom = g_settings.res_scale != 1.0f || g_settings.mirror_scale != 1.0f ||
                                g_settings.glare_scale != 1.0f || g_settings.shadow_scale != 1.0f;
    }
    fs.hdd1 = root + "\\run\\dev_hdd1";
    fs.usb = root + "\\run\\dev_usb000";

    LOGI("GT6 native runtime starting");
    if (const char* st = getenv("GT6_VK_SHADER_TEST")) {  // no game: see vk_shaders.cpp
        vk_shader_test(st);
        ExitProcess(0);
    }
    if (have_config) settings_log(config);
    else if (!config.empty()) LOGW("cannot read %s: default settings", config.c_str());
    if (g_settings.res_custom)
        LOGI("settings: internal resolution x%g, mirror x%g, glare x%g, shadows x%g", g_settings.res_scale, g_settings.mirror_scale,
             g_settings.glare_scale, g_settings.shadow_scale);
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--hdr-calibrate")) vk_hdr_setup_run(config);  // no game: see rsx/vk/vk_hdr_setup.cpp
    if (!vm::init()) fatal("cannot reserve guest address space");
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--precompile")) {  // no game: see rsx/shader_precompile.cpp
            shader_precompile_run(config);
            ExitProcess(0);
        } else if (!strcmp(argv[i], "--precompile-one") && i + 1 < argc) {  // (one cache folder, started by --precompile)
            unsigned slice = 0, slices = 1;
            for (int j = 1; j + 2 < argc; j++)
                if (!strcmp(argv[j], "--precompile-slice")) slice = (unsigned)atoi(argv[j + 1]), slices = (unsigned)atoi(argv[j + 2]);
            shader_precompile_one(argv[i + 1], (unsigned)atoi(arg_or(argc, argv, "--precompile-threads", "4").c_str()), slice, slices);
            ExitProcess(0);
        }
    ppu_init_lookup();
    if (!load_elf(elf)) fatal("cannot load %s", elf.c_str());
    if (!load_modules(path("--modules", g_settings.modules, (root + "\\work\\firmware").c_str()))) fatal("module load failed");
    hle_init();
    freelook_init();
    camera_view_init();
    phone_start();  // (before hud_init: the HUD's race hooks are also the phone's readings)
    hud_init();
    opponents_init();
    fuelmap_init();  // engine / fuel map (chains the RTA widget after the HUD and opponents)
    if (!vfs::init(fs)) fatal("file system init failed");
    std::string watch = arg_or(argc, argv, "--watch", "");
    if (!watch.empty()) {
        g_watch_lo = (u32)strtoul(watch.c_str(), nullptr, 16);
        size_t colon = watch.find(':');
        g_watch_hi = g_watch_lo + (colon == std::string::npos ? 4 : (u32)strtoul(watch.c_str() + colon + 1, nullptr, 16));
        g_watch_page = g_watch_lo & ~0xFFFu;
        LOGI("watching writes to %08x-%08x", g_watch_lo, g_watch_hi);
        std::thread([] {  // arm once the page is committed
            MEMORY_BASIC_INFORMATION mi{};
            while (!VirtualQuery(g_mem + g_watch_page, &mi, sizeof(mi)) || mi.State != MEM_COMMIT) Sleep(1);
            watch_protect(true);
            LOGI("watch armed");
        }).detach();
    }
    // The launcher's options that can also change while the game runs (spectators, tyre smoke and marks, 60 fps replays,
    // shadow distance, smoke duration, wheel blur, ...): applied here once, then again whenever the ini changes or the
    // in-game settings panel changes one (see core/live_settings.cpp). The environment overrides only count at the start.
    if (const char* e = getenv("GT6_TYRE_SMOKE")) g_settings.tyre_smoke = atoi(e);
    if (const char* e = getenv("GT6_SKID_MARKS")) g_settings.skid_marks = atoi(e);
    if (const char* e = getenv("GT6_REPLAY_60FPS")) g_settings.replay_60fps = atoi(e) != 0;
    if (const char* e = getenv("GT6_SHADOW_DISTANCE")) g_settings.shadow_distance = atoi(e);
    if (const char* e = getenv("GT6_SMOKE_DURATION")) g_settings.smoke_duration = atoi(e);
    if (const char* e = getenv("GT6_WHEEL_BLUR")) g_settings.wheel_blur = atoi(e) != 0;
    live_settings_startup(have_config ? config : std::string());
    cheats_start(fs.hdd0_write);
    {
        void local_server_start();  // hle/local_server.cpp
        local_server_start();
    }
    start_main_thread("/dev_hdd0/game/BCES01893/USRDIR/EMAIN.SELF");
    // periodic state dump (what every guest thread is doing) to diagnose stalls; GT6_STATUS=<seconds>
    // (the full dump stalls the game for a moment, so without GT6_STATUS only a one-line frame rate
    // report is written: every GT6_FPS seconds, default 20)
    std::thread([] {
        const char* st = getenv("GT6_STATUS");
        const char* fps = getenv("GT6_FPS");
        DWORD interval = st && atoi(st) > 0 ? (DWORD)atoi(st) * 1000 : fps && atoi(fps) > 0 ? (DWORD)atoi(fps) * 1000 : 20000;
        u64 last_flips = 0, last_vblank = 0;
        for (;;) {
            Sleep(interval);
            if (!st) {
                u64 f = rsx::g_gcm.flips.load(), v = rsx::g_gcm.vblank_count.load();
                LOGI("---- %.1f fps (%llu flips in %llu vblanks; SPU extended-range float lanes %llu)",
                     (f - last_flips) * 1000.0 / interval, (unsigned long long)(f - last_flips),
                     (unsigned long long)(v - last_vblank), (unsigned long long)spu::g_xf_slow);
                spu::g_xf_slow = 0;
                spu::xf_sample_report();
                // a 10 s interval without a flip: what everything is waiting for (twice at most)
                static int frozen_dumps;
                if (f == last_flips && f > 0 && frozen_dumps++ < 2) {
                    rsx::debug_dump_trace();
                    ppu_dump_threads();
                    spu::dump_threads();
                }
                static const bool spustats = getenv("GT6_FPS_SPUSTATS") != nullptr;
                if (spustats) spu::fps_stats();
                static const char* bp = getenv("GT6_SPU_BLOCKPROF");
                if (bp && GetTickCount64() - g_start_ms >= (u64)(atof(bp) * 1000)) spu::blockprof_report();
                last_flips = f;
                last_vblank = v;
                rsx::debug_flip_gaps();
                // GT6_FPS_DRAWSTATS=1: the renderer's draw-path timing and FIFO waits with every line
                static const bool drawstats = getenv("GT6_FPS_DRAWSTATS") != nullptr;
                if (drawstats) {
                    renderer_debug_stats();
                    rsx::debug_acquire_stats();
                }
                continue;
            }
            LOGI("---- status: RSX put %08x get %08x ref %08x, vblank %llu, flips %llu, methods %llu, draws %llu",
                 vm_r32(rsx::CTRL_ADDR), vm_r32(rsx::CTRL_ADDR + 4), vm_r32(rsx::CTRL_ADDR + 8),
                 (unsigned long long)rsx::g_gcm.vblank_count.load(), (unsigned long long)rsx::g_gcm.flips.load(),
                 (unsigned long long)rsx::g_gcm.methods.load(), (unsigned long long)rsx::g_gcm.draws.load());
            // a FIFO that has work but made no progress since the last dump: show where it is
            static u32 last_get = ~0u;
            u32 put = vm_r32(rsx::CTRL_ADDR), get = vm_r32(rsx::CTRL_ADDR + 4);
            if (put != get && get == last_get) rsx::debug_dump_trace();
            last_get = get;
            renderer_debug_stats();
            rsx::debug_acquire_stats();
            static const char* prof = getenv("GT6_PROFILE");
            static bool profiled;
            if (prof && !profiled && GetTickCount64() - g_start_ms >= (u64)(atof(prof) * 1000)) {
                profiled = true;
                profile_threads(3000);
            }
            ppu_dump_threads();
            spu::dump_threads();
            // GT6_PEEK=addr[:len],*ptr[+off][:len],...: hex dumps of guest memory ("*" follows a pointer)
            if (const char* peek = getenv("GT6_PEEK")) {
                std::string spec = peek;
                size_t p = 0;
                while (p < spec.size()) {
                    size_t q = spec.find(',', p);
                    std::string item = spec.substr(p, q == std::string::npos ? std::string::npos : q - p);
                    p = q == std::string::npos ? spec.size() : q + 1;
                    bool deref = !item.empty() && item[0] == '*';
                    char* end = nullptr;
                    u32 a = (u32)strtoul(item.c_str() + deref, &end, 16);
                    u32 off = 0, len = 0x40;
                    if (end && *end == '+') off = (u32)strtoul(end + 1, &end, 16);
                    if (end && *end == ':') len = (u32)strtoul(end + 1, nullptr, 16);
                    if (deref && vm::is_committed(a, 4)) a = vm_r32(a);
                    a += off;
                    for (u32 i = 0; i < len; i += 16) {
                        if (!vm::is_committed(a + i, 16)) break;
                        LOGI("  peek %08x: %08x %08x %08x %08x", a + i, vm_r32(a + i), vm_r32(a + i + 4),
                             vm_r32(a + i + 8), vm_r32(a + i + 12));
                    }
                }
            }
            static bool calls_dumped;
            if (!calls_dumped) hle_dump_calls();
            calls_dumped = true;
        }
    }).detach();
    rsx::display_loop();
    return 0;
}
