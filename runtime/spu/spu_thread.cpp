// SPU channels, MFC DMA/atomics, stop-and-signal, SPU thread groups and their LV2 syscalls.
#include <algorithm>
#include <map>
#include <windows.h>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "lv2/lv2.h"
#include "lv2/syscalls.h"
#include "rsx/rsx.h"
#include "spu/spu_channels.h"

void debug_watch_arm(u32 lo, u32 len);  // main.cpp (debug write watch)

namespace spu {

static std::mutex g_groups_mtx;
static std::map<u32, Group*> g_groups;
static std::map<u32, Thread*> g_threads;
static u32 g_next_group = 0x04000100, g_next_thread = 0x02000000;

static std::mutex g_line_locks[1024];
std::mutex& line_lock(u32 ea) { return g_line_locks[(ea >> 7) & 1023]; }

static Thread* thread_get(u32 id) {
    std::lock_guard<std::mutex> lk(g_groups_mtx);
    auto it = g_threads.find(id);
    return it == g_threads.end() ? nullptr : it->second;
}
static Group* group_get(u32 id) {
    std::lock_guard<std::mutex> lk(g_groups_mtx);
    auto it = g_groups.find(id);
    return it == g_groups.end() ? nullptr : it->second;
}

// ---- effective address resolution ------------------------------------------------------
u8* ea_ptr(Thread& t, u32 ea, u32 size) {
    if (ea >= THREAD_BASE && ea < THREAD_BASE + 16 * THREAD_OFFSET) {
        u32 idx = (ea - THREAD_BASE) / THREAD_OFFSET, off = (ea - THREAD_BASE) % THREAD_OFFSET;
        if (t.group && idx < t.group->threads.size() && t.group->threads[idx] && off + size <= LS_SIZE) {
            if (t.group->threads[idx] == &t) ls_written(t, off, size);  // (also for reads: harmless, just re-checks)
            else ls_written_foreign(*t.group->threads[idx], off, size);
            return t.group->threads[idx]->ls + off;
        }
        fatal("SPU DMA to SPU window %08x (+%x) not supported", ea, size);
    }
    return g_mem + ea;
}

void write_snr(Thread& t, int which, u32 value) {
    {
        std::lock_guard<std::mutex> lk(t.mtx);
        if (t.snr_or[which]) t.snr[which] |= value;
        else t.snr[which] = value;
    }
    t.cv.notify_all();
}

bool write_in_mbox(Thread& t, u32 value) {
    {
        std::lock_guard<std::mutex> lk(t.mtx);
        if (t.in_mbox.size() >= 4) return false;
        t.in_mbox.push_back(value);
    }
    t.cv.notify_all();
    return true;
}

// ---- events ------------------------------------------------------------------------------
static u32 dec_value(Thread& t) {
    if (!t.dec_running) return t.dec_start;
    u64 elapsed = ppu_mftb() - t.dec_start_tb;
    return t.dec_start - (u32)elapsed;
}

void update_events(Thread& t) {
    // caller holds t.mtx
    if (!t.in_mbox.empty()) t.event_stat |= EV_MB;
    if (t.snr[0]) t.event_stat |= EV_S1;
    if (t.snr[1]) t.event_stat |= EV_S2;
    if (t.resv_valid && (t.event_mask & EV_LR)) {
        if (memcmp(g_mem + t.resv_addr, t.resv_data, 128) != 0) {
            t.resv_valid = false;
            t.event_stat |= EV_LR;
        }
    }
    if ((t.event_mask & EV_TM) && t.dec_running && (s32)dec_value(t) < 0) t.event_stat |= EV_TM;
}

// Threads blocked on an event read while holding a lock-line reservation. SPURS hands every job over
// by writing such a line; a waiter woken only by its poll (about 1 ms on Windows, whatever the
// requested timeout) stalls each hand-over, so atomic writes to a waited-on line wake it directly.
static std::mutex g_lrw_mtx;
static std::vector<Thread*> g_lr_waiters;
static std::atomic<int> g_lr_count{0};

void notify_line_written(u32 line) {
    if (!g_lr_count.load(std::memory_order_acquire)) return;
    Thread* wake[16];
    int n = 0;
    {
        std::lock_guard<std::mutex> lk(g_lrw_mtx);
        for (Thread* w : g_lr_waiters)
            if (w->resv_addr == line && n < 16) wake[n++] = w;
    }
    static const bool ct = getenv("GT6_COMPOSITE_TIMING") != nullptr;
    if (ct && n) {  // debug: the first direct wake of a waiting SPU after the 3D readback
        u64 now = host_time_us(), prev = rsx::g_gcm.comp_first_notify.load();
        if (now >= rsx::g_gcm.readback_us)
            while (now < prev && !rsx::g_gcm.comp_first_notify.compare_exchange_weak(prev, now)) {}
    }
    for (int i = 0; i < n; i++) {  // (registration never holds a thread's mtx, so this order is safe)
        std::lock_guard<std::mutex> lk(wake[i]->mtx);
        wake[i]->cv.notify_all();
    }
}

namespace {
struct LrWaiter {
    Thread* t;
    explicit LrWaiter(Thread* t_) : t(t_) {
        std::lock_guard<std::mutex> lk(g_lrw_mtx);
        g_lr_waiters.push_back(t);
        g_lr_count++;
    }
    ~LrWaiter() {
        std::lock_guard<std::mutex> lk(g_lrw_mtx);
        for (size_t i = 0; i < g_lr_waiters.size(); i++)
            if (g_lr_waiters[i] == t) {
                g_lr_waiters.erase(g_lr_waiters.begin() + i);
                break;
            }
        g_lr_count--;
    }
};
}  // namespace

// Block on the thread's condition with periodic polling (memory-driven events need polling).
// (libc++ truncates a condition variable timeout to whole ms and computes it after taking the clock,
// so anything up to 1 ms returns at once and the wait would burn a core: 2 ms is the shortest timeout
// that really sleeps, about 1 ms. Race fps is the same as with busy polling.)
template <class P>
static bool wait_until(Thread& t, std::unique_lock<std::mutex>& lk, P ready) {
    int spins = 0;
    while (!ready()) {
        if (t.stop_requested) return false;
        if (++spins < 64) {
            lk.unlock();
            SwitchToThread();
            lk.lock();
        } else {
            t.cv.wait_for(lk, std::chrono::milliseconds(2));
        }
    }
    return true;
}

// ---- MFC (transfers complete synchronously; only stalled DMA lists keep a tag busy) -------------
// Process list elements until the list ends or an element with stall-and-notify set completes;
// then the tag stays busy, its bit is raised in the list stall status and the SN event fires.
// A DMA put that reaches the RSX label area (GT6's SPUs release GPU semaphores this way).
// Debug: GT6_PUT_SCAN=<hex word>[@<seconds>][:<lo>-<hi>]: log DMA puts whose data holds that 32-bit
// word (into that address range), with the SPU, the local store address and the words around it.
// GT6_GET_SCAN: the same for gets (data the SPUs read from main memory).
static void put_scan(const Thread& t, u32 ea, u32 lsa, u32 size, bool get = false) {
    static const char* put_spec = getenv("GT6_PUT_SCAN");
    static const char* get_spec = getenv("GT6_GET_SCAN");
    if (get ? !get_spec : !put_spec) return;
    if (get) {
        static const u32 gword = (u32)strtoul(get_spec, nullptr, 16);
        static const u64 gfrom = strchr(get_spec, '@') ? (u64)(atof(strchr(get_spec, '@') + 1) * 1e6) : 0;
        static const u64 gt0 = host_time_us();
        static std::atomic<int> glogged{0};
        static const int gcap = getenv("GT6_GET_SCAN_ALL") ? 600 : 60;
        if (glogged.load() >= gcap || host_time_us() - gt0 < gfrom) return;
        if (!gword) {  // GT6_GET_SCAN=0[@secs]:lo-hi: every get from the range (two per SPU program counter)
            static const u32 glo = strchr(get_spec, ':') ? (u32)strtoul(strchr(get_spec, ':') + 1, nullptr, 16) : 0;
            static const u32 ghi = strchr(get_spec, '-') ? (u32)strtoul(strchr(get_spec, '-') + 1, nullptr, 16) : 0xFFFFFFFF;
            if (ea + size <= glo || ea >= ghi) return;
            static std::mutex gmtx;
            static std::map<u32, int> gseen;
            std::lock_guard<std::mutex> lk(gmtx);
            static const int per_pc = getenv("GT6_GET_SCAN_ALL") ? 1000 : 2;
            if (gseen[t.pc]++ >= per_pc) return;
            glogged++;
            LOGI("get scan: get %08x+%x into ls %05x by SPU '%s' pc %05x", ea, size, lsa, t.name.c_str(), t.pc);
            static const char* lsd = getenv("GT6_LS_DUMP");
            static bool dumped = false;
            if (lsd && !dumped) {
                dumped = true;
                char name[512];
                snprintf(name, sizeof(name), "%s_get_%05x.bin", lsd, t.pc);
                if (FILE* f = fopen(name, "wb")) {
                    fwrite(t.ls, 1, 0x40000, f);
                    fclose(f);
                }
            }
            return;
        }
        for (u32 o = (4 - (ea & 3)) & 3; o + 16 <= size; o += 4) {
            // four in a row: a vector of them, not a stray word
            if (vm_r32(ea + o) != gword || vm_r32(ea + o + 4) != gword || vm_r32(ea + o + 8) != gword ||
                vm_r32(ea + o + 12) != gword)
                continue;
            if (glogged++ >= 60) return;
            std::string ctx;
            for (int k = -6; k <= 5; k++) {
                u32 a = ea + o + 4 * k;
                char b[16];
                snprintf(b, sizeof(b), k == 0 ? " [%08x]" : " %08x", a >= ea && a + 4 <= ea + size ? vm_r32(a) : 0u);
                ctx += b;
            }
            LOGI("get scan: %08x at %08x (get %08x+%x into ls %05x) by SPU '%s' pc %05x:%s", gword, ea + o, ea, size,
                 (lsa + o) & 0x3FFFF, t.name.c_str(), t.pc, ctx.c_str());
            // GT6_GET_SCAN_WATCH=<block size hex>: watch who writes the first such block read whole
            static const char* gw = getenv("GT6_GET_SCAN_WATCH");
            if (gw && size == (u32)strtoul(gw, nullptr, 16)) debug_watch_arm(ea + o, 16);
            return;
        }
        return;
    }
    const char* spec = put_spec;
    static const u32 word = (u32)strtoul(spec, nullptr, 16);
    static const u64 from = strchr(spec, '@') ? (u64)(atof(strchr(spec, '@') + 1) * 1e6) : 0;
    static const u32 lo = strchr(spec, ':') ? (u32)strtoul(strchr(spec, ':') + 1, nullptr, 16) : 0;
    static const u32 hi = strchr(spec, '-') ? (u32)strtoul(strchr(spec, '-') + 1, nullptr, 16) : 0xFFFFFFFF;
    static const u64 t0 = host_time_us();
    static std::atomic<int> logged{0};
    if (logged.load() >= 60 || host_time_us() - t0 < from || ea + size <= lo || ea >= hi) return;
    if (!word) {  // GT6_PUT_SCAN=0: every put into the range (one line per SPU program counter)
        static std::mutex mtx;
        static std::map<u32, int> seen;
        std::lock_guard<std::mutex> lk(mtx);
        if (seen[t.pc]++ >= 2) return;
        logged++;
        LOGI("put scan: put %08x+%x from ls %05x by SPU '%s' pc %05x: %08x %08x %08x %08x", ea, size, lsa, t.name.c_str(),
             t.pc, vm_r32(ea), vm_r32(ea + 4), vm_r32(ea + 8), vm_r32(ea + 12));
        static const char* lsd0 = getenv("GT6_LS_DUMP");
        static bool dumped0 = false;
        if (lsd0 && !dumped0) {
            dumped0 = true;
            char name[512];
            snprintf(name, sizeof(name), "%s_put_%05x.bin", lsd0, t.pc);
            if (FILE* f = fopen(name, "wb")) {
                fwrite(t.ls, 1, 0x40000, f);
                fclose(f);
            }
        }
        return;
    }
    for (u32 o = (4 - (ea & 3)) & 3; o + 4 <= size; o += 4) {
        if (vm_r32(ea + o) != word) continue;
        if (logged++ >= 60) return;
        std::string ctx;
        for (int k = -6; k <= 5; k++) {
            u32 a = ea + o + 4 * k;
            char b[16];
            snprintf(b, sizeof(b), k == 0 ? " [%08x]" : " %08x", a >= ea && a + 4 <= ea + size ? vm_r32(a) : 0u);
            ctx += b;
        }
        LOGI("put scan: %08x at %08x (put %08x+%x from ls %05x) by SPU '%s' pc %05x:%s", word, ea + o, ea, size,
             (lsa + o) & 0x3FFFF, t.name.c_str(), t.pc, ctx.c_str());
        // GT6_LS_DUMP=<file prefix>: the local store at the first hit, for reading the SPU code
        static const char* lsd = getenv("GT6_LS_DUMP");
        static std::atomic<bool> ls_dumped{false};
        if (lsd && !ls_dumped.exchange(true)) {
            char name[512];
            snprintf(name, sizeof(name), "%s_%05x.bin", lsd, t.pc);
            if (FILE* f = fopen(name, "wb")) {
                fwrite(t.ls, 1, 0x40000, f);
                fclose(f);
                LOGI("put scan: local store saved as %s", name);
            }
        }
        o += 12;  // one hit per vector
    }
}

static inline void put_done(u32 ea, u32 size) {
    if (ea < rsx::LABEL_ADDR + 0x1000 && ea + size > rsx::LABEL_ADDR) rsx::label_written();
}

static void run_list(Thread& t, u32 tag) {
    Thread::StalledList& sl = t.stalled[tag];
    while (sl.index < sl.count) {
        u32 a = sl.list + sl.index * 8;
        u16 sb = (u16)(t.ls[a] << 8 | t.ls[a + 1]);
        u16 ts = (u16)(t.ls[a + 2] << 8 | t.ls[a + 3]) & 0x7FFF;
        u32 eal = (u32)t.ls[a + 4] << 24 | (u32)t.ls[a + 5] << 16 | (u32)t.ls[a + 6] << 8 | t.ls[a + 7];
        sl.index++;
        if (ts) {
            u32 l = (sl.lsa | (eal & 0xF)) & 0x3FFFF;
            if (sl.put) {
                memcpy(ea_ptr(t, eal, ts), t.ls + l, ts);
                put_done(eal, ts);
                put_scan(t, eal, l, ts);
            } else {
                memcpy(t.ls + l, ea_ptr(t, eal, ts), ts);
                ls_written(t, l, ts);
                put_scan(t, eal, l, ts, true);
            }
            sl.lsa += (ts + 15) & ~15u;
        }
        if (sb & 0x8000) {  // stall and notify
            static std::atomic<int> logged{0};
            if (logged++ < 10) LOGI("SPU %08x: DMA list tag %u stalled after element %u/%u", t.id, tag, sl.index, sl.count);
            std::lock_guard<std::mutex> lk(t.mtx);
            t.tag_busy |= 1u << tag;
            t.list_stall_stat |= 1u << tag;
            t.event_stat |= EV_SN;
            t.cv.notify_all();
            return;
        }
    }
    sl.active = false;
    std::lock_guard<std::mutex> lk(t.mtx);
    t.tag_busy &= ~(1u << tag);
}

// PUTLLC body: store the line `src` over `dst` only if it still equals `expected`. Other SPUs
// and PPU conditional stores are excluded by the line lock, but PPU plain stores take no lock,
// so the changed words are written with 8-byte CAS (a plain store that lands first makes it
// fail instead of being overwritten) and the unchanged words are re-checked afterwards; on any
// mismatch the words already written are put back and the reservation fails.
static bool line_store_conditional(u8* dst, const u8* expected, const u8* src) {
    u64* d = (u64*)dst;
    const u64* e = (const u64*)expected;
    const u64* s = (const u64*)src;
    int written[16], nw = 0;
    auto undo = [&] {
        for (int k = 0; k < nw; k++) {
            u64 cur = s[written[k]];
            __atomic_compare_exchange_n(&d[written[k]], &cur, e[written[k]], false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        }
    };
    for (int i = 0; i < 16; i++) {
        if (s[i] == e[i]) continue;
        u64 cur = e[i];
        if (!__atomic_compare_exchange_n(&d[i], &cur, s[i], false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
            undo();
            return false;
        }
        written[nw++] = i;
    }
    for (int i = 0; i < 16; i++)
        if (s[i] == e[i] && __atomic_load_n(&d[i], __ATOMIC_SEQ_CST) != e[i]) {
            undo();
            return false;
        }
    return true;
}

// (diagnostics: failed and succeeded conditional stores and line loads are counted per thread, Thread::st_putllc / st_getllar)
std::atomic<u64> g_xf_slow{0};
static std::mutex g_xf_sample_mtx;
static std::map<u64, u32> g_xf_samples;  // SPU name hash << 20 | pc -> hits
static std::map<u64, std::string> g_xf_sample_names;
void xf_sample() {
    Thread* t = current();
    if (!t) return;
    u64 h = std::hash<std::string>()(t->name) & 0xFFFFFFFFFFFull;
    std::lock_guard<std::mutex> lk(g_xf_sample_mtx);
    g_xf_samples[h << 20 | t->pc]++;
    g_xf_sample_names[h] = t->name;
}
void xf_sample_report() {
    std::lock_guard<std::mutex> lk(g_xf_sample_mtx);
    if (g_xf_samples.empty()) return;
    std::vector<std::pair<u32, u64>> v;
    for (auto& kv : g_xf_samples) v.push_back({kv.second, kv.first});
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string s;
    for (size_t i = 0; i < v.size() && i < 8; i++) {
        char b[96];
        snprintf(b, sizeof(b), " %s@%05x:%u", g_xf_sample_names[v[i].second >> 20].c_str(), (u32)(v[i].second & 0xFFFFF),
                 v[i].first);
        s += b;
    }
    LOGI("SPU extended-range lanes by block (samples):%s", s.c_str());
    g_xf_samples.clear();
}

// Debug: GT6_SPU_FRAMETRACE=<secs>: every MFC command, event wait and stop of all SPUs for 25 ms from
// the first 3D readback after <secs>, written to spu_frametrace.txt (times in us after the readback).
enum : u32 { FT_WAIT = 0x100, FT_WOKE, FT_MBOX, FT_MBOX_GOT, FT_STOP, FT_MARK = 0x200 };
struct FtEvent {
    u64 t;
    const char* who;
    u32 op, ea, size, lsa, pc;
};
static const char* g_ft_spec = getenv("GT6_SPU_FRAMETRACE");
static FtEvent g_ft[1 << 18];
static std::atomic<u32> g_ft_n{0};
static std::atomic<u64> g_ft_rb{0};
static std::atomic<bool> g_ft_dumped{false};

static void ft_dump(u64 rb) {
    u32 n = std::min<u32>(g_ft_n.load(), 1 << 18);
    std::vector<FtEvent> ev(g_ft, g_ft + n);
    std::stable_sort(ev.begin(), ev.end(), [](const FtEvent& a, const FtEvent& b) { return a.t < b.t; });
    FILE* f = fopen("spu_frametrace.txt", "w");
    if (!f) return;
    for (const FtEvent& e : ev) {
        const char* name;
        char buf[32];
        switch (e.op) {
        case FT_WAIT: name = "wait events"; break;
        case FT_WOKE: name = "woke"; break;
        case FT_MBOX: name = "wait mbox"; break;
        case FT_MBOX_GOT: name = "mbox"; break;
        case FT_STOP: name = "stop"; break;
        case 0xD0: name = "getllar"; break;
        case 0xB4: name = "putllc"; break;
        case 0xB0: case 0xB8: name = "putlluc"; break;
        default:
            if (e.op >= FT_MARK) {
                static const char* const marks[] = {"?", "callback", "callback end", "ppu atomic", "label", "user cmd"};
                u32 w = e.op - FT_MARK;
                if (w >= 0x2000) snprintf(buf, sizeof(buf), "syscall %u ret", w - 0x2000);
                else if (w >= 0x1000) snprintf(buf, sizeof(buf), "syscall %u", w - 0x1000);
                else snprintf(buf, sizeof(buf), "%s", w < 6 ? marks[w] : "?");
            } else snprintf(buf, sizeof(buf), e.op >= 0x40 && e.op < 0x50 ? "get%02x" : e.op < 0x40 ? "put%02x" : "mfc%02x", e.op);
            name = buf;
        }
        fprintf(f, "%9.1f %-24s pc %05x %-12s ea %08x size %x lsa %05x\n", (double)(e.t - rb), e.who,
                e.pc, name, e.ea, e.size, e.lsa);
    }
    fclose(f);
    LOGI("SPU frame trace: %u events written to spu_frametrace.txt", n);
}

static void ft_rec_raw(const char* who, u32 op, u32 ea, u32 size, u32 lsa, u32 pc) {
    if (!g_ft_spec) return;
    static const u64 from = host_time_us() + (u64)(atof(g_ft_spec) * 1e6);
    u64 rb = g_ft_rb.load(std::memory_order_relaxed);
    if (!rb) {
        u64 r = rsx::g_gcm.readback_us;
        if (r < from) return;
        g_ft_rb.compare_exchange_strong(rb, r);
        rb = g_ft_rb.load();
    }
    u64 now = host_time_us();
    if (now < rb) return;
    if (now >= rb + 25000) {
        if (!g_ft_dumped.exchange(true)) ft_dump(rb);
        return;
    }
    u32 i = g_ft_n++;
    if (i < (1u << 18)) g_ft[i] = {now, who, op, ea, size, lsa, pc};
}
static void ft_rec(const Thread& t, u32 op, u32 ea, u32 size, u32 lsa) { ft_rec_raw(t.name.c_str(), op, ea, size, lsa, t.pc); }
// Events from outside the SPUs (`who` must stay valid; they print as "mark <what>")
void frametrace_mark(const char* who, u32 what, u32 a, u32 b) { ft_rec_raw(who, FT_MARK + what, a, b, 0, 0); }

static void do_mfc(Thread& t, u32 cmd) {
    u32 op = cmd & 0xFF;
    {
        static std::atomic<int> logged{0};
        if (t.index == 0 && t.group && t.group->num == 5 && t.list_stall_stat == 0 && logged++ < 0)
            LOGI("SPU %08x MFC cmd %02x lsa %05x ea %08x size %x tag %u", t.id, op, t.mfc_lsa, t.mfc_eal, t.mfc_size, t.mfc_tag);
    }
    u32 lsa = t.mfc_lsa & 0x3FFFF, ea = t.mfc_eal, size = t.mfc_size;
    if (g_ft_spec && op != 0xB4) ft_rec(t, op, ea, size, lsa);
    switch (op) {
    case 0x20: case 0x21: case 0x22: case 0x28: case 0x29: case 0x2A: case 0x30: case 0x31: case 0x32:  // PUT*
        {  // debug: GT6_DROP_PUT=<lo>-<hi>: puts starting in that range are skipped
            static const char* dp = getenv("GT6_DROP_PUT");
            static const u32 dlo = dp ? (u32)strtoul(dp, nullptr, 16) : 1, dhi = dp && strchr(dp, '-') ? (u32)strtoul(strchr(dp, '-') + 1, nullptr, 16) : 0;
            if (ea >= dlo && ea < dhi) {
                static std::atomic<int> logged{0};
                if (logged++ < 10) LOGI("SPU '%s' pc %05x: put %08x+%x from ls %05x dropped (GT6_DROP_PUT)", t.name.c_str(), t.pc, ea, size, lsa);
                return;
            }
        }
        if (size) {
            memcpy(ea_ptr(t, ea, size), t.ls + lsa, size);
            put_done(ea, size);
            put_scan(t, ea, lsa, size);
            static const bool ct = getenv("GT6_COMPOSITE_TIMING") != nullptr;
            if (ct && ea >= 0xC0000000u && ea < 0xC1000000u) {  // a row of the final image
                u64 now = host_time_us(), prev = rsx::g_gcm.comp_last_put.load();
                while (now > prev && !rsx::g_gcm.comp_last_put.compare_exchange_weak(prev, now)) {}
            }
        }
        return;
    case 0x40: case 0x41: case 0x42: case 0x48: case 0x49: case 0x4A:  // GET*
        {
            static const bool ct = getenv("GT6_COMPOSITE_TIMING") != nullptr;
            if (ct && size && ea >= 0x602A0000u && ea < 0x60390000u) {  // a row of the 3D frame copy
                u64 now = host_time_us(), prev = rsx::g_gcm.comp_first_get.load();
                while (now < prev && !rsx::g_gcm.comp_first_get.compare_exchange_weak(prev, now)) {}
            }
        }
        if (size) {
            memcpy(t.ls + lsa, ea_ptr(t, ea, size), size);
            ls_written(t, lsa, size);
            put_scan(t, ea, lsa, size, true);
        }
        return;
    case 0x24: case 0x25: case 0x26: case 0x44: case 0x45: case 0x46: {  // PUTL* / GETL*
        Thread::StalledList& sl = t.stalled[t.mfc_tag & 31];
        sl.active = true;
        sl.put = op < 0x40;
        sl.list = t.mfc_eal & 0x3FFF8;
        sl.index = 0;
        sl.count = size / 8;
        sl.lsa = lsa;
        run_list(t, t.mfc_tag & 31);
        return;
    }
    case 0xD0: {  // GETLLAR
        u32 line = ea & ~127u;
        {
            std::lock_guard<std::mutex> lk(line_lock(line));
            memcpy(t.resv_data, g_mem + line, 128);
        }
        memcpy(t.ls + (lsa & 0x3FF80), t.resv_data, 128);
        ls_written(t, lsa & 0x3FF80, 128);
        t.resv_valid = true;
        t.resv_addr = line;
        t.atomic_stat = 4;
        t.st_getllar++;
        return;
    }
    case 0xB4: {  // PUTLLC
        u32 line = ea & ~127u;
        bool ok = false;
        if (t.resv_valid && t.resv_addr == line) {
            std::lock_guard<std::mutex> lk(line_lock(line));
            if (memcmp(g_mem + line, t.resv_data, 128) == 0)
                ok = line_store_conditional(g_mem + line, t.resv_data, t.ls + (lsa & 0x3FF80));
        }
        t.resv_valid = false;
        t.atomic_stat = ok ? 0 : 1;
        t.st_putllc[ok]++;
        if (g_ft_spec) ft_rec(t, op, ea, ok, lsa);  // size column: 1 = stored
        if (ok) notify_line_written(line);
        return;
    }
    case 0xB0: case 0xB8: {  // PUTLLUC / PUTQLLUC
        u32 line = ea & ~127u;
        {
            std::lock_guard<std::mutex> lk(line_lock(line));
            memcpy(g_mem + line, t.ls + (lsa & 0x3FF80), 128);
        }
        if (t.resv_valid && t.resv_addr == line) t.resv_valid = false;
        if (op == 0xB0) t.atomic_stat = 2;
        notify_line_written(line);
        return;
    }
    case 0xA0: case 0xA1: case 0xA2: {  // SNDSIG
        u32 v = (u32)t.ls[lsa & 0x3FFFC] << 24 | (u32)t.ls[(lsa & 0x3FFFC) + 1] << 16 |
                (u32)t.ls[(lsa & 0x3FFFC) + 2] << 8 | t.ls[(lsa & 0x3FFFC) + 3];
        if (ea >= THREAD_BASE && ea < THREAD_BASE + 16 * THREAD_OFFSET) {
            u32 idx = (ea - THREAD_BASE) / THREAD_OFFSET, off = (ea - THREAD_BASE) % THREAD_OFFSET;
            if (t.group && idx < t.group->threads.size() && t.group->threads[idx]) {
                if (off == SNR1_OFFSET) write_snr(*t.group->threads[idx], 0, v);
                else if (off == SNR2_OFFSET) write_snr(*t.group->threads[idx], 1, v);
                return;
            }
        }
        LOGW("SPU sndsig to %08x ignored", ea);
        return;
    }
    case 0xC0: case 0xC8: case 0xCC:  // BARRIER / EIEIO / SYNC
        return;
    default:
        fatal("SPU: unknown MFC command %02x (lsa %05x ea %08x size %x)", op, lsa, ea, size);
    }
}

// ---- channels ---------------------------------------------------------------------------------
enum {
    SPU_RdEventStat = 0, SPU_WrEventMask = 1, SPU_WrEventAck = 2, SPU_RdSigNotify1 = 3, SPU_RdSigNotify2 = 4,
    SPU_WrDec = 7, SPU_RdDec = 8, SPU_RdEventMask = 11, SPU_RdMachStat = 13, SPU_WrSRR0 = 14, SPU_RdSRR0 = 15,
    MFC_LSA = 16, MFC_EAH = 17, MFC_EAL = 18, MFC_Size = 19, MFC_TagID = 20, MFC_Cmd = 21, MFC_WrTagMask = 22,
    MFC_WrTagUpdate = 23, MFC_RdTagStat = 24, MFC_RdListStallStat = 25, MFC_WrListStallAck = 26,
    MFC_RdAtomicStat = 27, SPU_WrOutMbox = 28, SPU_RdInMbox = 29, SPU_WrOutIntrMbox = 30,
};

u32 read_channel(Thread& t, u32 ch) {
    // Channels only this SPU's own thread changes need no lock; they are read after every DMA.
    switch (ch) {
    case MFC_RdTagStat:
        if (!t.tag_busy) return t.tag_mask;  // transfers complete at once unless a list is stalled
        break;
    case MFC_RdAtomicStat: {
        u32 v = t.atomic_stat;
        t.atomic_stat = 0;
        return v;
    }
    case SPU_RdDec: return dec_value(t);
    case SPU_RdEventMask: return t.event_mask;
    case SPU_RdMachStat: return 1;
    case SPU_RdSRR0: return t.srr0;
    default: break;
    }
    struct ChMark {
        Thread& t;
        ChMark(Thread& t_, u32 c) : t(t_) { t.waiting_ch = (int)c; }
        ~ChMark() { t.waiting_ch = -1; }
    } mark(t, ch);
    std::unique_lock<std::mutex> lk(t.mtx);
    switch (ch) {
    case SPU_RdEventStat: {
        u32 v = 0;
        update_events(t);
        v = t.event_stat & t.event_mask;
        if (v) return v;
        // about to block: with a reservation, register for wake-ups on writes to its line
        // (registration must not hold t.mtx, see notify_line_written)
        bool lr = t.resv_valid && (t.event_mask & EV_LR);
        if (g_ft_spec) ft_rec(t, FT_WAIT, t.event_mask, lr, t.resv_addr);
        lk.unlock();
        std::unique_ptr<LrWaiter> reg(lr ? new LrWaiter(&t) : nullptr);
        lk.lock();
        bool ok = wait_until(t, lk, [&] { update_events(t); v = t.event_stat & t.event_mask; return v != 0; });
        if (g_ft_spec) ft_rec(t, FT_WOKE, v, 0, 0);
        lk.unlock();
        reg.reset();
        lk.lock();
        if (!ok) return 0;
        static std::atomic<int> logged{0};
        if ((v & EV_SN) && logged++ < 10) LOGI("SPU %08x: read event status %x (mask %x) at %05x", t.id, v, t.event_mask, t.pc);
        return v;
    }
    case SPU_RdSigNotify1:
    case SPU_RdSigNotify2: {
        int k = ch == SPU_RdSigNotify1 ? 0 : 1;
        if (!wait_until(t, lk, [&] { return t.snr[k] != 0; })) return 0;
        u32 v = t.snr[k];
        t.snr[k] = 0;
        t.event_stat &= k ? ~EV_S2 : ~EV_S1;
        return v;
    }
    case SPU_RdInMbox: {
        if (g_ft_spec && t.in_mbox.empty()) ft_rec(t, FT_MBOX, 0, 0, 0);
        if (!wait_until(t, lk, [&] { return !t.in_mbox.empty(); })) return 0;
        if (g_ft_spec) ft_rec(t, FT_MBOX_GOT, t.in_mbox.front(), 0, 0);
        u32 v = t.in_mbox.front();
        t.in_mbox.pop_front();
        if (t.in_mbox.empty()) t.event_stat &= ~EV_MB;
        return v;
    }
    case SPU_RdDec: return dec_value(t);
    case SPU_RdEventMask: return t.event_mask;
    case SPU_RdMachStat: return 1;
    case SPU_RdSRR0: return t.srr0;
    case MFC_RdTagStat: {
        // update 0 = immediate, 1 = any, 2 = all; stalled lists keep their tag busy
        u32 mask = t.tag_mask;
        if (t.tag_update == 1) {
            if (!wait_until(t, lk, [&] { return (mask & ~t.tag_busy) != 0 || !mask; })) return 0;
        } else if (t.tag_update == 2) {
            if (!wait_until(t, lk, [&] { return (mask & t.tag_busy) == 0; })) return 0;
        }
        return mask & ~t.tag_busy;
    }
    case MFC_RdListStallStat: {
        if (!wait_until(t, lk, [&] { return t.list_stall_stat != 0; })) return 0;
        u32 v = t.list_stall_stat;
        t.list_stall_stat = 0;
        return v;
    }
    case MFC_RdAtomicStat: {
        u32 v = t.atomic_stat;
        t.atomic_stat = 0;
        return v;
    }
    default:
        LOGW("SPU: read from channel %u", ch);
        return 0;
    }
}

u32 channel_count(Thread& t, u32 ch) {
    switch (ch) {  // own-thread state: no lock
    case MFC_Cmd: return 16;
    case SPU_WrOutIntrMbox: return 1;
    case MFC_RdAtomicStat: return t.atomic_stat ? 1 : 0;
    case MFC_RdListStallStat: return t.list_stall_stat ? 1 : 0;
    case SPU_RdEventStat: case SPU_RdSigNotify1: case SPU_RdSigNotify2: case SPU_RdInMbox: case SPU_WrOutMbox: break;
    default: return 1;
    }
    std::lock_guard<std::mutex> lk(t.mtx);
    switch (ch) {
    case SPU_RdEventStat: update_events(t); return (t.event_stat & t.event_mask) ? 1 : 0;
    case SPU_RdSigNotify1: return t.snr[0] ? 1 : 0;
    case SPU_RdSigNotify2: return t.snr[1] ? 1 : 0;
    case SPU_RdInMbox: return (u32)t.in_mbox.size();
    case SPU_WrOutMbox: return t.out_mbox_full ? 0 : 1;
    case SPU_WrOutIntrMbox: return 1;
    case MFC_Cmd: return 16;
    case MFC_RdAtomicStat: return t.atomic_stat ? 1 : 0;
    case MFC_RdListStallStat: return t.list_stall_stat ? 1 : 0;
    default: return 1;
    }
}

static void send_event_protocol(Thread& t, u32 value);

void write_channel(Thread& t, u32 ch, u32 v) {
    switch (ch) {
    case SPU_WrEventMask: { std::lock_guard<std::mutex> lk(t.mtx); t.event_mask = v; return; }
    case SPU_WrEventAck: { std::lock_guard<std::mutex> lk(t.mtx); t.event_stat &= ~v; return; }
    case SPU_WrDec: { std::lock_guard<std::mutex> lk(t.mtx); t.dec_start = v; t.dec_start_tb = ppu_mftb(); t.dec_running = true; return; }
    case SPU_WrSRR0: t.srr0 = v & 0x3FFFC; return;
    case MFC_LSA: t.mfc_lsa = v; return;
    case MFC_EAH: t.mfc_eah = v; return;
    case MFC_EAL: t.mfc_eal = v; return;
    case MFC_Size: t.mfc_size = v & 0xFFFF; return;
    case MFC_TagID: t.mfc_tag = v & 0x1F; return;
    case MFC_Cmd: do_mfc(t, v); return;
    case MFC_WrTagMask: t.tag_mask = v; return;
    case MFC_WrTagUpdate: t.tag_update = v; return;
    case MFC_WrListStallAck: {
        u32 tag = v & 31;
        static std::atomic<int> logged{0};
        if (logged++ < 10) LOGI("SPU %08x: list stall ack tag %u at %05x", t.id, tag, t.pc);
        if (t.stalled[tag].active) run_list(t, tag);
        return;
    }
    case SPU_WrOutMbox: { std::lock_guard<std::mutex> lk(t.mtx); t.out_mbox = v; t.out_mbox_full = true; return; }
    case SPU_WrOutIntrMbox: send_event_protocol(t, v); return;
    default:
        LOGW("SPU: write %08x to channel %u", v, ch);
    }
}

static u32 pop_out_mbox(Thread& t) {
    std::lock_guard<std::mutex> lk(t.mtx);
    if (!t.out_mbox_full) LOGW("SPU %08x: out mailbox empty in kernel call", t.id);
    t.out_mbox_full = false;
    return t.out_mbox;
}

static void send_event_protocol(Thread& t, u32 value) {
    u32 code = value >> 24;
    if (code < 128) {  // sys_spu_thread_send_event (< 64, replies) / throw_event (64..127)
        u32 spup = code & 63;
        u32 data1 = pop_out_mbox(t);
        u32 q = t.port_queue[spup];
        s32 r = q ? lv2::equeue_push(q, lv2::Event{0xFFFFFFFF53505501ull, t.id, ((u64)spup << 32) | (value & 0xFFFFFF), data1})
                  : (s32)CELL_ENOTCONN;
        if (code < 64) write_in_mbox(t, (u32)r);
        return;
    }
    if (code == 128 || code == 192) {  // sys_event_flag_set_bit (/_impatient)
        u32 flag = pop_out_mbox(t);
        s32 r = lv2::eflag_set(flag, 1ull << (value & 63));
        if (code == 128) write_in_mbox(t, (u32)r);
        return;
    }
    LOGW("SPU %08x: unknown out-interrupt-mailbox request %08x", t.id, value);
}

// ---- thread / group lifecycle -------------------------------------------------------------
static void finish_thread(Thread& t);

bool stop_and_signal(Thread& t, u32 code) {
    if (g_ft_spec) ft_rec(t, FT_STOP, code, 0, 0);
    switch (code) {
    case 0x110:    // sys_spu_thread_receive_event
    case 0x111: {  // sys_spu_thread_tryreceive_event
        u32 spuq = pop_out_mbox(t);
        u32 q = 0;
        for (auto& b : t.bound_queues)
            if (b.first == spuq) q = b.second;
        if (!q) {
            write_in_mbox(t, CELL_EINVAL);
            return true;
        }
        lv2::Event ev{};
        s32 r;
        if (code == 0x110) {
            r = lv2::equeue_receive(q, &ev, 0);
        } else {
            u32 n = 0;
            r = lv2::equeue_tryreceive(q, &ev, 1, &n);
            if (!r && !n) r = (s32)CELL_EBUSY;
        }
        if (r) {
            write_in_mbox(t, (u32)r);
        } else {
            std::lock_guard<std::mutex> lk(t.mtx);
            t.in_mbox.push_back(0);
            t.in_mbox.push_back((u32)ev.data1);
            t.in_mbox.push_back((u32)ev.data2);
            t.in_mbox.push_back((u32)ev.data3);
        }
        return true;
    }
    case 0x101: {  // sys_spu_thread_group_exit
        u32 status = pop_out_mbox(t);
        Group* g = t.group;
        {
            std::lock_guard<std::mutex> lk(g->mtx);
            g->join_cause = 1;
            g->exit_status = status;
        }
        for (Thread* o : g->threads)
            if (o && o != &t) o->stop_requested = true;
        t.stop_requested = true;
        return false;
    }
    case 0x102: {  // sys_spu_thread_exit
        t.exit_status = pop_out_mbox(t);
        t.stop_requested = true;
        return false;
    }
    default:
        LOGW("SPU %08x '%s': stop 0x%x at %05x", t.id, t.name.c_str(), code, t.pc - 4);
        t.stop_code = code;
        t.stop_requested = true;
        return false;
    }
}

static thread_local Thread* t_cur_spu;
Thread* current() { return t_cur_spu; }

static DWORD WINAPI spu_host_entry(LPVOID p) {
    Thread& t = *(Thread*)p;
    t_cur_spu = &t;
    // SPU single precision has no denormals: inputs read as zero, results flush to zero. The host
    // does the same with DAZ | FTZ. It also rounds only toward zero, which is the host's RC = 11 (the
    // double-precision instructions switch back to nearest, DpRound).
    _mm_setcsr(_mm_getcsr() | 0x8040u | 0x6000u);
    run(t);
    finish_thread(t);
    return 0;
}

std::vector<void*> host_threads() {
    std::lock_guard<std::mutex> lk(g_groups_mtx);
    std::vector<void*> v;
    for (auto& kv : g_threads)
        if (kv.second->running && kv.second->host) v.push_back(kv.second->host);
    return v;
}

int sample_states(u32* out, int max) {
    std::lock_guard<std::mutex> lk(g_groups_mtx);
    int n = 0;
    for (auto& kv : g_threads) {
        Thread* t = kv.second;
        if (!t->running || n >= max) continue;
        out[n++] = (t->waiting_ch >= 0 ? 0x80000000u : 0) | (t->index & 7) << 24 | t->pc;
    }
    return n;
}

// GT6_FPS_SPUSTATS: per running SPU thread since the last call, the instructions it ran, the host CPU
// time that took, and how the block dispatcher got there (compiled block calls, word checks after an
// LS page changed, block map lookups, interpreted instructions, interrupt checks).
void fps_stats() {
    std::lock_guard<std::mutex> lk(g_groups_mtx);
    struct Last {
        u64 cpu, insts, calls, verify, known, shared, interp, irq, same, alt, memo, same_store;
    };
    static std::map<u32, Last> last;
    for (auto& kv : g_threads) {
        Thread* t = kv.second;
        if (!t->running || !t->host) continue;
        FILETIME a, b, k, u;
        u64 c = 0;
        if (GetThreadTimes((HANDLE)t->host, &a, &b, &k, &u))
            c = ((u64)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((u64)u.dwHighDateTime << 32 | u.dwLowDateTime);
        Last now{c, t->insts, t->st_calls, t->st_verify, t->st_known, t->st_shared, t->st_interp, t->st_irq, t->st_same, t->st_alt, t->st_memo, t->st_same_store};
        auto it = last.find(t->id);
        if (it != last.end() && now.insts >= it->second.insts) {
            const Last& l = it->second;
            u64 ins = now.insts - l.insts, calls = now.calls - l.calls;
            LOGI("  spu %-22s %7.1f M insts, %6.2f s CPU (%.2f ns/inst), %6.1f M block calls (%.1f insts each), "
                 "checks %llu (same block %llu, %llu of them after the SPU's own store), swaps %llu, by content id %llu, lookups %llu/%llu, interpreted %llu, irq checks %llu",
                 t->name.c_str(), ins / 1e6, (now.cpu - l.cpu) / 1e7, ins ? (now.cpu - l.cpu) * 100.0 / ins : 0.0,
                 calls / 1e6, calls ? (double)(ins - (now.interp - l.interp)) / calls : 0.0,
                 (unsigned long long)(now.verify - l.verify), (unsigned long long)(now.same - l.same), (unsigned long long)(now.same_store - l.same_store), (unsigned long long)(now.alt - l.alt), (unsigned long long)(now.memo - l.memo), (unsigned long long)(now.known - l.known),
                 (unsigned long long)(now.shared - l.shared), (unsigned long long)(now.interp - l.interp),
                 (unsigned long long)(now.irq - l.irq));
        }
        last[t->id] = now;
    }
}

void dump_threads() {
    std::lock_guard<std::mutex> lk(g_groups_mtx);
    {
        static u64 last[3];
        u64 now[3] = {};
        for (auto& kv : g_threads) {  // (racy reads of per-thread counts: diagnostics only)
            now[0] += kv.second->st_getllar;
            now[1] += kv.second->st_putllc[1];
            now[2] += kv.second->st_putllc[0];
        }
        LOGI("  SPU atomics since last: getllar %llu, putllc ok %llu failed %llu", (unsigned long long)(now[0] - last[0]),
             (unsigned long long)(now[1] - last[1]), (unsigned long long)(now[2] - last[2]));
        memcpy(last, now, sizeof(last));
    }
    {  // host CPU time per SPU instruction since the last dump (independent of other load on the PC)
        static std::map<u32, std::pair<u64, u64>> last;  // thread id -> (cpu 100ns, insts)
        u64 cpu = 0, ins = 0;
        for (auto& kv : g_threads) {
            Thread* t = kv.second;
            if (!t->running || !t->host) continue;
            FILETIME a, b, k, u;
            if (!GetThreadTimes((HANDLE)t->host, &a, &b, &k, &u)) continue;
            u64 c = ((u64)k.dwHighDateTime << 32 | k.dwLowDateTime) + ((u64)u.dwHighDateTime << 32 | u.dwLowDateTime);
            auto& l = last[t->id];
            if (l.first && c >= l.first && t->insts >= l.second) {
                cpu += c - l.first;
                ins += t->insts - l.second;
            }
            l = {c, t->insts};
        }
        if (ins) LOGI("  SPU host cost: %.2f ns per SPU instruction (%.0f M instructions, %.2f s CPU)", cpu * 100.0 / ins,
                      ins / 1e6, cpu / 1e7);
    }
    for (auto& kv : g_threads) {
        Thread* t = kv.second;
        if (!t->running) continue;
        std::string bt;
        for (int i = 8; i >= 1; i--) {
            char b[12];
            snprintf(b, sizeof(b), " %05x", t->btrace[(t->bpos - i) & 31]);
            bt += b;
        }
        {
            char fn[64];
            snprintf(fn, sizeof(fn), "spu_%08x_ls.bin", t->id);
            if (FILE* f = fopen(fn, "wb")) {
                fwrite(t->ls, 1, LS_SIZE, f);
                fclose(f);
            }
        }
        bool line_changed = t->resv_valid && memcmp(g_mem + t->resv_addr, t->resv_data, 128) != 0;
        LOGI("  spu %08x %-22s pc %05x %s%d  insts %llu (low %llu)  events %x/%x resv %s%08x%s  branches:%s", t->id,
             t->name.c_str(), t->pc, t->waiting_ch >= 0 ? "waits on channel " : "running ", t->waiting_ch.load(),
             (unsigned long long)t->insts, (unsigned long long)t->insts_low, t->event_stat, t->event_mask, t->resv_valid ? "" : "(none) ", t->resv_addr,
             line_changed ? " CHANGED" : "", bt.c_str());
    }
}

static void finish_thread(Thread& t) {
    Group* g = t.group;
    static std::atomic<int> logged{0};  // SPURS stops and restarts its group many times a second
    if (logged++ < 40)
        LOGI("SPU thread %08x '%s' stopped at %05x (exit status %x, stop code %x)", t.id, t.name.c_str(), t.pc,
             t.exit_status, t.stop_code);
    std::lock_guard<std::mutex> lk(g->mtx);
    t.running = false;
    t.exited = true;
    if (--g->running == 0) {
        if (!g->join_cause) g->join_cause = 2;  // ALL_THREADS_EXIT
        g->joined_ready = true;
        g->started = false;
        g->cv.notify_all();
        if (g->run_queue && (g->event_types & 1))
            lv2::equeue_push(g->run_queue, lv2::Event{0xFFFFFFFF53505502ull, g->id, 0, 0});
    }
}

static s32 group_start(Group* g) {
    std::lock_guard<std::mutex> lk(g->mtx);
    if (g->started) return (s32)CELL_EBUSY;
    for (u32 i = 0; i < g->num; i++)
        if (!g->threads[i]) return (s32)CELL_ESRCH;
    g->started = true;
    g->joined_ready = false;
    g->join_cause = 0;
    g->exit_status = 0;
    g->running = g->num;
    for (Thread* t : g->threads) {
        memset(t->ls, 0, LS_SIZE);
        for (auto& seg : t->image) memcpy(t->ls + seg.first, seg.second.data(), seg.second.size());
        ls_written_all(*t);
        memset(t->gpr, 0, sizeof(t->gpr));
        GW(t->gpr[1], 0) = LS_SIZE - 0x10;
        for (int k = 0; k < 4; k++) t->gpr[3 + k].d[1] = t->args[k];
        t->pc = t->entry;
        t->stop_requested = false;
        t->exited = false;
        t->running = true;
        t->in_mbox.clear();
        t->out_mbox_full = false;
        t->snr[0] = t->snr[1] = 0;
        t->event_stat = 0;
        t->event_mask = 0;
        t->resv_valid = false;
    }
    for (Thread* t : g->threads)
        t->host = CreateThread(nullptr, 1u << 20, spu_host_entry, t, 0, nullptr);
    static std::atomic<int> logged{0};
    if (logged++ < 40) LOGI("SPU group %08x '%s' started (%u threads)", g->id, g->name.c_str(), g->num);
    return 0;
}

static s32 group_join(Group* g, u32* cause, u32* status) {
    std::unique_lock<std::mutex> lk(g->mtx);
    g->cv.wait(lk, [&] { return g->joined_ready; });
    g->joined_ready = false;
    *cause = g->join_cause;
    *status = g->exit_status;
    return 0;
}

static void group_terminate(Group* g, u32 value) {
    {
        std::lock_guard<std::mutex> lk(g->mtx);
        g->join_cause = 4;
        g->exit_status = value;
    }
    for (Thread* t : g->threads)
        if (t) {
            t->stop_requested = true;
            t->cv.notify_all();
        }
}

// ---- SPU ELF images ----------------------------------------------------------------------------
bool parse_elf(const u8* e, u32 size, u32* entry, std::vector<std::pair<u32, std::vector<u8>>>* segs) {
    if (size < 52 || memcmp(e, "\x7f" "ELF", 4) || e[4] != 1 || e[5] != 2) return false;
    auto r16 = [&](u32 o) { return (u32)(e[o] << 8 | e[o + 1]); };
    auto r32 = [&](u32 o) { return (u32)e[o] << 24 | (u32)e[o + 1] << 16 | (u32)e[o + 2] << 8 | e[o + 3]; };
    *entry = r32(0x18);
    u32 phoff = r32(0x1C), phnum = r16(0x2C), phsz = r16(0x2A);
    for (u32 i = 0; i < phnum; i++) {
        u32 ph = phoff + i * phsz;
        if (r32(ph) != 1) continue;
        u32 off = r32(ph + 4), va = r32(ph + 8), fsz = r32(ph + 16), msz = r32(ph + 20);
        std::vector<u8> d(msz, 0);
        if (fsz) memcpy(d.data(), e + off, std::min(fsz, msz));
        segs->push_back({va & 0x3FFFF, std::move(d)});
    }
    return true;
}

}  // namespace spu

using namespace spu;

// ---- sys_spu_image (segments live in guest memory: {s32 type, u32 ls, u32 size, u32 addr/value}) ----------
static s32 image_from_elf(u32 img, u32 src, u32 size_hint) {
    u32 entry;
    std::vector<std::pair<u32, std::vector<u8>>> segs;
    u32 size = size_hint ? size_hint : 0x40000;
    // the ELF header tells us how much to read; read program headers first
    const u8* e = vm_ptr(src);
    if (!size_hint) {
        u32 phoff = vm_r32(src + 0x1C), phnum = vm_r16(src + 0x2C), phsz = vm_r16(src + 0x2A), end = 0;
        for (u32 i = 0; i < phnum; i++) {
            u32 ph = src + phoff + i * phsz;
            end = std::max(end, vm_r32(ph + 4) + vm_r32(ph + 16));
        }
        size = std::max(end, phoff + phnum * phsz);
    }
    if (!parse_elf(e, size, &entry, &segs)) return (s32)CELL_ENOEXEC;
    u32 arr = guest_malloc((u32)segs.size() * 16 + 16, 16);
    u32 phoff = vm_r32(src + 0x1C), phnum = vm_r16(src + 0x2C), phsz = vm_r16(src + 0x2A);
    u32 n = 0;
    for (u32 i = 0; i < phnum; i++) {
        u32 ph = src + phoff + i * phsz;
        if (vm_r32(ph) != 1) continue;
        u32 off = vm_r32(ph + 4), va = vm_r32(ph + 8), fsz = vm_r32(ph + 16), msz = vm_r32(ph + 20);
        if (fsz) {
            vm_w32(arr + n * 16 + 0, 1);  // COPY
            vm_w32(arr + n * 16 + 4, va);
            vm_w32(arr + n * 16 + 8, fsz);
            vm_w32(arr + n * 16 + 12, src + off);
            n++;
        }
        if (msz > fsz) {
            vm_w32(arr + n * 16 + 0, 2);  // FILL
            vm_w32(arr + n * 16 + 4, va + fsz);
            vm_w32(arr + n * 16 + 8, msz - fsz);
            vm_w32(arr + n * 16 + 12, 0);
            n++;
        }
    }
    vm_w32(img + 0, 0);  // type
    vm_w32(img + 4, entry);
    vm_w32(img + 8, arr);
    vm_w32(img + 12, n);
    return 0;
}

LV2_SYSCALL(169, sys_spu_initialize) { RET(0); }
LV2_SYSCALL(157, _sys_spu_image_import) { RET(image_from_elf(ARG32(0), ARG32(1), ARG32(2))); }
LV2_SYSCALL(158, _sys_spu_image_close) { RET(0); }
LV2_SYSCALL(156, sys_spu_image_open) {
    std::string path = vm_str(ARG32(1));
    LOGW("sys_spu_image_open(%s) not supported yet", path.c_str());
    RET(CELL_ENOENT);
}

HLE(sysPrxForUser, sys_spu_image_import) { RET(image_from_elf(ARG32(0), ARG32(1), 0)); }
HLE(sysPrxForUser, sys_spu_image_close) { RET(0); }
HLE(sysPrxForUser, sys_spu_elf_get_information) {
    u32 elf = ARG32(0);
    vm_w32(ARG32(1), vm_r32(elf + 0x18));
    u32 phnum = vm_r16(elf + 0x2C), phoff = vm_r32(elf + 0x1C), n = 0;
    for (u32 i = 0; i < phnum; i++) {
        u32 ph = elf + phoff + i * vm_r16(elf + 0x2A);
        if (vm_r32(ph) == 1) n += vm_r32(ph + 20) > vm_r32(ph + 16) ? 2 : 1;
    }
    vm_w32(ARG32(2), n);
    RET(0);
}

LV2_SYSCALL(170, sys_spu_thread_group_create) {
    // (id*, num, prio, attr*{nsize, name*, type, ct})
    Group* g = new Group();
    g->num = ARG32(1);
    g->prio = (s32)ARG(2);
    u32 attr = ARG32(3);
    if (attr) {
        g->name = vm_str(vm_r32(attr + 4), vm_r32(attr));
        g->type = vm_r32(attr + 8);
    }
    g->threads.assign(g->num, nullptr);
    {
        std::lock_guard<std::mutex> lk(g_groups_mtx);
        g->id = g_next_group;
        g_next_group += 0x100;
        g_groups[g->id] = g;
    }
    vm_w32(ARG32(0), g->id);
    LOGI("SPU group create %08x '%s' (%u threads, prio %d, type %x)", g->id, g->name.c_str(), g->num, g->prio, g->type);
    RET(0);
}
LV2_SYSCALL(171, sys_spu_thread_group_destroy) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    if (g->started) RET(CELL_EBUSY);
    RET(0);
}
LV2_SYSCALL(172, sys_spu_thread_initialize) {
    // (thread*, group, spu_num, img*, attr*{name*, nsize, option}, arg*{u64 x4})
    Group* g = group_get(ARG32(1));
    u32 num = ARG32(2);
    if (!g || num >= g->num) RET(CELL_EINVAL);
    Thread* t = new Thread();
    t->group = g;
    t->index = num;
    t->ls = (u8*)_aligned_malloc(LS_SIZE + 0x100, 128);
    memset(t->ls, 0, LS_SIZE + 0x100);
    u32 img = ARG32(3);
    t->entry = vm_r32(img + 4);
    u32 segs = vm_r32(img + 8), nseg = vm_r32(img + 12);
    for (u32 i = 0; i < nseg; i++) {
        u32 s = segs + i * 16;
        u32 type = vm_r32(s), ls = vm_r32(s + 4), size = vm_r32(s + 8), v = vm_r32(s + 12);
        if (type == 1) t->image.push_back({ls & 0x3FFFF, std::vector<u8>(vm_ptr(v), vm_ptr(v) + size)});
        else if (type == 2) {
            std::vector<u8> d(size);
            for (u32 k = 0; k + 4 <= size; k += 4) {
                d[k] = (u8)(v >> 24); d[k + 1] = (u8)(v >> 16); d[k + 2] = (u8)(v >> 8); d[k + 3] = (u8)v;
            }
            t->image.push_back({ls & 0x3FFFF, std::move(d)});
        }
    }
    u32 attr = ARG32(4);
    if (attr && vm_r32(attr)) t->name = vm_str(vm_r32(attr), vm_r32(attr + 4));
    u32 arg = ARG32(5);
    if (arg)
        for (int k = 0; k < 4; k++) t->args[k] = vm_r64(arg + 8 * k);
    {
        std::lock_guard<std::mutex> lk(g_groups_mtx);
        t->id = g_next_thread++;
        g_threads[t->id] = t;
    }
    g->threads[num] = t;
    vm_w32(ARG32(0), t->id);
    LOGI("SPU thread init %08x '%s' group %08x #%u entry %05x (%u segments)", t->id, t->name.c_str(), g->id, num,
         t->entry, nseg);
    RET(0);
}
LV2_SYSCALL(173, sys_spu_thread_group_start) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    RET(group_start(g));
}
LV2_SYSCALL(174, sys_spu_thread_group_suspend) { RET(0); }
LV2_SYSCALL(175, sys_spu_thread_group_resume) { RET(0); }
LV2_SYSCALL(176, sys_spu_thread_group_yield) {
    SwitchToThread();
    RET(0);
}
LV2_SYSCALL(177, sys_spu_thread_group_terminate) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    group_terminate(g, ARG32(1));
    RET(0);
}
LV2_SYSCALL(178, sys_spu_thread_group_join) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    u32 cause = 0, status = 0;
    s32 r = group_join(g, &cause, &status);
    if (ARG32(1)) vm_w32(ARG32(1), cause);
    if (ARG32(2)) vm_w32(ARG32(2), status);
    RET(r);
}
LV2_SYSCALL(179, sys_spu_thread_group_set_priority) { RET(0); }
LV2_SYSCALL(180, sys_spu_thread_group_get_priority) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    vm_w32(ARG32(1), (u32)g->prio);
    RET(0);
}
LV2_SYSCALL(165, sys_spu_thread_get_exit_status) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    if (!t->exited) RET(CELL_ESTAT);
    vm_w32(ARG32(1), t->exit_status);
    RET(0);
}
LV2_SYSCALL(181, sys_spu_thread_write_ls) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    u32 lsa = ARG32(1) & 0x3FFFF, type = ARG32(3);
    u64 v = ARG(2);
    for (u32 i = 0; i < type; i++) t->ls[lsa + i] = (u8)(v >> (8 * (type - 1 - i)));
    ls_written_foreign(*t, lsa, type);
    RET(0);
}
LV2_SYSCALL(182, sys_spu_thread_read_ls) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    u32 lsa = ARG32(1) & 0x3FFFF, type = ARG32(3);
    u64 v = 0;
    for (u32 i = 0; i < type; i++) v = (v << 8) | t->ls[lsa + i];
    vm_w64(ARG32(2), v);
    RET(0);
}
LV2_SYSCALL(184, sys_spu_thread_write_snr) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    write_snr(*t, ARG32(1) & 1, ARG32(2));
    RET(0);
}
LV2_SYSCALL(185, sys_spu_thread_group_connect_event) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    g->run_queue = ARG32(1);
    g->event_types |= ARG32(2);
    RET(0);
}
LV2_SYSCALL(186, sys_spu_thread_group_disconnect_event) { RET(0); }
LV2_SYSCALL(187, sys_spu_thread_set_spu_cfg) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    t->snr_or[0] = (ARG(1) & 1) != 0;
    t->snr_or[1] = (ARG(1) & 2) != 0;
    RET(0);
}
LV2_SYSCALL(188, sys_spu_thread_get_spu_cfg) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    vm_w64(ARG32(1), (t->snr_or[0] ? 1 : 0) | (t->snr_or[1] ? 2 : 0));
    RET(0);
}
LV2_SYSCALL(190, sys_spu_thread_write_spu_mb) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    for (int i = 0; i < 100000 && !write_in_mbox(*t, ARG32(1)); i++) SwitchToThread();
    RET(0);
}
LV2_SYSCALL(191, sys_spu_thread_connect_event) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    u32 spup = ARG32(3) & 63;
    if (t->port_queue[spup]) RET(CELL_EISCONN);
    t->port_queue[spup] = ARG32(1);
    RET(0);
}
LV2_SYSCALL(192, sys_spu_thread_disconnect_event) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    t->port_queue[ARG32(2) & 63] = 0;
    RET(0);
}
LV2_SYSCALL(193, sys_spu_thread_bind_queue) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    t->bound_queues.push_back({ARG32(2), ARG32(1)});
    RET(0);
}
LV2_SYSCALL(194, sys_spu_thread_unbind_queue) {
    Thread* t = thread_get(ARG32(0));
    if (!t) RET(CELL_ESRCH);
    for (size_t i = 0; i < t->bound_queues.size(); i++)
        if (t->bound_queues[i].first == ARG32(1)) {
            t->bound_queues.erase(t->bound_queues.begin() + i);
            RET(0);
        }
    RET(CELL_ESRCH);
}
s32 lv2_recover_page_fault(u32 tid);  // lv2/syscalls.cpp
LV2_SYSCALL(198, sys_spu_thread_recover_page_fault) { RET(lv2_recover_page_fault(ARG32(0))); }
LV2_SYSCALL(251, sys_spu_thread_group_connect_event_all_threads) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    u64 req = ARG(2);
    for (u32 p = 0; p < 64; p++) {
        if (!(req & (1ull << p))) continue;
        bool free = true;
        for (Thread* t : g->threads)
            if (t && t->port_queue[p]) free = false;
        if (!free) continue;
        for (Thread* t : g->threads)
            if (t) t->port_queue[p] = ARG32(1);
        vm_w8(ARG32(3), (u8)p);
        RET(0);
    }
    RET(CELL_EISCONN);
}
LV2_SYSCALL(252, sys_spu_thread_group_disconnect_event_all_threads) {
    Group* g = group_get(ARG32(0));
    if (!g) RET(CELL_ESRCH);
    for (Thread* t : g->threads)
        if (t) t->port_queue[ARG32(1) & 63] = 0;
    RET(0);
}
