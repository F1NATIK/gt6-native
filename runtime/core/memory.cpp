#include "core/memory.h"

#include <algorithm>
#include <map>
#include <vector>
#include <windows.h>

u8* g_mem;

namespace vm {

struct AreaDef {
    u32 base, size, page;
};
static const AreaDef k_areas[AREA_COUNT] = {
    {0x00010000, 0x0FFF0000, 0x10000},   // MAIN
    {0x20000000, 0x10000000, 0x10000},   // USER64K
    {0x30000000, 0x10000000, 0x100000},  // USER1M
    {0x50000000, 0x70000000, 0x100000},  // MMAP (address reservations)
    {0xC0000000, 0x10000000, 0x100000},  // VIDEO
    {0xD0000000, 0x10000000, 0x10000},   // STACK
    {0xE0000000, 0x20000000, 0x100000},  // SPU
    {0x40000000, 0x10000000, 0x10000},   // RSXCTX
};

struct AreaState {
    std::map<u32, u32> blocks;  // start -> size
};
static AreaState g_area[AREA_COUNT];
static std::recursive_mutex g_vm_mtx;
static std::atomic<u32> g_user_used{0};

bool init() {
    // 4 GB of guest space plus a guard tail for accesses that straddle 0xFFFFFFFF. Written pages are
    // tracked (write watch): render surfaces that the CPU or SPUs write are re-uploaded from memory.
    void* p = VirtualAlloc(nullptr, 0x100000000ULL + 0x100000, MEM_RESERVE | MEM_WRITE_WATCH, PAGE_NOACCESS);
    if (!p) return false;
    g_mem = (u8*)p;
    return true;
}

static bool g_watch2_on;
static std::vector<u64> g_watch2;  // pages written, for the second reader (one bit per 4 KB)

// Note what the watch holds for the range, before it is reset.
static void watch2_harvest(u32 addr, u32 size) {
    static thread_local std::vector<void*> pages(65536);
    ULONG_PTR count = pages.size();
    DWORD gran = 0;
    if (GetWriteWatch(0, g_mem + addr, size, pages.data(), &count, &gran) != 0) return;
    for (ULONG_PTR i = 0; i < count; i++) {
        const u64 p = (u64)((const u8*)pages[i] - g_mem) >> 12;
        g_watch2[p >> 6] |= 1ull << (p & 63);
    }
    if (count == pages.size())
        for (u64 p = addr >> 12; p <= ((u64)addr + size - 1) >> 12; p++) g_watch2[p >> 6] |= 1ull << (p & 63);
}

void watch2_enable() {
    g_watch2.assign((1ull << 20) / 64, 0);
    g_watch2_on = true;
}

bool watch2_any_written(u32 addr, u32 size) {
    for (u64 p = addr >> 12; p <= ((u64)addr + size - 1) >> 12; p++)
        if (g_watch2[p >> 6] >> (p & 63) & 1) return true;
    return any_written(addr, size);
}

void watch2_forget(u32 addr, u32 size) {
    for (u64 p = addr >> 12; p <= ((u64)addr + size - 1) >> 12; p++) g_watch2[p >> 6] &= ~(1ull << (p & 63));
}

bool watch2_written_rows(u32 addr, u32 size, u32 pitch, u32* first, u32* last) {
    watch2_harvest(addr, size);
    u32 lo = 0xFFFFFFFF, hi = 0;
    for (u64 p = addr >> 12; p <= ((u64)addr + size - 1) >> 12; p++)
        if (g_watch2[p >> 6] >> (p & 63) & 1) {
            const u64 start = p << 12, end = start + 4096;
            lo = std::min<u64>(lo, start <= addr ? 0 : start - addr);
            hi = std::max<u64>(hi, std::min<u64>(end - addr, size));
            g_watch2[p >> 6] &= ~(1ull << (p & 63));
        }
    if (lo == 0xFFFFFFFF) return false;
    *first = lo / pitch;
    *last = (hi + pitch - 1) / pitch;
    return true;
}

bool written_rows(u32 addr, u32 size, u32 pitch, u32* first, u32* last) {
    if (g_watch2_on) watch2_harvest(addr, size);
    static thread_local std::vector<void*> pages(4096);
    ULONG_PTR count = pages.size();
    DWORD gran = 0;
    if (GetWriteWatch(0, g_mem + addr, size, pages.data(), &count, &gran) != 0 || !count) return false;
    u32 lo = 0xFFFFFFFF, hi = 0;
    const u8* base = g_mem + addr;
    for (ULONG_PTR i = 0; i < count; i++) {
        const u8* p = (const u8*)pages[i];
        u32 off = p <= base ? 0 : (u32)(p - base);
        u32 end = (u32)std::min<u64>((u64)(p + gran - base), size);
        lo = std::min(lo, off);
        hi = std::max(hi, end);
    }
    if (count == pages.size()) hi = size;  // more pages than listed: assume the rest too
    ResetWriteWatch(g_mem + addr, size);
    *first = lo / pitch;
    *last = (hi + pitch - 1) / pitch;
    return true;
}

void forget_writes(u32 addr, u32 size) {
    if (g_watch2_on) watch2_harvest(addr, size);
    ResetWriteWatch(g_mem + addr, size);
}

bool any_written(u32 addr, u32 size) {
    void* page;
    ULONG_PTR count = 1;
    DWORD gran = 0;
    if (GetWriteWatch(0, g_mem + addr, size, &page, &count, &gran) != 0) return true;  // can't tell: assume so
    return count != 0;
}

// Committed 4 KB pages, one bit each: VirtualQuery on the write-watched 4 GB reservation is slow
// enough to dominate a thread that asks often. All commits go through commit()/decommit().
static std::atomic<u64> g_committed[0x100000000ULL / 4096 / 64];

static void mark_pages(u64 lo, u64 hi, bool on) {
    for (u64 p = lo >> 12; p < hi >> 12; p++) {
        u64 bit = 1ull << (p & 63);
        if (on) g_committed[p >> 6].fetch_or(bit, std::memory_order_relaxed);
        else g_committed[p >> 6].fetch_and(~bit, std::memory_order_relaxed);
    }
}

bool commit(u32 addr, u32 size) {
    if (!size) return true;
    u64 lo = addr & ~0xFFFull, hi = ((u64)addr + size + 0xFFF) & ~0xFFFull;
    if (VirtualAlloc(g_mem + lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE) == nullptr) return false;
    mark_pages(lo, std::min<u64>(hi, 0x100000000ULL), true);
    return true;
}

bool decommit(u32 addr, u32 size) {
    if (!size) return true;
    u64 lo = addr & ~0xFFFull, hi = ((u64)addr + size + 0xFFF) & ~0xFFFull;
    mark_pages(lo, std::min<u64>(hi, 0x100000000ULL), false);
    return VirtualFree(g_mem + lo, (SIZE_T)(hi - lo), MEM_DECOMMIT) != 0;
}

bool is_committed(u32 addr, u32 size) {
    u64 end = (u64)addr + (size ? size : 1);
    for (u64 p = addr >> 12; p < (end + 0xFFF) >> 12; p++) {
        if (p >= 0x100000) return false;
        if (!(g_committed[p >> 6].load(std::memory_order_relaxed) >> (p & 63) & 1)) return false;
    }
    return true;
}

static Area area_of(u32 addr) {
    for (int i = 0; i < AREA_COUNT; i++)
        if (addr >= k_areas[i].base && (u64)addr < (u64)k_areas[i].base + k_areas[i].size) return (Area)i;
    return AREA_COUNT;
}

u32 alloc(Area area, u32 size, u32 align, bool commit_now) {
    const AreaDef& d = k_areas[area];
    if (align < d.page) align = d.page;
    size = (size + d.page - 1) & ~(d.page - 1);
    if (!size) size = d.page;
    std::lock_guard<std::recursive_mutex> lk(g_vm_mtx);
    auto& bl = g_area[area].blocks;
    u64 cand = d.base;
    cand = (cand + align - 1) & ~(u64)(align - 1);
    for (auto it = bl.begin(); it != bl.end(); ++it) {
        if (cand + size <= it->first) break;
        u64 next = (u64)it->first + it->second;
        if (next > cand) cand = (next + align - 1) & ~(u64)(align - 1);
    }
    if (cand + size > (u64)d.base + d.size) return 0;
    if (commit_now && !commit((u32)cand, size)) return 0;
    bl[(u32)cand] = size;
    return (u32)cand;
}

u32 alloc_fixed(Area area, u32 addr, u32 size, bool commit_now) {
    const AreaDef& d = k_areas[area];
    size = (size + d.page - 1) & ~(d.page - 1);
    std::lock_guard<std::recursive_mutex> lk(g_vm_mtx);
    auto& bl = g_area[area].blocks;
    auto it = bl.upper_bound(addr);
    if (it != bl.begin()) {
        auto p = std::prev(it);
        if ((u64)p->first + p->second > addr) return 0;
    }
    if (it != bl.end() && (u64)addr + size > it->first) return 0;
    if (commit_now && !commit(addr, size)) return 0;
    bl[addr] = size;
    return addr;
}

bool dealloc(u32 addr) {
    Area a = area_of(addr);
    if (a == AREA_COUNT) return false;
    std::lock_guard<std::recursive_mutex> lk(g_vm_mtx);
    auto& bl = g_area[a].blocks;
    auto it = bl.find(addr);
    if (it == bl.end()) return false;
    if (a != MMAP) decommit(it->first, it->second);
    bl.erase(it);
    return true;
}

u32 block_size(u32 addr) {
    Area a = area_of(addr);
    if (a == AREA_COUNT) return 0;
    std::lock_guard<std::recursive_mutex> lk(g_vm_mtx);
    auto it = g_area[a].blocks.find(addr);
    return it == g_area[a].blocks.end() ? 0 : it->second;
}

u32 user_used() { return g_user_used.load(); }

bool user_charge(u32 bytes) {
    u32 cur = g_user_used.load();
    do {
        if ((u64)cur + bytes > USER_MEMORY_TOTAL) return false;
    } while (!g_user_used.compare_exchange_weak(cur, cur + bytes));
    return true;
}

void user_release(u32 bytes) { g_user_used -= bytes; }

}  // namespace vm
