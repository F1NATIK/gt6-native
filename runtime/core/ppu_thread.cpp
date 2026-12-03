#include "core/ppu_thread.h"

#include <vector>
#include <deque>
#include <map>
#include <windows.h>

#include "core/hle.h"
#include "core/memory.h"
#include "lv2/lv2.h"
#include "spu/spu_channels.h"

// ---- address -> translated function -------------------------------------------
static ppu_fn* g_ftab;
static u32 g_ftab_base, g_ftab_end;
static thread_local u32 t_bad_target;

static void ppu_unknown_target(PPUContext& c, u8* m) {
    (void)m;
    fatal("PPU: jump/call to untranslated address %08x (lr=%08x r2=%08x)", t_bad_target, (u32)c.lr, (u32)c.r[2]);
}

// Firmware modules translated by recomp/module.py register themselves before main().
std::vector<const PPUModule*>& ppu_modules() {
    static std::vector<const PPUModule*> v;
    return v;
}
void ppu_register_module(const PPUModule* m) { ppu_modules().push_back(m); }

struct ModTable {
    u32 base, end;
    ppu_fn* tab;
};
static std::vector<ModTable> g_mod_tabs;

void ppu_init_lookup() {
    g_ftab_base = 0xFFFFFFFF;
    g_ftab_end = 0;
    for (u32 i = 0; i < g_ppu_func_count; i++) {
        g_ftab_base = std::min(g_ftab_base, g_ppu_funcs[i].addr);
        g_ftab_end = std::max(g_ftab_end, g_ppu_funcs[i].addr + 4);
    }
    size_t n = (g_ftab_end - g_ftab_base) / 4;
    g_ftab = (ppu_fn*)calloc(n, sizeof(ppu_fn));
    for (u32 i = 0; i < g_ppu_func_count; i++) g_ftab[(g_ppu_funcs[i].addr - g_ftab_base) / 4] = g_ppu_funcs[i].fn;
    LOGI("PPU: %u translated functions, %08x..%08x", g_ppu_func_count, g_ftab_base, g_ftab_end);
    for (const PPUModule* m : ppu_modules()) {
        ModTable t{m->image->base, m->image->base + m->image->size, nullptr};
        t.tab = (ppu_fn*)calloc(m->image->size / 4, sizeof(ppu_fn));
        for (u32 i = 0; i < m->func_count; i++) t.tab[(m->funcs[i].addr - t.base) / 4] = m->funcs[i].fn;
        g_mod_tabs.push_back(t);
        LOGI("PPU: module %s: %u translated functions at %08x", m->image->name, m->func_count, t.base);
    }
}

// Host functions callable from guest code live at fake code addresses 0x1000 + 4*i.
static const u32 HOST_FN_BASE = 0x1000, HOST_FN_MAX = 1024;
static ppu_fn g_host_fns[HOST_FN_MAX];
static std::atomic<u32> g_host_fn_count{0};
static u32 g_host_opds;

ppu_fn ppu_lookup(u32 addr) {
    if (addr >= g_ftab_base && addr < g_ftab_end && !(addr & 3)) {
        ppu_fn f = g_ftab[(addr - g_ftab_base) / 4];
        if (f) return f;
    }
    if (addr >= HOST_FN_BASE && addr < HOST_FN_BASE + 4 * HOST_FN_MAX && !(addr & 3)) {
        ppu_fn f = g_host_fns[(addr - HOST_FN_BASE) / 4];
        if (f) return f;
    }
    for (const ModTable& t : g_mod_tabs)
        if (addr >= t.base && addr < t.end && !(addr & 3)) {
            ppu_fn f = t.tab[(addr - t.base) / 4];
            if (f) return f;
        }
    t_bad_target = addr;
    return ppu_unknown_target;
}

u32 ppu_register_host_fn(ppu_fn fn) {
    static std::mutex mt;
    std::lock_guard<std::mutex> lk(mt);
    if (!g_host_opds) g_host_opds = vm::alloc(vm::MAIN, HOST_FN_MAX * 8, 0x10000);
    u32 i = g_host_fn_count++;
    if (i >= HOST_FN_MAX) fatal("too many host functions");
    g_host_fns[i] = fn;
    vm_w32(g_host_opds + i * 8, HOST_FN_BASE + 4 * i);
    vm_w32(g_host_opds + i * 8 + 4, g_ppu_toc);
    return g_host_opds + i * 8;
}

void ppu_call(PPUContext& c, u8* m, u32 addr) { ppu_lookup(addr)(c, m); }

// ---- faults and odd instructions ----------------------------------------------
void ppu_trap(PPUContext& c, u8* m, u32 pc) {
    (void)m;
    static std::mutex mt;
    static std::map<u32, int> seen;
    std::lock_guard<std::mutex> lk(mt);
    if (seen[pc]++ < 2)
        LOGW("PPU trap at %08x (lr=%08x r3=%llx r4=%llx) - continuing", pc, (u32)c.lr, (unsigned long long)c.r[3],
             (unsigned long long)c.r[4]);
}
void ppu_illegal(PPUContext& c, u8* m, u32 pc, u32 word) {
    (void)m;
    fatal("PPU: illegal instruction %08x at %08x (lr=%08x)", word, pc, (u32)c.lr);
}
void ppu_bad_branch(PPUContext& c, u8* m, u32 target) {
    (void)m;
    fatal("PPU: branch to non-code address %08x (lr=%08x)", target, (u32)c.lr);
}
void ppu_bad_jump(PPUContext& c, u8* m, u32 pc, u32 target) {
    (void)m;
    fatal("PPU: switch at %08x jumped to unknown case %08x (lr=%08x)", pc, target, (u32)c.lr);
}
u64 ppu_mfspr(PPUContext& c, u32 spr) {
    (void)c;
    LOGW("PPU: mfspr %u", spr);
    return 0;
}
void ppu_mtspr(PPUContext& c, u32 spr, u64 v) {
    (void)c;
    LOGW("PPU: mtspr %u <- %llx", spr, (unsigned long long)v);
}

// ---- reservations ---------------------------------------------------------------
u64 ppu_lwarx(PPUContext& c, u8* m, u32 a) {
    u32 raw = __atomic_load_n((u32*)(m + a), __ATOMIC_SEQ_CST);
    c.raddr = a;
    c.rsize = 4;
    c.rdata = raw;
    return __builtin_bswap32(raw);
}
u64 ppu_ldarx(PPUContext& c, u8* m, u32 a) {
    u64 raw = __atomic_load_n((u64*)(m + a), __ATOMIC_SEQ_CST);
    c.raddr = a;
    c.rsize = 8;
    c.rdata = raw;
    return __builtin_bswap64(raw);
}
// Conditional stores take the same 128-byte line lock as SPU PUTLLC so both sides see one order.
void ppu_stwcx(PPUContext& c, u8* m, u32 a, u32 v) {
    bool ok = false;
    if (c.rsize == 4 && c.raddr == a) {
        std::lock_guard<std::mutex> lk(spu::line_lock(a & ~127u));
        u32 expected = (u32)c.rdata;
        ok = __atomic_compare_exchange_n((u32*)(m + a), &expected, __builtin_bswap32(v), false, __ATOMIC_SEQ_CST,
                                         __ATOMIC_SEQ_CST);
    }
    if (ok) {
        spu::notify_line_written(a & ~127u);  // an SPU may be waiting for this line to change
        static const bool ft = getenv("GT6_SPU_FRAMETRACE") != nullptr;
        if (ft) spu::frametrace_mark(ppu_current() ? ppu_current()->name.c_str() : "ppu", 3, a, v);
    }
    c.rsize = 0;
    c.cr[0] = 0; c.cr[1] = 0; c.cr[2] = ok; c.cr[3] = c.so;
}
void ppu_stdcx(PPUContext& c, u8* m, u32 a, u64 v) {
    bool ok = false;
    if (c.rsize == 8 && c.raddr == a) {
        std::lock_guard<std::mutex> lk(spu::line_lock(a & ~127u));
        u64 expected = c.rdata;
        ok = __atomic_compare_exchange_n((u64*)(m + a), &expected, __builtin_bswap64(v), false, __ATOMIC_SEQ_CST,
                                         __ATOMIC_SEQ_CST);
    }
    if (ok) {
        spu::notify_line_written(a & ~127u);
        static const bool ft = getenv("GT6_SPU_FRAMETRACE") != nullptr;
        if (ft) spu::frametrace_mark(ppu_current() ? ppu_current()->name.c_str() : "ppu", 3, a, (u32)v);
    }
    c.rsize = 0;
    c.cr[0] = 0; c.cr[1] = 0; c.cr[2] = ok; c.cr[3] = c.so;
}

// ---- string load/store ------------------------------------------------------------
void ppu_lswi(PPUContext& c, u8* m, u32 a, int rd, int n) {
    int r = rd - 1;
    for (int i = 0; i < n; i++) {
        if (i % 4 == 0) { r = (r + 1) & 31; c.r[r] = 0; }
        c.r[r] |= (u64)m[a + i] << (24 - 8 * (i % 4));
    }
}
void ppu_stswi(PPUContext& c, u8* m, u32 a, int rs, int n) {
    int r = rs - 1;
    for (int i = 0; i < n; i++) {
        if (i % 4 == 0) r = (r + 1) & 31;
        m[a + i] = (u8)(c.r[r] >> (24 - 8 * (i % 4)));
    }
}
void ppu_lswx(PPUContext& c, u8* m, u32 a, int rd) { ppu_lswi(c, m, a, rd, c.xcnt); }
void ppu_stswx(PPUContext& c, u8* m, u32 a, int rs) { ppu_stswi(c, m, a, rs, c.xcnt); }

// ---- threads ------------------------------------------------------------------------
static std::mutex g_thr_mtx;
static std::map<u32, PPUThread*> g_threads;
static u32 g_next_tid = 0x01000000;
static thread_local PPUThread* t_cur;

static u32 g_tls_image, g_tls_filesz, g_tls_memsz;
static u32 g_tls_pool, g_tls_next;
static std::vector<u32> g_tls_free;  // slots of exited threads
static const u32 TLS_SLOT = 0x400;

void ppu_set_tls_image(u32 addr, u32 filesz, u32 memsz) {
    g_tls_image = addr;
    g_tls_filesz = filesz;
    g_tls_memsz = memsz;
}

u32 ppu_alloc_tls() {
    std::lock_guard<std::mutex> lk(g_thr_mtx);
    if (0x30 + g_tls_memsz > TLS_SLOT) fatal("TLS segment too large (%u)", g_tls_memsz);
    if (!g_tls_pool) {
        g_tls_pool = vm::alloc(vm::MAIN, 0x100000, 0x10000);
        g_tls_next = 0;
    }
    u32 base;
    if (!g_tls_free.empty()) {
        base = g_tls_free.back();
        g_tls_free.pop_back();
    } else {
        if (g_tls_next + TLS_SLOT > 0x100000) fatal("out of TLS slots");
        base = g_tls_pool + g_tls_next;
        g_tls_next += TLS_SLOT;
    }
    memset(vm_ptr(base), 0, TLS_SLOT);
    if (g_tls_filesz) memcpy(vm_ptr(base + 0x30), vm_ptr(g_tls_image), g_tls_filesz);
    return base;
}

PPUThread* ppu_current() { return t_cur; }

PPUThread* ppu_thread_get(u32 id) {
    std::lock_guard<std::mutex> lk(g_thr_mtx);
    auto it = g_threads.find(id);
    return it == g_threads.end() ? nullptr : it->second;
}

std::vector<u32> ppu_thread_ids() {
    std::lock_guard<std::mutex> lk(g_thr_mtx);
    std::vector<u32> v;
    for (auto& kv : g_threads) v.push_back(kv.first);
    return v;
}

static DWORD WINAPI ppu_host_entry(LPVOID p) {
    PPUThread* t = (PPUThread*)p;
    t_cur = t;
    PPUContext& c = t->ctx;
    u64 result = 0;
    try {
        u32 code = vm_r32(t->entry_opd);
        ppu_call(c, g_mem, code);
        result = c.r[3];
    } catch (PPUThreadExit& e) {
        result = e.value;
    } catch (const PPULongJmp& e) {
        fatal("PPU thread '%s': longjmp to %08x with no matching setjmp frame", t->name.c_str(), e.buf);
    }
    {
        std::lock_guard<std::mutex> lk(t->mtx);
        t->exited = true;
        t->exit_value = result;
    }
    t->cv.notify_all();
    LOGI("PPU thread %08x '%s' exited (%llx)", t->id, t->name.c_str(), (unsigned long long)result);
    {
        std::lock_guard<std::mutex> lk(g_thr_mtx);
        g_tls_free.push_back(t->tls_addr);  // GT6 starts short-lived threads all through a session
    }
    return 0;
}

static PPUThread* new_thread(u32 entry_opd, u64 arg, s32 prio, u32 stacksize, u64 flags, const char* name) {
    PPUThread* t = new PPUThread();
    t->entry_opd = entry_opd;
    t->arg = arg;
    t->prio = prio;
    t->flags = flags;
    t->name = name ? name : "";
    t->joinable = (flags & 1) != 0;  // SYS_PPU_THREAD_CREATE_JOINABLE
    stacksize = std::max<u32>((stacksize + 0xFFFF) & ~0xFFFFu, 0x10000);
    t->stack_size = stacksize;
    t->stack_addr = vm::alloc(vm::STACK, stacksize + 0x10000, 0x10000);  // +64 KB guard below
    if (!t->stack_addr) fatal("out of stack memory for thread '%s'", t->name.c_str());
    t->stack_addr += 0x10000;
    PPUContext& c = t->ctx;
    c.thread = t;
    c.r[1] = t->stack_addr + stacksize - 0x70;
    vm_w64((u32)c.r[1], 0);
    c.r[2] = entry_opd ? vm_r32(entry_opd + 4) : g_ppu_toc;
    c.r[3] = arg;
    t->tls_addr = ppu_alloc_tls();
    c.r[13] = t->tls_addr + 0x7030;
    c.vscr_nj = 1;
    c.lr = 0;
    {
        std::lock_guard<std::mutex> lk(g_thr_mtx);
        t->id = g_next_tid++;
        g_threads[t->id] = t;
    }
    return t;
}

u32 ppu_thread_create(u32 entry_opd, u64 arg, s32 prio, u32 stacksize, u64 flags, const char* name, bool start) {
    PPUThread* t = new_thread(entry_opd, arg, prio, stacksize, flags, name);
    LOGI("PPU thread create %08x '%s' entry=%08x arg=%llx prio=%d stack=%x", t->id, t->name.c_str(),
         vm_r32(entry_opd), (unsigned long long)arg, prio, stacksize);
    if (start) ppu_thread_start(t->id);
    return t->id;
}

s32 ppu_thread_start(u32 id) {
    PPUThread* t = ppu_thread_get(id);
    if (!t) return (s32)CELL_ESRCH;
    if (t->started) return (s32)CELL_EBUSY;
    t->started = true;
    t->host_handle = CreateThread(nullptr, 64u << 20, ppu_host_entry, t, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!t->host_handle) fatal("CreateThread failed");
    return 0;
}

u32 ppu_create_main_thread(u32 entry_opd, u32 stack_size, const u64 regs[16]) {
    PPUThread* t = new_thread(entry_opd, 0, 1001, stack_size, 1, "main_thread");
    for (int i = 3; i <= 12; i++) t->ctx.r[i] = regs[i];
    t->ctx.r[7] = t->id;
    return t->id;
}

[[noreturn]] void ppu_thread_exit(u64 value) { throw PPUThreadExit{value}; }

s32 ppu_thread_join(u32 id, u64* value) {
    PPUThread* t = ppu_thread_get(id);
    if (!t) return (s32)CELL_ESRCH;
    if (t == t_cur) return (s32)CELL_EDEADLK;
    if (!t->joinable || t->joined) return (s32)CELL_EINVAL;
    std::unique_lock<std::mutex> lk(t->mtx);
    t->cv.wait(lk, [&] { return t->exited; });
    t->joined = true;
    if (value) *value = t->exit_value;
    return 0;
}

s32 ppu_thread_detach(u32 id) {
    PPUThread* t = ppu_thread_get(id);
    if (!t) return (s32)CELL_ESRCH;
    t->joinable = false;
    return 0;
}

void ppu_thread_yield() { SwitchToThread(); }

WaitMark::WaitMark(const char* why, u32 obj) {
    if (t_cur) {
        t_cur->wait_obj = obj;
        t_cur->wait_reason = why;
    }
}
WaitMark::~WaitMark() {
    if (t_cur) t_cur->wait_reason = nullptr;
}

std::string ppu_backtrace(const PPUContext& c, int depth) {
    std::string bt;
    u32 sp = (u32)c.r[1];
    for (int i = 0; i < depth; i++) {
        if (!vm::is_committed(sp, 8)) break;
        u32 next = (u32)vm_r64(sp);
        if (next <= sp || next - sp > 0x100000 || !vm::is_committed(next, 24)) break;
        char b[16];
        snprintf(b, sizeof(b), " %08x", (u32)vm_r64(next + 16));
        bt += b;
        sp = next;
    }
    return bt;
}

std::vector<std::pair<std::string, void*>> ppu_host_threads() {
    std::lock_guard<std::mutex> lk(g_thr_mtx);
    std::vector<std::pair<std::string, void*>> v;
    for (auto& kv : g_threads)
        if (!kv.second->exited && kv.second->host_handle) v.push_back({kv.second->name, kv.second->host_handle});
    return v;
}

void ppu_dump_threads() {
    std::lock_guard<std::mutex> lk(g_thr_mtx);
    for (auto& kv : g_threads) {
        PPUThread* t = kv.second;
        if (t->exited) continue;
        PPUContext* fc = t->fiber_ctx.load();
        const PPUContext& c = fc ? *fc : t->ctx;  // a guest fiber may be running on the thread
        std::string h;
        for (int i = 6; i >= 1; i--) {
            char b[16];
            snprintf(b, sizeof(b), " %08x", c.hist[(c.hpos - i) & 63]);
            h += b;
        }
        const char* w = t->wait_reason.load();
        char owner[32] = "";
        if (w && strstr(w, "mutex")) snprintf(owner, sizeof(owner), " (owner %08x)", lv2::mutex_owner(t->wait_obj));
        // guest call stack from the back chain (saved LR at 16(frame))
        std::string bt;
        u32 sp = (u32)c.r[1];
        for (int i = 0; i < 10 && sp >= 0xD0000000 && sp < 0xE0000000; i++) {
            u32 next = (u32)vm_r64(sp);
            if (next <= sp || next >= 0xE0000000) break;
            char b[16];
            snprintf(b, sizeof(b), " %08x", (u32)vm_r64(next + 16));
            bt += b;
            sp = next;
        }
        LOGI("  thread %08x %-22s %s%s%08x%s  recent:%s lr %08x stack:%s", t->id, t->name.c_str(),
             w ? "waits on " : "running ", w ? w : "", w ? t->wait_obj.load() : 0, owner, h.c_str(), (u32)c.lr,
             bt.c_str());
    }
}

// ---- callback threads ---------------------------------------------------------------
struct CallbackThread {
    PPUThread* t;
    std::mutex mtx;
    std::condition_variable cv;
    struct Item {
        u32 opd;
        u64 args[8];
        int n;
    };
    std::deque<Item> q;
};

static DWORD WINAPI callback_host_entry(LPVOID p) {
    CallbackThread* ct = (CallbackThread*)p;
    t_cur = ct->t;
    for (;;) {
        CallbackThread::Item it;
        {
            std::unique_lock<std::mutex> lk(ct->mtx);
            ct->cv.wait(lk, [&] { return !ct->q.empty(); });
            it = ct->q.front();
            ct->q.pop_front();
        }
        static const bool ft = getenv("GT6_SPU_FRAMETRACE") != nullptr;
        if (ft) spu::frametrace_mark(ct->t->name.c_str(), 1, it.opd, (u32)it.args[0]);
        try {
            ppu_call_opd(ct->t->ctx, it.opd, it.args, it.n);
        } catch (PPUThreadExit&) {
            LOGW("callback thread '%s': callback exited the thread", ct->t->name.c_str());
        }
        if (ft) spu::frametrace_mark(ct->t->name.c_str(), 2, it.opd, 0);
    }
    return 0;
}

CallbackThread* callback_thread_create(const char* name, s32 prio) {
    CallbackThread* ct = new CallbackThread();
    ct->t = new_thread(0, 0, prio, 0x10000, 0, name);
    ct->t->started = true;
    ct->t->host_handle = CreateThread(nullptr, 64u << 20, callback_host_entry, ct, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    return ct;
}

void callback_thread_post(CallbackThread* ct, u32 opd, std::initializer_list<u64> args) {
    CallbackThread::Item it{};
    it.opd = opd;
    it.n = 0;
    for (u64 a : args)
        if (it.n < 8) it.args[it.n++] = a;
    {
        std::lock_guard<std::mutex> lk(ct->mtx);
        ct->q.push_back(it);
    }
    ct->cv.notify_one();
}

void ppu_wait_all() {
    for (;;) {
        Sleep(1000);
    }
}
