// Guest PPU threads run on host threads; translated code executes on the host stack.
#pragma once
#include "core/common.h"

#include <condition_variable>

struct PPUThread {
    u32 id = 0;
    std::string name;
    alignas(64) PPUContext ctx{};
    u32 entry_opd = 0;
    u64 arg = 0;
    s32 prio = 0;
    u32 stack_addr = 0, stack_size = 0;
    u64 flags = 0;
    u32 tls_addr = 0;
    bool joinable = true;
    bool started = false;
    bool exited = false;
    bool joined = false;
    u64 exit_value = 0;
    void* host_handle = nullptr;
    std::mutex mtx;
    std::condition_variable cv;
    // what the thread is blocked on (diagnostics)
    std::atomic<const char*> wait_reason{nullptr};
    std::atomic<u32> wait_obj{0};
    // registers of the guest fiber currently running on this thread, if any (diagnostics)
    std::atomic<PPUContext*> fiber_ctx{nullptr};
};

// RAII marker for blocking kernel waits (shown by the periodic thread dump).
struct WaitMark {
    WaitMark(const char* why, u32 obj);
    ~WaitMark();
};
void ppu_dump_threads();
// (name, host thread handle) of every live guest PPU thread (profiling).
std::vector<std::pair<std::string, void*>> ppu_host_threads();
// " lr1 lr2 ..." from the guest back chain (saved LR at 16(frame)), for diagnostics.
std::string ppu_backtrace(const PPUContext& c, int depth = 10);

// Thrown to unwind a guest thread back to its host entry (sys_ppu_thread_exit).
struct PPUThreadExit {
    u64 value;
};

void ppu_init_lookup();
std::vector<const PPUModule*>& ppu_modules();
PPUThread* ppu_current();
PPUThread* ppu_thread_get(u32 id);
u32 ppu_thread_create(u32 entry_opd, u64 arg, s32 prio, u32 stacksize, u64 flags, const char* name, bool start);
s32 ppu_thread_start(u32 id);
[[noreturn]] void ppu_thread_exit(u64 value);
s32 ppu_thread_join(u32 id, u64* value);
s32 ppu_thread_detach(u32 id);
void ppu_thread_yield();
std::vector<u32> ppu_thread_ids();

// Main thread: started by the loader with the crt0 register convention.
u32 ppu_create_main_thread(u32 entry_opd, u32 stack_size, const u64 regs[16]);
void ppu_wait_all();

// TLS image registered by sys_initialize_tls.
void ppu_set_tls_image(u32 addr, u32 filesz, u32 memsz);
u32 ppu_alloc_tls();

// Run guest code at `addr` on the current thread.
void ppu_call(PPUContext& c, u8* m, u32 addr);

// Expose a host function to guest code: returns the guest address of a function descriptor
// (OPD) whose code address dispatches to `fn` (used for callbacks the firmware hands to games).
u32 ppu_register_host_fn(ppu_fn fn);

// A guest thread that runs callbacks (flip/vblank/user handlers, sysutil callbacks) in order.
struct CallbackThread;
CallbackThread* callback_thread_create(const char* name, s32 prio);
void callback_thread_post(CallbackThread* t, u32 opd, std::initializer_list<u64> args);
