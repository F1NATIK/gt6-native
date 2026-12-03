// Entry hooks for selected guest functions (the list is in ppu_hooks.h).
#include "core/common.h"
#include "core/memory.h"
#include "core/ppu_thread.h"

// Adhoc messages are passed as a pointer to the string's character pointer.
static std::string adhoc_message(u32 p) {
    if (!p || !vm::is_committed(p, 4)) return "?";
    u32 s = vm_r32(p);
    if (!s || !vm::is_committed(s, 1)) return "?";
    return vm_str(s, 256);
}

// Debug: GT6_ST_SCAN=<lo hex>-<hi hex>: PPU stores of 0x7FFFFFFF (the SPUs' largest float) into that
// range are logged with the storing thread and its guest stack (who fills a structure with it).
bool g_st_scan = getenv("GT6_ST_SCAN") != nullptr;

void st_scan_hit(u32 a) {
    static const char* spec = getenv("GT6_ST_SCAN");
    static const u32 lo = (u32)strtoul(spec, nullptr, 16);
    static const u32 hi = strchr(spec, '-') ? (u32)strtoul(strchr(spec, '-') + 1, nullptr, 16) : 0xFFFFFFFFu;
    if (a < lo || a >= hi) return;
    static std::atomic<int> logged{0};
    if (logged++ >= 80) return;
    PPUThread* t = ppu_current();
    if (!t) return;
    const PPUContext& c = t->ctx;
    LOGI("st scan: 7fffffff stored at %08x by '%s', recent %08x %08x %08x %08x (stack%s)", a, t->name.c_str(),
         c.hist[(c.hpos - 4) & 63], c.hist[(c.hpos - 3) & 63], c.hist[(c.hpos - 2) & 63], c.hist[(c.hpos - 1) & 63],
         ppu_backtrace(const_cast<PPUContext&>(c), 8).c_str());
}

void ppu_hook(PPUContext& c, u32 addr) {
    switch (addr) {
    case 0x00a216f4:  // (class name, source file, line, message)
        LOGW("Adhoc exception %s at %s:%u: %s (thread %s, stack%s)", vm_str((u32)c.r[3], 64).c_str(),
             vm_str((u32)c.r[4], 128).c_str(), (u32)c.r[5], adhoc_message((u32)c.r[6]).c_str(),
             ppu_current() ? ppu_current()->name.c_str() : "?", ppu_backtrace(c, 8).c_str());
        break;
    case 0x00a217ec:  // (source file, line, class name)
        LOGW("Adhoc null object %s at %s:%u (stack%s)", vm_str((u32)c.r[5], 64).c_str(),
             vm_str((u32)c.r[3], 128).c_str(), (u32)c.r[4], ppu_backtrace(c, 8).c_str());
        break;
    case 0x00a2186c:
        LOGW("Adhoc assertion at %s:%u (%08llx %08llx, stack%s)", vm_str((u32)c.r[3], 128).c_str(), (u32)c.r[4],
             (unsigned long long)c.r[5], (unsigned long long)c.r[6], ppu_backtrace(c, 8).c_str());
        break;
    case 0x00c45878:
        // From f_00c451f8, GT6 gives the GPU 5 s to reach the user interrupt of the frame before;
        // after that it drops the queue entry the interrupt handler (f_00c4797c) still expects, and
        // the late interrupt crashes. Only a hung GPU takes that long on a PS3, but ours can fall
        // further behind while a new scene's shaders are built, so it gets longer.
        if ((u32)c.lr == 0x00c45248 && c.r[4] == 5000000) c.r[4] = 30000000;
        break;
    default:
        break;
    }
}
