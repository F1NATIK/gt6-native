// Smaller libraries: sys_mempool (liblv2), PRX module list, USB (no devices), key2char.
#include <deque>
#include <map>

#include "core/hle.h"
#include "lv2/lv2.h"

// ---- sys_mempool: fixed-size blocks carved from a caller-supplied chunk -------------------
namespace {
struct Pool {
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<u32> free;
    u32 total = 0;
};
std::mutex g_pools_mtx;
std::map<u32, Pool*> g_pools;
u32 g_next_pool = 0x7F000001;
Pool* pool_get(u32 id) {
    std::lock_guard<std::mutex> lk(g_pools_mtx);
    auto it = g_pools.find(id);
    return it == g_pools.end() ? nullptr : it->second;
}
}  // namespace

HLE(sysPrxForUser, sys_mempool_create) {
    // (u32* mempool, chunk, chunk_size, block_size, ralignment)
    u32 chunk = ARG32(1);
    u64 csize = ARG(2), bsize = ARG(3), align = ARG(4);
    if (!bsize || bsize > csize) RET(CELL_EINVAL);
    if (align < 8) align = 8;
    u32 step = (u32)((bsize + align - 1) & ~(align - 1));
    Pool* p = new Pool();
    u32 start = (u32)((chunk + align - 1) & ~(align - 1));
    for (u32 a = start; a + bsize <= chunk + csize; a += step) p->free.push_back(a);
    p->total = (u32)p->free.size();
    std::lock_guard<std::mutex> lk(g_pools_mtx);
    u32 id = g_next_pool++;
    g_pools[id] = p;
    vm_w32(ARG32(0), id);
    RET(0);
}
HLE(sysPrxForUser, sys_mempool_destroy) {
    std::lock_guard<std::mutex> lk(g_pools_mtx);
    g_pools.erase(ARG32(0));
    RET(0);
}
HLE(sysPrxForUser, sys_mempool_allocate_block) {
    Pool* p = pool_get(ARG32(0));
    if (!p) RET(0);
    std::unique_lock<std::mutex> lk(p->mtx);
    p->cv.wait(lk, [&] { return !p->free.empty(); });
    u32 a = p->free.front();
    p->free.pop_front();
    RET(a);
}
HLE(sysPrxForUser, sys_mempool_try_allocate_block) {
    Pool* p = pool_get(ARG32(0));
    if (!p) RET(0);
    std::lock_guard<std::mutex> lk(p->mtx);
    if (p->free.empty()) RET(0);
    u32 a = p->free.front();
    p->free.pop_front();
    RET(a);
}
HLE(sysPrxForUser, sys_mempool_free_block) {
    Pool* p = pool_get(ARG32(0));
    if (!p) RET(CELL_EINVAL);
    {
        std::lock_guard<std::mutex> lk(p->mtx);
        p->free.push_back(ARG32(1));
    }
    p->cv.notify_one();
    RET(0);
}
HLE(sysPrxForUser, sys_mempool_get_count) {
    Pool* p = pool_get(ARG32(0));
    if (!p) RET(0);
    std::lock_guard<std::mutex> lk(p->mtx);
    c.r[3] = p->free.size();
}

HLE(sysPrxForUser, sys_prx_get_module_list) {
    u32 opt = ARG32(1);
    if (opt) vm_w32(opt + 12, 0);  // no loadable modules
    RET(0);
}

HLE(cellKey2char, cellKey2CharOpen) {
    vm_w32(ARG32(0), 1);
    RET(0);
}
HLE_STUB(cellKey2char, cellKey2CharClose)
HLE_STUB(cellKey2char, cellKey2CharSetMode)
HLE_STUB(cellKey2char, cellKey2CharSetArrangement)
HLE(cellKey2char, cellKey2CharGetChar) {
    vm_w32(ARG32(2), 0);
    RET(0);
}
