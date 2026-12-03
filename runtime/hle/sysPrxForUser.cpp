// sysPrxForUser (liblv2): TLS, lightweight mutex/cond, threads, heap, libc helpers.
#include <atomic>
#include <cstdlib>
#include <map>
#include <random>
#include <string>
#include <windows.h>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "hle/guest_printf.h"
#include "lv2/lv2.h"
#include "lv2/syscalls.h"

// ---- TLS ------------------------------------------------------------------------
HLE(sysPrxForUser, sys_initialize_tls) {
    // (thread id, tls segment addr, tls file size, tls mem size)
    ppu_set_tls_image(ARG32(1), ARG32(2), ARG32(3));
    PPUThread* t = ppu_current();
    if (ARG32(2)) memcpy(vm_ptr(t->tls_addr + 0x30), vm_ptr(ARG32(1)), ARG32(2));
    c.r[13] = t->tls_addr + 0x7030;
    LOGI("sys_initialize_tls(image=%08x filesz=%u memsz=%u) r13=%08x", ARG32(1), ARG32(2), ARG32(3), (u32)c.r[13]);
    RET(0);
}

// ---- lightweight mutex ---------------------------------------------------------------
// sys_lwmutex_t: u32 owner, u32 waiter, u32 attribute, u32 recursive_count, u32 sleep_queue, u32 pad
enum { LWM_OWNER = 0, LWM_WAITER = 4, LWM_ATTR = 8, LWM_RCOUNT = 12, LWM_QUEUE = 16 };
static const u32 LWMUTEX_FREE = 0xFFFFFFFF, LWMUTEX_DEAD = 0xFFFFFFFE;

HLE(sysPrxForUser, sys_lwmutex_create) {
    u32 lw = ARG32(0), attr = ARG32(1);
    u32 protocol = vm_r32(attr), recursive = vm_r32(attr + 4);
    u32 id;
    s32 r = lv2::lwmutex_create(&id, recursive == 0x10);
    if (r) RET(r);
    vm_w32(lw + LWM_OWNER, LWMUTEX_FREE);
    vm_w32(lw + LWM_WAITER, 0);
    vm_w32(lw + LWM_ATTR, protocol | recursive);
    vm_w32(lw + LWM_RCOUNT, 0);
    vm_w32(lw + LWM_QUEUE, id);
    RET(0);
}
HLE(sysPrxForUser, sys_lwmutex_destroy) {
    u32 lw = ARG32(0);
    s32 r = lv2::lwmutex_destroy(vm_r32(lw + LWM_QUEUE));
    if (!r) vm_w32(lw + LWM_OWNER, LWMUTEX_DEAD);
    RET(r);
}
// Debug: log lock traffic on one lwmutex (GT6_TRACE_LWMUTEX=<kernel id hex>).
static void lwm_trace(PPUContext& c, const char* what, u32 lw, s32 r) {
    static const u32 traced = [] {
        const char* e = getenv("GT6_TRACE_LWMUTEX");
        return e ? (u32)strtoul(e, nullptr, 16) : 0u;
    }();
    static std::atomic<int> n{0};
    if (!traced || vm_r32(lw + LWM_QUEUE) != traced) return;
    PPUThread* t = ppu_current();
    // the first thread seen locks constantly: only show its contended lock attempts
    static PPUThread* first = t;
    static thread_local bool contended;
    if (!strcmp(what, "lock...")) contended = vm_r32(lw + LWM_OWNER) != LWMUTEX_FREE;
    if (t == first && !(contended && strcmp(what, "unlock"))) return;
    if (n++ > 400) return;
    LOGI("lwmutex %08x %s by %s lr %08x -> %d (owner %08x rc %u)", traced, what, t ? t->name.c_str() : "?",
         (u32)c.lr, r, vm_r32(lw + LWM_OWNER), vm_r32(lw + LWM_RCOUNT));
}
// An lwmutex/lwcond whose kernel object is gone (libspurs asserts on this): who and what.
static void lw_esrch(PPUContext& c, const char* what, u32 obj, s32 r) {
    if (r != (s32)0x80010005) return;
    static std::atomic<int> n{0};
    if (n++ >= 20) return;
    PPUThread* t = ppu_current();
    LOGW("%s(%08x) -> ESRCH (thread %s, lr %08x): %08x %08x %08x %08x %08x %08x", what, obj, t ? t->name.c_str() : "?",
         (u32)c.lr, vm_r32(obj), vm_r32(obj + 4), vm_r32(obj + 8), vm_r32(obj + 12), vm_r32(obj + 16),
         vm_r32(obj + 20));
}
static void lwm_mark_owned(u32 lw) {
    u32 tid = lv2::cur_tid();
    if (vm_r32(lw + LWM_OWNER) == tid) {
        vm_w32(lw + LWM_RCOUNT, vm_r32(lw + LWM_RCOUNT) + 1);
    } else {
        vm_w32(lw + LWM_OWNER, tid);
        vm_w32(lw + LWM_RCOUNT, 1);
    }
}
HLE(sysPrxForUser, sys_lwmutex_lock) {
    u32 lw = ARG32(0);
    lwm_trace(c, "lock...", lw, 0);
    s32 r = lv2::lwmutex_lock(vm_r32(lw + LWM_QUEUE), ARG(1));
    if (!r) lwm_mark_owned(lw);
    lwm_trace(c, "locked", lw, r);
    lw_esrch(c, "sys_lwmutex_lock", lw, r);
    RET(r);
}
HLE(sysPrxForUser, sys_lwmutex_trylock) {
    u32 lw = ARG32(0);
    s32 r = lv2::lwmutex_trylock(vm_r32(lw + LWM_QUEUE));
    if (!r) lwm_mark_owned(lw);
    RET(r);
}
HLE(sysPrxForUser, sys_lwmutex_unlock) {
    u32 lw = ARG32(0);
    if (vm_r32(lw + LWM_OWNER) == lv2::cur_tid()) {
        u32 rc = vm_r32(lw + LWM_RCOUNT);
        if (rc <= 1) {
            vm_w32(lw + LWM_RCOUNT, 0);
            vm_w32(lw + LWM_OWNER, LWMUTEX_FREE);
        } else {
            vm_w32(lw + LWM_RCOUNT, rc - 1);
        }
    }
    s32 r = lv2::lwmutex_unlock(vm_r32(lw + LWM_QUEUE));
    lwm_trace(c, "unlock", lw, r);
    lw_esrch(c, "sys_lwmutex_unlock", lw, r);
    RET(r);
}

// ---- lightweight condition -------------------------------------------------------------
// sys_lwcond_t: u32 lwmutex addr, u32 lwcond_queue
HLE(sysPrxForUser, sys_lwcond_create) {
    u32 lc = ARG32(0), lw = ARG32(1);
    u32 id;
    s32 r = lv2::lwcond_create(&id, vm_r32(lw + LWM_QUEUE));
    if (r) RET(r);
    vm_w32(lc, lw);
    vm_w32(lc + 4, id);
    RET(0);
}
HLE(sysPrxForUser, sys_lwcond_destroy) { RET(lv2::lwcond_destroy(vm_r32(ARG32(0) + 4))); }
HLE(sysPrxForUser, sys_lwcond_signal) { RET(lv2::lwcond_signal(vm_r32(ARG32(0) + 4))); }
HLE(sysPrxForUser, sys_lwcond_signal_all) { RET(lv2::lwcond_signal_all(vm_r32(ARG32(0) + 4))); }
HLE(sysPrxForUser, sys_lwcond_signal_to) { RET(lv2::lwcond_signal(vm_r32(ARG32(0) + 4))); }
HLE(sysPrxForUser, sys_lwcond_wait) {
    u32 lc = ARG32(0);
    u32 lw = vm_r32(lc);
    u32 tid = lv2::cur_tid();
    u32 saved = vm_r32(lw + LWM_RCOUNT);
    vm_w32(lw + LWM_OWNER, LWMUTEX_FREE);
    vm_w32(lw + LWM_RCOUNT, 0);
    // libsre's SPURS handler sleeps here until work arrives for a SPURS whose SPUs exited for lack of
    // it. That wake-up is sometimes missed at boot (the audio SPURS then never restarts and the game
    // hangs), so untimed waits from libsre come back every few ms: its loop checks for work again and
    // waits anew if there is none.
    u64 timeout = ARG(1);
    bool sre = (u32)c.lr >= 0x0e000000 && (u32)c.lr < 0x0e040000 && timeout == 0;
    s32 r = lv2::lwcond_wait(vm_r32(lc + 4), sre ? 4000 : timeout);
    if (sre && r == (s32)CELL_ETIMEDOUT) r = 0;
    vm_w32(lw + LWM_OWNER, tid);
    vm_w32(lw + LWM_RCOUNT, saved);
    lw_esrch(c, "sys_lwcond_wait", lc, r);
    RET(r);
}

// ---- threads ------------------------------------------------------------------------------
HLE(sysPrxForUser, sys_ppu_thread_create) {
    // (u64* id, entry opd, arg, prio, stacksize, flags, name*)
    std::string name = vm_str(ARG32(6));
    u32 id = ppu_thread_create(ARG32(1), ARG(2), (s32)ARG(3), (u32)ARG(4), ARG(5), name.c_str(), true);
    vm_w64(ARG32(0), id);
    RET(0);
}
HLE(sysPrxForUser, sys_ppu_thread_exit) {
    (void)m;
    ppu_thread_exit(ARG(0));
}
HLE(sysPrxForUser, sys_ppu_thread_get_id) {
    vm_w64(ARG32(0), lv2::cur_tid());
    RET(0);
}
HLE(sysPrxForUser, sys_ppu_thread_once) {
    static std::mutex once_mtx;
    u32 ctrl = ARG32(0), init = ARG32(1);
    std::lock_guard<std::mutex> lk(once_mtx);
    if (vm_r32(ctrl) == 0) {
        vm_w32(ctrl, 1);
        ppu_call_opd(c, init, {});
    }
    RET(0);
}
HLE(sysPrxForUser, sys_time_get_system_time) { c.r[3] = lv2::time_now_us(); }
HLE(sysPrxForUser, sys_process_exit) {
    std::string h;
    for (int i = 16; i >= 1; i--) {
        char b[16];
        snprintf(b, sizeof(b), " %08x", c.hist[(c.hpos - i) & 63]);
        h += b;
    }
    PPUThread* t = ppu_current();
    LOGI("sys_process_exit(%d) by '%s' lr %08x, stack%s, recent%s", (s32)ARG(0), t ? t->name.c_str() : "?",
         (u32)c.lr, ppu_backtrace(c, 16).c_str(), h.c_str());
    fflush(nullptr);
    ExitProcess((UINT)ARG(0));
}
HLE(sysPrxForUser, _sys_process_atexitspawn) { RET(0); }
HLE(sysPrxForUser, _sys_process_at_Exitspawn) { RET(0); }
HLE(sysPrxForUser, sys_process_is_stack) {
    u32 a = ARG32(0);
    RET(a >= 0xD0000000 && a < 0xE0000000 ? 1 : 0);
}
// The game replaces itself (it does this when an update has been installed). There is one program here, so it
// starts again with the same command line. GT6_RESPAWNS counts restarts that came less than 30 s after the last
// one, so a game that keeps asking stops instead of opening windows forever.
[[noreturn]] static void game_restart(const char* fn, const std::string& path) {
    FILETIME created, x1, x2, x3, now;
    GetProcessTimes(GetCurrentProcess(), &created, &x1, &x2, &x3);
    GetSystemTimeAsFileTime(&now);
    const u64 ran = (((u64)now.dwHighDateTime << 32 | now.dwLowDateTime) - ((u64)created.dwHighDateTime << 32 | created.dwLowDateTime)) / 10000000;
    const char* e = getenv("GT6_RESPAWNS");
    int quick = ran < 30 ? (e ? atoi(e) : 0) + 1 : 0;
    LOGI("%s(%s): restarting the game (%d quick restarts)", fn, path.c_str(), quick);
    fflush(nullptr);
    if (quick > 5) {
        LOGE("%s: the game keeps restarting itself: stopping", fn);
        fflush(nullptr);
        ExitProcess(1);
    }
    SetEnvironmentVariableA("GT6_RESPAWNS", std::to_string(quick).c_str());
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = GetCommandLineW();
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    const DWORD flags = GetPriorityClass(GetCurrentProcess()) | (GetConsoleWindow() ? 0 : CREATE_NO_WINDOW);
    if (!CreateProcessW(exe, &cmd[0], nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi)) {
        LOGE("%s: cannot start the game again (Windows error %lu)", fn, GetLastError());
        fflush(nullptr);
        ExitProcess(1);
    }
    ExitProcess(0);
}
HLE(sysPrxForUser, sys_game_process_exitspawn) { game_restart("sys_game_process_exitspawn", vm_str(ARG32(0))); }
HLE(sysPrxForUser, sys_game_process_exitspawn2) { game_restart("sys_game_process_exitspawn2", vm_str(ARG32(0))); }
HLE(sysPrxForUser, sys_prx_exitspawn_with_level) { RET(0); }
HLE(sysPrxForUser, sys_get_random_number) {
    static std::mt19937_64 rng(0x6767);
    u32 a = ARG32(0), n = (u32)ARG(1);
    for (u32 i = 0; i < n; i++) vm_w8(a + i, (u8)rng());
    RET(0);
}
HLE(sysPrxForUser, sys_interrupt_thread_disestablish) { RET(0); }

// ---- PRX modules (GT6 ships none; firmware modules are emulated) ------------------------------
HLE(sysPrxForUser, sys_prx_load_module) {
    LOGW("sys_prx_load_module(%s)", vm_str(ARG32(0)).c_str());
    RET(0x23000001);
}
HLE(sysPrxForUser, sys_prx_start_module) { RET(0); }
HLE(sysPrxForUser, sys_prx_stop_module) { RET(0); }
HLE(sysPrxForUser, sys_prx_unload_module) { RET(0); }
HLE(sysPrxForUser, sys_prx_register_library) { RET(0); }
HLE(sysPrxForUser, sys_prx_unregister_library) { RET(0); }
HLE(sysPrxForUser, sys_prx_get_module_id_by_name) { RET(0x8001112E); }  // CELL_PRX_ERROR_UNKNOWN_MODULE
HLE(sysPrxForUser, sys_process_get_paramsfo) {
    u32 b = ARG32(0);
    memset(vm_ptr(b), 0, 0x40);
    vm_w8(b, 1);
    vm_wstr(b + 1, "BCES01893", 10);
    RET(0);
}
HLE_STUB(cellLibprof, cellUserTraceRegister)
HLE_STUB(cellLibprof, cellUserTraceUnregister)

// ---- mmapper wrappers --------------------------------------------------------------------------
HLE(sysPrxForUser, sys_mmapper_allocate_memory) {
    u32 id = 0;
    s32 r = lv2_mmapper_allocate_shared(ARG(0), &id);
    LOGI("sys_mmapper_allocate_memory(0x%llx, 0x%llx) -> %08x (%x)", (unsigned long long)ARG(0), (unsigned long long)ARG(1), id, r);
    if (!r) vm_w32(ARG32(2), id);
    RET(r);
}
HLE(sysPrxForUser, sys_mmapper_free_memory) { RET(lv2_mmapper_free_shared(ARG32(0))); }
HLE(sysPrxForUser, sys_mmapper_map_memory) { RET(lv2_mmapper_map(ARG32(0), ARG32(1), ARG(2))); }
HLE(sysPrxForUser, sys_mmapper_unmap_memory) {
    u32 id = 0;
    s32 r = lv2_mmapper_unmap(ARG32(0), &id);
    if (ARG32(1)) vm_w32(ARG32(1), id);
    RET(r);
}

// ---- liblv2 heap ---------------------------------------------------------------------------------
// A first-fit allocator over a dedicated guest region (liblv2's malloc).
namespace {
struct GuestHeap {
    std::mutex mtx;
    u32 base = 0, size = 0;
    std::map<u32, u32> used;  // addr -> size
    u32 alloc(u32 n, u32 align) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!base) {
            size = 32u << 20;
            base = vm::alloc(vm::MAIN, size, 0x100000);
        }
        if (align < 16) align = 16;
        n = (n + 15) & ~15u;
        if (!n) n = 16;
        u64 cand = (base + align - 1) & ~(u64)(align - 1);
        for (auto& kv : used) {
            if (cand + n <= kv.first) break;
            u64 e = (u64)kv.first + kv.second;
            if (e > cand) cand = (e + align - 1) & ~(u64)(align - 1);
        }
        if (cand + n > (u64)base + size) return 0;
        used[(u32)cand] = n;
        return (u32)cand;
    }
    void free(u32 a) {
        std::lock_guard<std::mutex> lk(mtx);
        used.erase(a);
    }
    u32 usable(u32 a) {
        std::lock_guard<std::mutex> lk(mtx);
        auto it = used.find(a);
        return it == used.end() ? 0 : it->second;
    }
};
GuestHeap g_heap;
}  // namespace

u32 guest_malloc(u32 size, u32 align) { return g_heap.alloc(size, align); }
void guest_free(u32 addr) { g_heap.free(addr); }

HLE(sysPrxForUser, _sys_malloc) { RET(g_heap.alloc(ARG32(0), 16)); }
HLE(sysPrxForUser, _sys_memalign) { RET(g_heap.alloc(ARG32(1), ARG32(0))); }
HLE(sysPrxForUser, _sys_free) {
    if (ARG32(0)) g_heap.free(ARG32(0));
    RET(0);
}
HLE(sysPrxForUser, _sys_malloc_usable_size) { RET(g_heap.usable(ARG32(0))); }
HLE(sysPrxForUser, _sys_heap_create_heap) { RET(0x7E000001); }
HLE(sysPrxForUser, _sys_heap_delete_heap) { RET(0); }
HLE(sysPrxForUser, _sys_heap_malloc) { RET(g_heap.alloc(ARG32(1), 16)); }
HLE(sysPrxForUser, _sys_heap_memalign) { RET(g_heap.alloc(ARG32(2), ARG32(1))); }
HLE(sysPrxForUser, _sys_heap_free) {
    if (ARG32(1)) g_heap.free(ARG32(1));
    RET(0);
}

// ---- libc helpers ---------------------------------------------------------------------------------
HLE(sysPrxForUser, _sys_printf) {
    GuestArgs a = GuestArgs::regs(c, 4);
    std::string s = guest_format(vm_str(ARG32(0)).c_str(), a);
    while (!s.empty() && s.back() == '\n') s.pop_back();
    LOGI("printf: %s", s.c_str());
    RET(s.size());
}
HLE(sysPrxForUser, _sys_sprintf) {
    GuestArgs a = GuestArgs::regs(c, 5);
    std::string s = guest_format(vm_str(ARG32(1)).c_str(), a);
    vm_wstr(ARG32(0), s);
    RET(s.size());
}
HLE(sysPrxForUser, _sys_snprintf) {
    GuestArgs a = GuestArgs::regs(c, 6);
    std::string s = guest_format(vm_str(ARG32(2)).c_str(), a);
    u32 n = ARG32(1);
    if (n) vm_wstr(ARG32(0), s, n);
    RET(s.size());
}
HLE(sysPrxForUser, _sys_vprintf) {
    GuestArgs a = GuestArgs::va(ARG32(1));
    std::string s = guest_format(vm_str(ARG32(0)).c_str(), a);
    LOGI("printf: %s", s.c_str());
    RET(s.size());
}
HLE(sysPrxForUser, _sys_vsprintf) {
    GuestArgs a = GuestArgs::va(ARG32(2));
    std::string s = guest_format(vm_str(ARG32(1)).c_str(), a);
    vm_wstr(ARG32(0), s);
    RET(s.size());
}
HLE(sysPrxForUser, _sys_vsnprintf) {
    GuestArgs a = GuestArgs::va(ARG32(3));
    std::string s = guest_format(vm_str(ARG32(2)).c_str(), a);
    u32 n = ARG32(1);
    if (n) vm_wstr(ARG32(0), s, n);
    RET(s.size());
}
HLE(sysPrxForUser, _sys_strlen) { RET(strlen((const char*)vm_ptr(ARG32(0)))); }
HLE(sysPrxForUser, _sys_strcmp) { RET(strcmp((const char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)))); }
HLE(sysPrxForUser, _sys_strncmp) {
    RET(strncmp((const char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)), ARG32(2)));
}
HLE(sysPrxForUser, _sys_strncasecmp) {
    RET(_strnicmp((const char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)), ARG32(2)));
}
HLE(sysPrxForUser, _sys_strcpy) {
    strcpy((char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_strncpy) {
    strncpy((char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)), ARG32(2));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_strcat) {
    strcat((char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_strncat) {
    strncat((char*)vm_ptr(ARG32(0)), (const char*)vm_ptr(ARG32(1)), ARG32(2));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_strchr) {
    const char* s = (const char*)vm_ptr(ARG32(0));
    const char* r = strchr(s, (int)(u8)ARG(1));
    RET(r ? ARG32(0) + (u32)(r - s) : 0);
}
HLE(sysPrxForUser, _sys_strrchr) {
    const char* s = (const char*)vm_ptr(ARG32(0));
    const char* r = strrchr(s, (int)(u8)ARG(1));
    RET(r ? ARG32(0) + (u32)(r - s) : 0);
}
HLE(sysPrxForUser, _sys_memcpy) {
    memmove(vm_ptr(ARG32(0)), vm_ptr(ARG32(1)), ARG32(2));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_memmove) {
    memmove(vm_ptr(ARG32(0)), vm_ptr(ARG32(1)), ARG32(2));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_memset) {
    memset(vm_ptr(ARG32(0)), (int)(u8)ARG(1), ARG32(2));
    RET(ARG32(0));
}
HLE(sysPrxForUser, _sys_memcmp) { RET(memcmp(vm_ptr(ARG32(0)), vm_ptr(ARG32(1)), ARG32(2))); }
HLE(sysPrxForUser, _sys_memchr) {
    const void* r = memchr(vm_ptr(ARG32(0)), (int)(u8)ARG(1), ARG32(2));
    RET(r ? ARG32(0) + (u32)((const u8*)r - vm_ptr(ARG32(0))) : 0);
}
HLE(sysPrxForUser, _sys_tolower) { RET(tolower((int)ARG(0))); }
HLE(sysPrxForUser, _sys_toupper) { RET(toupper((int)ARG(0))); }
HLE(sysPrxForUser, console_putc) {
    (void)m;
    RET(0);
}
HLE(sysPrxForUser, console_write) {
    std::string s((const char*)vm_ptr(ARG32(0)), ARG32(1));
    LOGI("console: %s", s.c_str());
    RET(0);
}

// ---- SPU helpers (images are handled in hle/spu_images.cpp once SPU support lands) -------------------
HLE_STUB(sysPrxForUser, sys_spu_printf_initialize)
HLE_STUB(sysPrxForUser, sys_spu_printf_finalize)
HLE_STUB(sysPrxForUser, sys_spu_printf_attach_group)
HLE_STUB(sysPrxForUser, sys_spu_printf_detach_group)
HLE_STUB(sysPrxForUser, sys_spu_printf_attach_thread)
HLE_STUB(sysPrxForUser, sys_spu_printf_detach_thread)
