// LV2 system call table (`sc` with the call number in r11).
#include <ctime>
#include <windows.h>

#include "core/memory.h"
#include "core/ppu_thread.h"
#include "lv2/lv2.h"
#include "lv2/syscalls.h"
#include "lv2/vfs.h"
#include "spu/spu.h"
#include "spu/spu_channels.h"

typedef void (*sc_fn)(PPUContext& c, u8* m);
static sc_fn g_sc[1024];
static const char* g_sc_name[1024];

void lv2_register_syscall(u32 n, const char* name, void (*fn)(PPUContext&, u8*)) {
    g_sc[n] = fn;
    g_sc_name[n] = name;
}
#define SC(N, NAME) LV2_SYSCALL(N, NAME)

void ppu_syscall(PPUContext& c, u8* m) {
    u32 n = (u32)c.r[11];
    if (n < 1024 && g_sc[n]) {
        LOGT("syscall %u %s(%llx, %llx, %llx)", n, g_sc_name[n], (unsigned long long)c.r[3],
             (unsigned long long)c.r[4], (unsigned long long)c.r[5]);
        u64 a0 = c.r[3], a1 = c.r[4];
        static const bool ft = getenv("GT6_SPU_FRAMETRACE") != nullptr;  // syscalls in the SPU frame trace
        PPUThread* ftt = ft ? ppu_current() : nullptr;
        if (ftt) spu::frametrace_mark(ftt->name.c_str(), 0x1000 + n, (u32)a0, (u32)c.lr);
        g_sc[n](c, m);
        if (ftt) spu::frametrace_mark(ftt->name.c_str(), 0x2000 + n, (u32)c.r[3], 0);
        if ((u32)c.r[3] == CELL_ESRCH) {  // an object that is gone: log who asked (first few)
            static std::atomic<int> logged{0};
            PPUThread* t = ppu_current();
            if (logged++ < 30)
                LOGW("syscall %u %s(%llx, %llx) -> ESRCH (thread %s, lr %08x)", n, g_sc_name[n],
                     (unsigned long long)a0, (unsigned long long)a1, t ? t->name.c_str() : "?", (u32)c.lr);
        }
        return;
    }
    static std::atomic<int> warned[1024];
    if (n < 1024 && warned[n]++ < 3)
        LOGW("unimplemented syscall %u (%llx, %llx, %llx, %llx) lr=%08x", n, (unsigned long long)c.r[3],
             (unsigned long long)c.r[4], (unsigned long long)c.r[5], (unsigned long long)c.r[6], (u32)c.lr);
    c.r[3] = (u64)(s64)(s32)CELL_ENOSYS;
}

static void put32(u32 addr, u32 v) {
    if (addr) vm_w32(addr, v);
}
static void put64(u32 addr, u64 v) {
    if (addr) vm_w64(addr, v);
}

// ---- process ----------------------------------------------------------------------
SC(1, sys_process_getpid) { RET(0x01000500); }
SC(3, sys_process_exit) {
    LOGI("sys_process_exit(%d)", (s32)ARG(0));
    fflush(nullptr);
    ExitProcess((UINT)ARG(0));
}
SC(22, _sys_process_exit) {
    LOGI("_sys_process_exit(%d)", (s32)ARG(0));
    fflush(nullptr);
    ExitProcess((UINT)ARG(0));
}
SC(14, sys_process_is_spu_lock_line_reservation_address) { RET(0); }
SC(25, sys_process_get_sdk_version) {
    put32(ARG32(1), 0x00440001);
    RET(0);
}
SC(988, sys_dbg_unknown_988) { RET(0); }

// ---- PPU threads ----------------------------------------------------------------------
SC(41, _sys_ppu_thread_exit) { ppu_thread_exit(ARG(0)); }
SC(43, sys_ppu_thread_yield) {
    ppu_thread_yield();
    RET(0);
}
SC(44, sys_ppu_thread_join) {
    u64 v = 0;
    s32 r = ppu_thread_join(ARG32(0), &v);
    if (!r) put64(ARG32(1), v);
    RET(r);
}
SC(45, sys_ppu_thread_detach) { RET(ppu_thread_detach(ARG32(0))); }
SC(46, sys_ppu_thread_get_join_state) {
    PPUThread* t = ppu_current();
    put32(ARG32(0), t && t->joinable ? 1 : 0);
    RET(0);
}
SC(47, sys_ppu_thread_set_priority) {
    PPUThread* t = ppu_thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    t->prio = (s32)ARG(1);
    RET(0);
}
SC(48, sys_ppu_thread_get_priority) {
    PPUThread* t = ppu_thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    put32(ARG32(1), (u32)t->prio);
    RET(0);
}
SC(49, sys_ppu_thread_get_stack_information) {
    PPUThread* t = ppu_current();
    put32(ARG32(0), t->stack_addr);
    put32(ARG32(0) + 4, t->stack_size);
    RET(0);
}
SC(52, _sys_ppu_thread_create) {
    // (thread_id*, param*{entry opd, tls}, arg, unk, prio, stacksize, flags, name*)
    u32 entry = vm_r32(ARG32(1));
    std::string name = vm_str(ARG32(7));
    u32 id = ppu_thread_create(entry, ARG(2), (s32)ARG(4), (u32)ARG(5), ARG(6), name.c_str(), false);
    vm_w64(ARG32(0), id);
    RET(0);
}
SC(53, sys_ppu_thread_start) { RET(ppu_thread_start(ARG32(0))); }
SC(56, sys_ppu_thread_rename) {
    PPUThread* t = ppu_thread_get(ARG32(0));
    if (t) t->name = vm_str(ARG32(1));
    RET(0);
}

// ---- timers / time ---------------------------------------------------------------------
SC(70, sys_timer_create) {
    u32 id;
    s32 r = lv2::timer_create(&id);
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(71, sys_timer_destroy) { RET(lv2::timer_destroy(ARG32(0))); }
SC(72, sys_timer_get_information) {
    u64 next, period;
    u32 state;
    s32 r = lv2::timer_get_info(ARG32(0), &next, &period, &state);
    if (!r) {
        put64(ARG32(1), next);
        put64(ARG32(1) + 8, period);
        put32(ARG32(1) + 16, state);
    }
    RET(r);
}
SC(73, _sys_timer_start) { RET(lv2::timer_start(ARG32(0), ARG(1), ARG(2))); }
SC(74, sys_timer_stop) { RET(lv2::timer_stop(ARG32(0))); }
SC(75, sys_timer_connect_event_queue) { RET(lv2::timer_connect(ARG32(0), ARG32(1), ARG(2), ARG(3), ARG(4))); }
SC(76, sys_timer_disconnect_event_queue) { RET(lv2::timer_disconnect(ARG32(0))); }
SC(141, sys_timer_usleep) {
    lv2::usleep(ARG(0));
    RET(0);
}
SC(142, sys_timer_sleep) {
    lv2::usleep(ARG(0) * 1000000ull);
    RET(0);
}
SC(144, sys_time_get_timezone) {
    put32(ARG32(0), 0);
    put32(ARG32(1), 0);
    RET(0);
}
SC(145, sys_time_get_current_time) {
    FILETIME ft;
    GetSystemTimePreciseAsFileTime(&ft);
    u64 t = ((u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime) - 116444736000000000ULL;
    put64(ARG32(0), t / 10000000ULL);
    put64(ARG32(1), (t % 10000000ULL) * 100);
    RET(0);
}
SC(147, sys_time_get_timebase_frequency) { c.r[3] = ppu_timebase_freq(); }

// ---- event flags --------------------------------------------------------------------------
SC(82, sys_event_flag_create) {
    // (id*, attr*{protocol, pshared, ipc_key(8), flags, type, name[8]}, init)
    u32 id;
    u32 type = vm_r32(ARG32(1) + 0x14);
    s32 r = lv2::eflag_create(&id, ARG(2), type, vm_r64(ARG32(1) + 0x18));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(83, sys_event_flag_destroy) { RET(lv2::eflag_destroy(ARG32(0))); }
SC(85, sys_event_flag_wait) {
    u64 res = 0;
    s32 r = lv2::eflag_wait(ARG32(0), ARG(1), ARG32(2), &res, ARG(4));
    put64(ARG32(3), res);
    RET(r);
}
SC(86, sys_event_flag_trywait) {
    u64 res = 0;
    s32 r = lv2::eflag_trywait(ARG32(0), ARG(1), ARG32(2), &res);
    put64(ARG32(3), res);
    RET(r);
}
SC(87, sys_event_flag_set) { RET(lv2::eflag_set(ARG32(0), ARG(1))); }
SC(118, sys_event_flag_clear) { RET(lv2::eflag_clear(ARG32(0), ARG(1))); }
SC(132, sys_event_flag_cancel) {
    u32 n = 0;
    s32 r = lv2::eflag_cancel(ARG32(0), &n);
    put32(ARG32(1), n);
    RET(r);
}
SC(139, sys_event_flag_get) {
    u64 f = 0;
    s32 r = lv2::eflag_get(ARG32(0), &f);
    put64(ARG32(1), f);
    RET(r);
}

// ---- semaphores -------------------------------------------------------------------------------
SC(90, sys_semaphore_create) {
    // (id*, attr*{protocol, pshared, key, flags, pad, name}, initial, max)
    u32 id;
    s32 r = lv2::sema_create(&id, (s32)ARG(2), (s32)ARG(3), vm_r64(ARG32(1) + 0x18));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(91, sys_semaphore_destroy) { RET(lv2::sema_destroy(ARG32(0))); }
SC(92, sys_semaphore_wait) { RET(lv2::sema_wait(ARG32(0), ARG(1))); }
SC(93, sys_semaphore_trywait) { RET(lv2::sema_trywait(ARG32(0))); }
SC(94, sys_semaphore_post) { RET(lv2::sema_post(ARG32(0), (s32)ARG(1))); }
SC(114, sys_semaphore_get_value) {
    s32 v = 0;
    s32 r = lv2::sema_get_value(ARG32(0), &v);
    put32(ARG32(1), (u32)v);
    RET(r);
}

// ---- mutex / cond -------------------------------------------------------------------------------
SC(100, sys_mutex_create) {
    // attr: protocol(4) recursive(4) pshared(4) adaptive(4) key(8) flags(4) pad(4) name(8)
    u32 id;
    u32 rec = vm_r32(ARG32(1) + 4);
    s32 r = lv2::mutex_create(&id, rec == 0x10, vm_r64(ARG32(1) + 0x20));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(101, sys_mutex_destroy) { RET(lv2::mutex_destroy(ARG32(0))); }
SC(102, sys_mutex_lock) { RET(lv2::mutex_lock(ARG32(0), ARG(1))); }
SC(103, sys_mutex_trylock) { RET(lv2::mutex_trylock(ARG32(0))); }
SC(104, sys_mutex_unlock) { RET(lv2::mutex_unlock(ARG32(0))); }
SC(105, sys_cond_create) {
    u32 id;
    s32 r = lv2::cond_create(&id, ARG32(1), vm_r64(ARG32(2) + 0x10));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(106, sys_cond_destroy) { RET(lv2::cond_destroy(ARG32(0))); }
SC(107, sys_cond_wait) { RET(lv2::cond_wait(ARG32(0), ARG(1))); }
SC(108, sys_cond_signal) { RET(lv2::cond_signal(ARG32(0))); }
SC(109, sys_cond_signal_all) { RET(lv2::cond_signal_all(ARG32(0))); }
SC(110, sys_cond_signal_to) { RET(lv2::cond_signal_to(ARG32(0), ARG32(1))); }

// ---- rwlock ---------------------------------------------------------------------------------------
SC(120, sys_rwlock_create) {
    u32 id;
    s32 r = lv2::rwlock_create(&id, vm_r64(ARG32(1) + 0x18));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(121, sys_rwlock_destroy) { RET(lv2::rwlock_destroy(ARG32(0))); }
SC(122, sys_rwlock_rlock) { RET(lv2::rwlock_rlock(ARG32(0), ARG(1))); }
SC(123, sys_rwlock_tryrlock) { RET(lv2::rwlock_tryrlock(ARG32(0))); }
SC(124, sys_rwlock_runlock) { RET(lv2::rwlock_runlock(ARG32(0))); }
SC(125, sys_rwlock_wlock) { RET(lv2::rwlock_wlock(ARG32(0), ARG(1))); }
SC(126, sys_rwlock_trywlock) { RET(lv2::rwlock_trywlock(ARG32(0))); }
SC(127, sys_rwlock_wunlock) { RET(lv2::rwlock_wunlock(ARG32(0))); }

// ---- event queues / ports ----------------------------------------------------------------------------
SC(128, sys_event_queue_create) {
    // (id*, attr*{protocol, type, name[8]}, key, size)
    u32 id;
    u32 type = vm_r32(ARG32(1) + 4);
    s32 r = lv2::equeue_create(&id, type, ARG(2), (u32)ARG(3), vm_r64(ARG32(1) + 8));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(129, sys_event_queue_destroy) { RET(lv2::equeue_destroy(ARG32(0), ARG32(1))); }
SC(130, sys_event_queue_receive) {
    lv2::Event ev{};
    s32 r = lv2::equeue_receive(ARG32(0), &ev, ARG(2));
    c.r[3] = (u64)(s64)r;
    if (!r) {
        c.r[4] = ev.source;
        c.r[5] = ev.data1;
        c.r[6] = ev.data2;
        c.r[7] = ev.data3;
    }
}
SC(131, sys_event_queue_tryreceive) {
    u32 max = (u32)ARG(2);
    std::vector<lv2::Event> evs(max ? max : 1);
    u32 n = 0;
    s32 r = lv2::equeue_tryreceive(ARG32(0), evs.data(), max, &n);
    for (u32 i = 0; i < n; i++) {
        u32 a = ARG32(1) + i * 32;
        vm_w64(a, evs[i].source);
        vm_w64(a + 8, evs[i].data1);
        vm_w64(a + 16, evs[i].data2);
        vm_w64(a + 24, evs[i].data3);
    }
    put32(ARG32(3), n);
    RET(r);
}
SC(133, sys_event_queue_drain) { RET(lv2::equeue_drain(ARG32(0))); }
SC(134, sys_event_port_create) {
    u32 id;
    s32 r = lv2::eport_create(&id, ARG32(1), ARG(2));
    if (!r) put32(ARG32(0), id);
    RET(r);
}
SC(135, sys_event_port_destroy) { RET(lv2::eport_destroy(ARG32(0))); }
SC(136, sys_event_port_connect_local) { RET(lv2::eport_connect(ARG32(0), ARG32(1))); }
SC(137, sys_event_port_disconnect) { RET(lv2::eport_disconnect(ARG32(0))); }
SC(138, sys_event_port_send) { RET(lv2::eport_send(ARG32(0), ARG(1), ARG(2), ARG(3))); }

// ---- memory ---------------------------------------------------------------------------------------------
static s32 mem_alloc(u32 size, u64 flags, u32* addr) {
    bool page1m = (flags & 0xF00) != 0x200;  // 0x400 = 1M pages (default), 0x200 = 64K pages
    u32 page = page1m ? 0x100000 : 0x10000;
    if (!size || (size % page)) return (s32)CELL_EALIGN;
    if (!vm::user_charge(size)) return (s32)CELL_ENOMEM;
    u32 a = vm::alloc(page1m ? vm::USER1M : vm::USER64K, size, page);
    if (!a) {
        vm::user_release(size);
        return (s32)CELL_ENOMEM;
    }
    *addr = a;
    return 0;
}
s32 lv2_memory_allocate(u32 size, u64 flags, u32* addr) { return mem_alloc(size, flags, addr); }
s32 lv2_memory_free(u32 addr) {
    u32 sz = vm::block_size(addr);
    if (!sz || !vm::dealloc(addr)) return (s32)CELL_EINVAL;
    vm::user_release(sz);
    return 0;
}
SC(348, sys_memory_allocate) {
    u32 a = 0;
    s32 r = mem_alloc((u32)ARG(0), ARG(1), &a);
    if (!r) put32(ARG32(2), a);
    LOGI("sys_memory_allocate(0x%x, 0x%llx) -> %08x (%d), used %u MB", (u32)ARG(0), (unsigned long long)ARG(1), a, r,
         vm::user_used() >> 20);
    RET(r);
}
SC(349, sys_memory_free) { RET(lv2_memory_free(ARG32(0))); }
SC(350, sys_memory_allocate_from_container) {
    u32 a = 0;
    s32 r = mem_alloc((u32)ARG(0), ARG(2), &a);
    if (!r) put32(ARG32(3), a);
    RET(r);
}
SC(351, sys_memory_get_page_attribute) {
    put64(ARG32(1), 0x40000ull);  // SYS_MEMORY_PROT_READ_WRITE
    put64(ARG32(1) + 8, 0xFull);
    put32(ARG32(1) + 16, 0x100000);
    RET(0);
}
SC(352, sys_memory_get_user_memory_size) {
    put32(ARG32(0), vm::USER_MEMORY_TOTAL);
    put32(ARG32(0) + 4, vm::USER_MEMORY_TOTAL - vm::user_used());
    RET(0);
}
// memory containers: just budget reservations
static std::mutex g_ct_mtx;
static std::map<u32, u32> g_containers;
static u32 g_next_ct = 0x3F000001;
SC(324, sys_memory_container_create) {
    u32 size = (u32)ARG(1);
    if (!vm::user_charge(size)) RET(CELL_ENOMEM);
    std::lock_guard<std::mutex> lk(g_ct_mtx);
    u32 id = g_next_ct++;
    g_containers[id] = size;
    put32(ARG32(0), id);
    RET(0);
}
SC(325, sys_memory_container_destroy) {
    std::lock_guard<std::mutex> lk(g_ct_mtx);
    auto it = g_containers.find(ARG32(0));
    if (it == g_containers.end()) RET(CELL_ESRCH);
    vm::user_release(it->second);
    g_containers.erase(it);
    RET(0);
}
SC(343, sys_memory_container_get_size) {
    std::lock_guard<std::mutex> lk(g_ct_mtx);
    auto it = g_containers.find(ARG32(1));
    if (it == g_containers.end()) RET(CELL_ESRCH);
    put32(ARG32(0), it->second);
    put32(ARG32(0) + 4, it->second);
    RET(0);
}

// ---- mmapper ---------------------------------------------------------------------------------------------
s32 lv2_mmapper_allocate_address(u64 size, u64 flags, u64 align, u32* addr) {
    (void)flags;
    u32 a = vm::alloc(vm::MMAP, (u32)size, (u32)std::max<u64>(align, 0x10000000), false);
    if (!a) return (s32)CELL_ENOMEM;
    *addr = a;
    return 0;
}
SC(330, sys_mmapper_allocate_address) {
    u32 a = 0;
    s32 r = lv2_mmapper_allocate_address(ARG(0), ARG(1), ARG(2), &a);
    if (!r) put32(ARG32(3), a);
    LOGI("sys_mmapper_allocate_address(0x%llx) -> %08x", (unsigned long long)ARG(0), a);
    RET(r);
}
SC(331, sys_mmapper_free_address) { RET(vm::dealloc(ARG32(0)) ? 0 : CELL_EINVAL); }

// Page fault notification: a guest access to an unmapped page of a notified region blocks the
// thread and posts {SYS_MEMORY_PAGE_FAULT_EVENT_KEY, addr, (type << 32) | thread, cause} to the
// queue; the game maps the page and calls sys_ppu_thread_recover_page_fault.
struct PfRegion {
    u32 base, size, queue;
};
static std::mutex g_pf_mtx;
static std::condition_variable g_pf_cv;
static std::vector<PfRegion> g_pf_regions;
static std::map<u32, bool> g_pf_waiting;  // thread id -> recovered
SC(327, sys_mmapper_enable_page_fault_notification) {
    u32 start = ARG32(0), queue = ARG32(1);
    u32 size = vm::block_size(start);
    if (!size) RET(CELL_EINVAL);
    std::lock_guard<std::mutex> lk(g_pf_mtx);
    g_pf_regions.push_back({start, size, queue});
    LOGI("page fault notification for %08x..%08x -> queue %08x", start, start + size, queue);
    RET(0);
}
// Faults by SPU threads (their DMA runs on the SPU's host thread) are reported with type 1 and
// resumed by sys_spu_thread_recover_page_fault.
bool lv2_handle_page_fault(u32 addr, bool write) {
    (void)write;
    u32 tid = 0;
    u64 type = 0;  // SYS_MEMORY_PAGE_FAULT_TYPE_PPU_THREAD
    if (PPUThread* t = ppu_current()) {
        tid = t->id;
    } else if (spu::Thread* s = spu::current()) {
        tid = s->id;
        type = 1;  // SYS_MEMORY_PAGE_FAULT_TYPE_SPU_THREAD
    } else {
        return false;
    }
    u32 queue = 0;
    {
        std::lock_guard<std::mutex> lk(g_pf_mtx);
        for (auto& r : g_pf_regions)
            if (addr >= r.base && addr - r.base < r.size) queue = r.queue;
        if (!queue) return false;
        g_pf_waiting[tid] = false;
    }
    LOGT("page fault at %08x by thread %08x", addr, tid);
    s32 r = lv2::equeue_push(queue, lv2::Event{0xFFFE000000000000ull, addr, type << 32 | tid, 2});
    if (r) {
        LOGE("page fault event could not be queued (%x)", r);
        return false;
    }
    std::unique_lock<std::mutex> lk(g_pf_mtx);
    g_pf_cv.wait(lk, [&] { return g_pf_waiting[tid]; });
    g_pf_waiting.erase(tid);
    return true;
}
// Host code (file reads, DMA-like copies) writing into guest memory gets no access fault on an
// unmapped page, so it runs the game's page fault handling for each such page first.
void lv2_prefault(u32 addr, u64 size) {
    if (!size) return;
    for (u64 p = addr & ~0xFFFull; p < (u64)addr + size; p += 0x1000)
        if (!vm::is_committed((u32)p)) {
            static int logged;
            if (logged++ < 20) LOGI("prefault %08x (buffer %08x+%llx)", (u32)p, addr, (unsigned long long)size);
            lv2_handle_page_fault((u32)p, true);
        }
}
// Resume a PPU or SPU thread blocked on a page fault.
s32 lv2_recover_page_fault(u32 tid) {
    std::lock_guard<std::mutex> lk(g_pf_mtx);
    auto it = g_pf_waiting.find(tid);
    if (it == g_pf_waiting.end()) return (s32)CELL_EINVAL;
    it->second = true;
    g_pf_cv.notify_all();
    return 0;
}
SC(57, sys_ppu_thread_recover_page_fault) { RET(lv2_recover_page_fault(ARG32(0))); }

struct ShmBlock {
    u32 size;
    u32 mapped = 0;
    std::vector<u8> backing;  // contents while unmapped
};
static std::mutex g_shm_mtx;
static std::map<u32, ShmBlock> g_shm;
static u32 g_next_shm = 0x24000001;
s32 lv2_mmapper_allocate_shared(u64 size, u32* mem_id) {
    if (!vm::user_charge((u32)size)) return (s32)CELL_ENOMEM;
    std::lock_guard<std::mutex> lk(g_shm_mtx);
    u32 id = g_next_shm++;
    g_shm[id].size = (u32)size;
    *mem_id = id;
    return 0;
}
s32 lv2_mmapper_free_shared(u32 id) {
    std::lock_guard<std::mutex> lk(g_shm_mtx);
    auto it = g_shm.find(id);
    if (it == g_shm.end()) return (s32)CELL_ESRCH;
    if (it->second.mapped) return (s32)CELL_EBUSY;
    vm::user_release(it->second.size);
    g_shm.erase(it);
    return 0;
}
s32 lv2_mmapper_map(u32 addr, u32 id, u64 flags) {
    (void)flags;
    std::lock_guard<std::mutex> lk(g_shm_mtx);
    auto it = g_shm.find(id);
    if (it == g_shm.end()) return (s32)CELL_ESRCH;
    if (it->second.mapped) return (s32)CELL_EBUSY;
    if (!vm::commit(addr, it->second.size)) return (s32)CELL_EINVAL;
    if (it->second.backing.size()) memcpy(vm_ptr(addr), it->second.backing.data(), it->second.size);
    else memset(vm_ptr(addr), 0, it->second.size);
    it->second.mapped = addr;
    LOGI("mmapper map %08x (+%x) mem %08x", addr, it->second.size, id);
    return 0;
}
s32 lv2_mmapper_unmap(u32 addr, u32* id_out) {
    std::lock_guard<std::mutex> lk(g_shm_mtx);
    for (auto& kv : g_shm) {
        if (kv.second.mapped == addr) {
            kv.second.backing.assign(vm_ptr(addr), vm_ptr(addr) + kv.second.size);
            vm::decommit(addr, kv.second.size);
            kv.second.mapped = 0;
            if (id_out) *id_out = kv.first;
            return 0;
        }
    }
    return (s32)CELL_EINVAL;
}
SC(332, sys_mmapper_allocate_shared_memory) {
    u32 id = 0;
    s32 r = lv2_mmapper_allocate_shared(ARG(1), &id);
    if (!r) put32(ARG32(3), id);
    RET(r);
}
SC(329, sys_mmapper_free_shared_memory) { RET(lv2_mmapper_free_shared(ARG32(0))); }
SC(334, sys_mmapper_map_shared_memory) { RET(lv2_mmapper_map(ARG32(0), ARG32(1), ARG(2))); }
SC(335, sys_mmapper_unmap_shared_memory) {
    u32 id = 0;
    s32 r = lv2_mmapper_unmap(ARG32(0), &id);
    put32(ARG32(1), id);
    RET(r);
}

// ---- tty ---------------------------------------------------------------------------------------------------
SC(402, sys_tty_read) {
    put32(ARG32(3), 0);
    RET(0);
}
SC(403, sys_tty_write) {
    u32 len = (u32)ARG(2);
    std::string s((const char*)vm_ptr(ARG32(1)), len);
    while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
    if (!s.empty()) LOGI("TTY: %s", s.c_str());
    put32(ARG32(3), len);
    RET(0);
}

// ---- file system --------------------------------------------------------------------------------------------
void write_fs_stat(u32 a, const vfs::Stat& st) {
    vm_w32(a + 0, st.is_dir ? 0x41FF : 0x81FF);  // S_IFDIR|0777 / S_IFREG|0777
    vm_w32(a + 4, 0);
    vm_w32(a + 8, 0);
    vm_w64(a + 12, st.atime);
    vm_w64(a + 20, st.mtime);
    vm_w64(a + 28, st.ctime);
    vm_w64(a + 36, st.size);
    vm_w64(a + 44, 4096);
}
SC(801, sys_fs_open) {
    std::string p = vm_str(ARG32(0));
    u32 fd = 0;
    s32 r = vfs::open(p, (u32)ARG(1), &fd);
    LOGI("sys_fs_open(%s, 0x%x) -> %d (%x)", p.c_str(), (u32)ARG(1), fd, r);
    if (!r) put32(ARG32(2), fd);
    RET(r);
}
SC(802, sys_fs_read) {
    u64 n = 0;
    s32 r = vfs::read(ARG32(0), vm_ptr(ARG32(1)), ARG(2), &n);
    put64(ARG32(3), n);
    RET(r);
}
SC(803, sys_fs_write) {
    u64 n = 0;
    s32 r = vfs::write(ARG32(0), vm_ptr(ARG32(1)), ARG(2), &n);
    put64(ARG32(3), n);
    RET(r);
}
SC(804, sys_fs_close) { RET(vfs::close(ARG32(0))); }
SC(805, sys_fs_opendir) {
    u32 fd = 0;
    s32 r = vfs::opendir(vm_str(ARG32(0)), &fd);
    if (!r) put32(ARG32(1), fd);
    RET(r);
}
SC(806, sys_fs_readdir) {
    std::string name;
    bool dir = false, end = false;
    s32 r = vfs::readdir(ARG32(0), &name, &dir, &end);
    u32 de = ARG32(1);
    if (!r && !end) {
        vm_w8(de, dir ? 1 : 2);
        vm_w8(de + 1, (u8)std::min<size_t>(name.size(), 255));
        vm_wstr(de + 2, name, 256);
        put64(ARG32(2), 258);
    } else {
        put64(ARG32(2), 0);
    }
    RET(r);
}
SC(807, sys_fs_closedir) { RET(vfs::closedir(ARG32(0))); }
SC(808, sys_fs_stat) {
    vfs::Stat st;
    s32 r = vfs::stat(vm_str(ARG32(0)), &st);
    if (!r) write_fs_stat(ARG32(1), st);
    RET(r);
}
SC(809, sys_fs_fstat) {
    vfs::Stat st;
    s32 r = vfs::fstat(ARG32(0), &st);
    if (!r) write_fs_stat(ARG32(1), st);
    RET(r);
}
SC(811, sys_fs_mkdir) { RET(vfs::mkdir(vm_str(ARG32(0)))); }
SC(812, sys_fs_rename) { RET(vfs::rename(vm_str(ARG32(0)), vm_str(ARG32(1)))); }
SC(813, sys_fs_rmdir) { RET(vfs::rmdir(vm_str(ARG32(0)))); }
SC(814, sys_fs_unlink) { RET(vfs::unlink(vm_str(ARG32(0)))); }
SC(817, sys_fs_fcntl) { RET(0); }
SC(818, sys_fs_lseek) {
    u64 pos = 0;
    s32 r = vfs::lseek(ARG32(0), (s64)ARG(1), ARG32(2), &pos);
    put64(ARG32(3), pos);
    RET(r);
}
SC(820, sys_fs_fsync) { RET(0); }
SC(821, sys_fs_fget_block_size) {
    put64(ARG32(1), 4096);
    put64(ARG32(2), 4096);
    RET(0);
}
SC(822, sys_fs_get_block_size) {
    put64(ARG32(1), 4096);
    put64(ARG32(2), 4096);
    RET(0);
}
SC(831, sys_fs_truncate) { RET(vfs::truncate(vm_str(ARG32(0)), ARG(1))); }
SC(832, sys_fs_ftruncate) { RET(vfs::ftruncate(ARG32(0), ARG(1))); }
