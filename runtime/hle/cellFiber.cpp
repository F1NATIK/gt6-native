// cellFiber PPU contexts. GT6 runs its Adhoc script threads as fibers: a context switch saves
// one guest stack and resumes another in the middle of a function. Statically translated code
// keeps its call chain on the host stack, so each guest fiber gets its own host fiber (own host
// stack) and its own register context, and switches go through SwitchToFiber. The rest of
// libfiber (attributes, the fiber scheduler) stays translated.
#include <windows.h>

#include <map>
#include <mutex>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"

namespace {

// state word at offset 0 of CellFiberPpuContext (as libfiber keeps it)
enum : u32 { CTX_INITIALIZED = 1, CTX_RUNNING = 2, CTX_SUSPENDED = 3 };
const s32 ERR_INVAL = (s32)0x80760002, ERR_BUSY = (s32)0x8076000A, ERR_STAT = (s32)0x8076000F,
          ERR_ALIGN = (s32)0x80760010, ERR_NULL = (s32)0x80760011, ERR_PERM = (s32)0x80760020;
const SIZE_T HOST_STACK = 64u << 20;

struct Fiber {
    u32 addr = 0;  // guest CellFiberPpuContext
    u32 entry_code = 0;
    alignas(64) PPUContext ctx{};  // registers of the code running on this fiber
    void* host = nullptr;
    void* thread_fiber = nullptr;  // host fiber of the PPU thread to return to
    s32 cause = 0;
    bool done = false;
    bool thread_exit = false;
    u64 exit_value = 0;
};

std::mutex g_mtx;
std::map<u32, Fiber*> g_fibers;
thread_local Fiber* t_fiber;        // fiber running on this host thread (nullptr: the thread itself)
thread_local void* t_thread_fiber;  // this host thread, converted to a fiber
thread_local Fiber* t_returned;     // fiber that last gave control back to the thread
thread_local Fiber* t_switch_from;  // fiber that switched to the one being resumed

Fiber* find(u32 addr) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_fibers.find(addr);
    return it == g_fibers.end() ? nullptr : it->second;
}

void WINAPI fiber_main(void* p) {
    Fiber* f = (Fiber*)p;
    try {
        ppu_call(f->ctx, g_mem, f->entry_code);
    } catch (PPUThreadExit& e) {
        f->thread_exit = true;
        f->exit_value = e.value;
    } catch (const PPULongJmp& e) {
        fatal("fiber %08x: longjmp to %08x left the fiber", f->addr, e.buf);
    }
    // the entry function returned: the fiber is finished and control goes back to the thread
    LOGI("fiber %08x finished", f->addr);
    f->done = true;
    f->cause = 0;
    vm_w32(f->addr, CTX_INITIALIZED);
    t_returned = f;
    SwitchToFiber(f->thread_fiber);
    fatal("finished fiber %08x was resumed", f->addr);
}

// Run fiber `f` from the current host fiber (the thread, or another guest fiber); returns
// when the current side is resumed.
void enter(PPUContext& c, Fiber* f) {
    PPUThread* t = ppu_current();
    if (!f->host) {
        f->host = CreateFiberEx(256 << 10, HOST_STACK, FIBER_FLAG_FLOAT_SWITCH, fiber_main, f);
        if (!f->host) fatal("CreateFiberEx failed (%lu)", GetLastError());
    }
    f->ctx.r[13] = c.r[13];  // TLS of the thread it runs on
    f->ctx.thread = c.thread;
    vm_w32(f->addr, CTX_RUNNING);
    Fiber* prev = t_fiber;
    t_fiber = f;
    if (t) t->fiber_ctx = &f->ctx;
    SwitchToFiber(f->host);
    t_fiber = prev;
    if (t) t->fiber_ctx = prev ? &prev->ctx : nullptr;
}

}  // namespace

HLE_OVERRIDE(cellFiber, cellFiberPpuContextInitialize) {
    // (context, entry opd, arg, stack, stack size, attr)
    u32 ctx = ARG32(0), entry = ARG32(1), stack = ARG32(3), size = ARG32(4);
    if (!ctx || !entry || !stack) RET(ERR_NULL);
    if ((ctx & 15) || (stack & 15)) RET(ERR_ALIGN);
    Fiber* f = new Fiber();
    f->addr = ctx;
    f->entry_code = vm_r32(entry);
    PPUContext& fc = f->ctx;
    fc.r[1] = ((stack + size) & ~15u) - 0x70;
    vm_w64((u32)fc.r[1], 0);  // end of the back chain
    fc.r[2] = vm_r32(entry + 4);
    fc.r[3] = ARG(2);
    fc.lr = 0;
    fc.vscr_nj = 1;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        auto it = g_fibers.find(ctx);
        if (it != g_fibers.end()) {
            Fiber* old = it->second;
            if (old == t_fiber || vm_r32(ctx) == CTX_RUNNING) {
                delete f;
                RET(ERR_BUSY);
            }
            if (old->host) DeleteFiber(old->host);
            delete old;
        }
        g_fibers[ctx] = f;
    }
    vm_w32(ctx, CTX_INITIALIZED);
    LOGI("fiber %08x: entry %08x arg %llx stack %08x+%x", ctx, f->entry_code, (unsigned long long)ARG(2), stack, size);
    RET(0);
}

HLE_OVERRIDE(cellFiber, cellFiberPpuContextFinalize) {
    u32 ctx = ARG32(0);
    if (!ctx) RET(ERR_NULL);
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_fibers.find(ctx);
    if (it == g_fibers.end()) RET(ERR_STAT);
    Fiber* f = it->second;
    if (f == t_fiber || vm_r32(ctx) == CTX_RUNNING) RET(ERR_BUSY);
    if (f->host) DeleteFiber(f->host);
    g_fibers.erase(it);
    delete f;
    vm_w32(ctx, 0);
    RET(0);
}

// Run a fiber from a PPU thread; returns when a fiber gives control back to the thread.
HLE_OVERRIDE(cellFiber, cellFiberPpuContextRun) {
    // (context, s32* cause, context** fiber from, option)
    u32 ctx = ARG32(0), cause = ARG32(1), from = ARG32(2);
    if (!ctx || !cause) RET(ERR_NULL);
    if (ctx & 15) RET(ERR_ALIGN);
    if (ARG32(3)) RET(ERR_INVAL);
    if (t_fiber) RET(ERR_PERM);  // fibers switch with cellFiberPpuContextSwitch
    Fiber* f = find(ctx);
    if (!f || f->done) RET(ERR_STAT);
    if (vm_r32(ctx) == CTX_RUNNING) RET(ERR_BUSY);
    if (!t_thread_fiber) {
        t_thread_fiber = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
        if (!t_thread_fiber) t_thread_fiber = GetCurrentFiber();
    }
    f->thread_fiber = t_thread_fiber;
    t_switch_from = nullptr;
    t_returned = nullptr;
    enter(c, f);
    Fiber* r = t_returned ? t_returned : f;
    vm_w32(cause, (u32)r->cause);
    if (from) vm_w32(from, r->addr);
    if (r->thread_exit) throw PPUThreadExit{r->exit_value};
    RET(0);
}

// From a fiber: go back to the thread that ran it; returns when the fiber is run again.
HLE_OVERRIDE(cellFiber, cellFiberPpuContextReturnToThread) {
    Fiber* f = t_fiber;
    if (!f) RET(ERR_PERM);
    f->cause = (s32)ARG32(0);
    vm_w32(f->addr, CTX_SUSPENDED);
    t_returned = f;
    SwitchToFiber(f->thread_fiber);
    RET(0);
}

// From a fiber: continue another fiber; returns when this one is resumed.
HLE_OVERRIDE(cellFiber, cellFiberPpuContextSwitch) {
    // (context, context** fiber from, option)
    u32 ctx = ARG32(0), from = ARG32(1);
    if (!ctx) RET(ERR_NULL);
    if (ctx & 15) RET(ERR_ALIGN);
    Fiber* a = t_fiber;
    if (!a) RET(ERR_PERM);
    Fiber* b = find(ctx);
    if (!b || b->done) RET(ERR_STAT);
    if (b == a || vm_r32(ctx) == CTX_RUNNING) RET(ERR_BUSY);
    b->thread_fiber = a->thread_fiber;
    vm_w32(a->addr, CTX_SUSPENDED);
    t_switch_from = a;
    enter(c, b);
    if (from) vm_w32(from, t_switch_from ? t_switch_from->addr : 0);
    RET(0);
}

HLE_OVERRIDE(cellFiber, cellFiberPpuContextSelf) { RET(t_fiber ? t_fiber->addr : 0); }
