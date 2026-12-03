// cellDmux for PAMF (MPEG-2 program stream): a worker thread splits each stream chunk handed
// over by cellDmuxSetStream into PES packets, gathers the payload of each enabled elementary
// stream into access units (a PES packet carrying a PTS starts a new AU), copies finished AUs
// into the ES buffer the game provided and reports them through the ES callback; the demuxer
// callback reports DEMUX_DONE when the chunk is used up.
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"

namespace {

const u32 ERR_ARG = 0x80610201, ERR_SEQ = 0x80610202, ERR_BUSY = 0x80610203, ERR_EMPTY = 0x80610204;
enum : u32 { MSG_DEMUX_DONE = 0, MSG_FATAL = 1, ES_MSG_AU_FOUND = 0, ES_MSG_FLUSH_DONE = 1 };
const u64 TS_INVALID = 0xFFFFFFFFFFFFFFFFull;
const u32 INFO_SLOTS = 512, INFO_SIZE = 64;

struct Au {
    u32 addr, size, info;
};

struct Es {
    u32 handle = 0;
    u32 major = 0, minor = 0;
    u32 mem = 0, mem_size = 0;
    u32 cb = 0, cb_arg = 0;
    u32 info_pool = 0, info_next = 0;
    std::vector<u8> cur;  // AU being gathered
    std::vector<u8> pending;  // ATRAC3plus: bytes not yet a whole frame
    u64 cur_pts = TS_INVALID, cur_dts = TS_INVALID, cur_user = 0;
    u64 next_pts = TS_INVALID, next_dts = TS_INVALID;  // for the next AU that starts (AVC)
    std::deque<Au> queue;  // not released yet, in order; the first `got` have been handed out
    size_t got = 0;
    u32 tail = 0;  // ring write position
};

struct Chunk {
    u32 addr, size;
    u64 user;
};

struct Demuxer {
    u32 handle = 0;
    u32 cb = 0, cb_arg = 0;
    std::vector<Es*> es;
    CallbackThread* cbt = nullptr;
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<Chunk> chunks;
    bool busy = false, reset = false, quit = false;
    u32 msg_pool = 0, msg_next = 0;
    u64 first_pts = TS_INVALID;  // for GT6_MOVIE_SECONDS
    bool cut = false;
    std::thread worker;
};

std::mutex g_mtx;
std::map<u32, Demuxer*> g_dmux;
std::map<u32, std::pair<Demuxer*, Es*>> g_es;
u32 g_next_handle = 0x100;

u32 alloc_msg(Demuxer* d, u32 type, u64 info) {
    u32 a = d->msg_pool + (d->msg_next++ % 256) * 16;
    vm_w32(a, type);
    vm_w32(a + 4, 0);
    vm_w64(a + 8, info);
    return a;
}

void post_demux(Demuxer* d, u32 type, u64 info) {
    callback_thread_post(d->cbt, d->cb, {d->handle, alloc_msg(d, type, info), d->cb_arg});
}
void post_es(Demuxer* d, Es* e, u32 type, u64 info) {
    callback_thread_post(d->cbt, e->cb, {d->handle, e->handle, alloc_msg(d, type, info), e->cb_arg});
}

// Free ring space for n bytes at e->tail (or wrapped to 0); caller holds d->mtx.
bool ring_alloc(Es* e, u32 n, u32* at) {
    if (n > e->mem_size) return false;
    if (e->queue.empty()) {
        e->tail = 0;
        *at = 0;
        return true;
    }
    u32 head = e->queue.front().addr - e->mem;
    if (e->tail >= head) {
        if (e->mem_size - e->tail >= n) { *at = e->tail; return true; }
        if (head > n) { *at = 0; return true; }
        return false;
    }
    if (head - e->tail > n) { *at = e->tail; return true; }
    return false;
}

// Move the gathered AU of `e` into its ring and report it. Caller holds the lock (released while waiting).
void finish_au(Demuxer* d, Es* e, std::unique_lock<std::mutex>& lk) {
    if (e->cur.empty()) return;
    u32 n = (u32)std::min<size_t>(e->cur.size(), e->mem_size);
    u32 at = 0;
    d->cv.wait(lk, [&] { return d->quit || d->reset || ring_alloc(e, n, &at); });
    if (d->quit || d->reset) {
        e->cur.clear();
        return;
    }
    u32 addr = e->mem + at;
    memcpy(vm_ptr(addr), e->cur.data(), n);
    e->tail = at + n;
    // CellDmuxAuInfo {auAddr, auSize, auMaxSize, pad, u64 userData, ptsUpper, ptsLower, dtsUpper, dtsLower}
    u32 info = e->info_pool + (e->info_next++ % INFO_SLOTS) * INFO_SIZE;
    memset(vm_ptr(info), 0, INFO_SIZE);
    vm_w32(info + 0, addr);
    vm_w32(info + 4, n);
    vm_w32(info + 8, e->mem_size);
    vm_w64(info + 16, e->cur_user);
    vm_w32(info + 24, (u32)(e->cur_pts >> 32));
    vm_w32(info + 28, (u32)e->cur_pts);
    vm_w32(info + 32, (u32)(e->cur_dts >> 32));
    vm_w32(info + 36, (u32)e->cur_dts);
    e->queue.push_back({addr, n, info});
    e->cur.clear();
    post_es(d, e, ES_MSG_AU_FOUND, 0);
}

// AVC: an access unit starts at each access unit delimiter NAL, and a PES packet's time stamp belongs to
// the first one that starts in it (the others have none, as cellDmux reports them too).
void gather_avc(Demuxer* d, Es* e, std::unique_lock<std::mutex>& lk, u64 pts, u64 dts, u64 user, const u8* p, size_t n) {
    size_t i = e->cur.size() >= 3 ? e->cur.size() - 3 : 0;
    e->cur.insert(e->cur.end(), p, p + n);
    if (pts != TS_INVALID) {
        e->next_pts = pts;
        e->next_dts = dts;
    }
    for (; i + 4 <= e->cur.size(); i++) {
        const u8* c = e->cur.data() + i;
        if (c[0] != 0 || c[1] != 0 || c[2] != 1 || (c[3] & 0x1F) != 9) continue;
        if (i) {
            std::vector<u8> rest(e->cur.begin() + i, e->cur.end());
            e->cur.resize(i);
            finish_au(d, e, lk);
            if (d->quit || d->reset) return;
            e->cur = std::move(rest);
            i = 0;
        }
        e->cur_pts = e->next_pts;
        e->cur_dts = e->next_dts;
        e->cur_user = user;
        e->next_pts = e->next_dts = TS_INVALID;
    }
}

// ATRAC3plus: frames with an 8-byte header, 0F D0 and the frame size in the low 10 bits of the next two
// bytes as (size / 8) - 1. A PES packet's time stamp belongs to the first frame that starts in it.
void gather_atrac(Demuxer* d, Es* e, std::unique_lock<std::mutex>& lk, u64 pts, u64 dts, u64 user, const u8* p, size_t n) {
    static int logged;
    if (logged++ < 6) {
        char b[80];
        for (int k = 0; k < 16; k++) snprintf(b + k * 3, 4, "%02x ", k < (int)n ? p[k] : 0);
        LOGI("dmux: audio payload %zu bytes: %s", n, b);
    }
    e->pending.insert(e->pending.end(), p, p + n);
    if (pts != TS_INVALID) {
        e->next_pts = pts;
        e->next_dts = dts;
    }
    for (;;) {
        size_t at = 0;
        while (at + 2 <= e->pending.size() && !(e->pending[at] == 0x0F && e->pending[at + 1] == 0xD0)) at++;
        if (at) e->pending.erase(e->pending.begin(), e->pending.begin() + at);  // not on a frame: find the next
        if (e->pending.size() < 8) return;
        const size_t size = (((size_t)e->pending[2] << 8 | e->pending[3]) & 0x3FF) * 8 + 8, whole = 8 + size;
        if (e->pending.size() < whole) return;
        e->cur.assign(e->pending.begin(), e->pending.begin() + whole);
        e->pending.erase(e->pending.begin(), e->pending.begin() + whole);
        e->cur_pts = e->next_pts;
        e->cur_dts = e->next_dts;
        e->cur_user = user;
        e->next_pts = e->next_dts = TS_INVALID;
        finish_au(d, e, lk);
        if (d->quit || d->reset) return;
    }
}

u64 read_ts(const u8* p) {
    return ((u64)(p[0] & 0x0E) << 29) | ((u64)p[1] << 22) | ((u64)(p[2] & 0xFE) << 14) | ((u64)p[3] << 7) | (p[4] >> 1);
}

// Demux one chunk; returns when it is used up (or the stream is reset).
void demux_chunk(Demuxer* d, const Chunk& c, std::unique_lock<std::mutex>& lk) {
    const u8* p = vm_ptr(c.addr);
    u32 i = 0, n = c.size;
    while (i + 4 <= n && !d->quit && !d->reset) {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1) {
            i++;
            continue;
        }
        u8 id = p[i + 3];
        if (id == 0xBA) {  // pack header (MPEG-2): 14 bytes + stuffing
            if (i + 14 > n) break;
            i += 14 + (p[i + 13] & 7);
            continue;
        }
        if (id < 0xBB) {
            i += 4;
            continue;
        }
        if (i + 6 > n) break;
        u32 len = (u32)p[i + 4] << 8 | p[i + 5];
        u32 end = std::min(n, i + 6 + len);
        bool pes = id == 0xBD || (id >= 0xC0 && id <= 0xEF);
        if (pes && i + 9 <= n) {
            u8 flags = p[i + 7], hlen = p[i + 8];
            u32 pay = i + 9 + hlen;
            u64 pts = (flags & 0x80) && i + 14 <= n ? read_ts(p + i + 9) : TS_INVALID;
            u64 dts = (flags & 0x40) && i + 19 <= n ? read_ts(p + i + 14) : pts;
            u32 sub = 0;
            if (id == 0xBD && pay < end) {
                sub = p[pay];
                pay += 4;  // private stream header: sub-stream id + 3 bytes
            }
            // GT6_MOVIE_SECONDS=n: content past n seconds is dropped, so movies end early
            static const s64 limit = getenv("GT6_MOVIE_SECONDS") ? atoi(getenv("GT6_MOVIE_SECONDS")) * 90000ll : -1;
            if (limit >= 0 && pts != TS_INVALID) {
                if (d->first_pts == TS_INVALID) d->first_pts = pts;
                if ((s64)(pts - d->first_pts) > limit) d->cut = true;
            }
            for (Es* e : d->es) {
                if (d->cut) break;
                bool match = id == 0xBD ? (e->major == 0xBD && (sub & 0x0F) == (e->minor & 0x0F))
                                        : (e->major == id - (e->minor & 0x0F) && e->major >= 0xC0);
                if (!match) continue;
                static int logged;
                if (logged++ < 4)
                    LOGI("dmux: stream %02x sub %02x -> es %x (pts %llx, %u bytes)", id, sub, e->handle,
                         (unsigned long long)pts, end > pay ? end - pay : 0);
                if (id != 0xBD) {
                    if (end > pay) gather_avc(d, e, lk, pts, dts, c.user, p + pay, end - pay);
                    continue;
                }
                if (end > pay) gather_atrac(d, e, lk, pts, dts, c.user, p + pay, end - pay);
            }
        }
        i = end;
    }
}

void worker(Demuxer* d) {
    std::unique_lock<std::mutex> lk(d->mtx);
    for (;;) {
        d->cv.wait(lk, [&] { return d->quit || !d->chunks.empty(); });
        if (d->quit) return;
        Chunk c = d->chunks.front();
        demux_chunk(d, c, lk);
        d->chunks.pop_front();
        d->busy = false;
        d->reset = false;
        post_demux(d, MSG_DEMUX_DONE, c.user);
        d->cv.notify_all();
    }
}

Demuxer* get(u32 h) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_dmux.find(h);
    return it == g_dmux.end() ? nullptr : it->second;
}
bool get_es(u32 h, Demuxer** d, Es** e) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_es.find(h);
    if (it == g_es.end()) return false;
    *d = it->second.first;
    *e = it->second.second;
    return true;
}

}  // namespace

// (type, CellDmuxAttr*): {memSize, demuxerVerUpper, demuxerVerLower}
HLE(cellDmux, cellDmuxQueryAttr) {
    vm_w32(ARG32(1) + 0, 0x10000);
    vm_w32(ARG32(1) + 4, 0x0002);
    vm_w32(ARG32(1) + 8, 0x0000);
    RET(0);
}
// (type, esFilterId*, esSpecificInfo, CellDmuxEsAttr*): {memSize}
HLE(cellDmux, cellDmuxQueryEsAttr) {
    u32 major = vm_r32(ARG32(1));
    vm_w32(ARG32(3), major == 0xBD ? 0x40000 : 0x400000);
    RET(0);
}
// (type, CellDmuxResourceEx*, CellDmuxCb*, handle*)
HLE(cellDmux, cellDmuxOpenEx) {
    u32 type = vm_r32(ARG32(0));  // CELL_DMUX_STREAM_TYPE_PAMF (1) is the only one GT6 uses
    Demuxer* d = new Demuxer();
    d->cb = vm_r32(ARG32(2));
    d->cb_arg = vm_r32(ARG32(2) + 4);
    d->msg_pool = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    d->cbt = callback_thread_create("_dmux_cb", 1000);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        d->handle = g_next_handle++;
        g_dmux[d->handle] = d;
    }
    d->worker = std::thread(worker, d);
    vm_w32(ARG32(3), d->handle);
    LOGI("cellDmuxOpenEx(stream type %u) -> %x", type, d->handle);
    RET(0);
}
HLE(cellDmux, cellDmuxClose) {
    Demuxer* d = get(ARG32(0));
    if (!d) RET(ERR_ARG);
    {
        std::lock_guard<std::mutex> lk(d->mtx);
        d->quit = true;
        d->cv.notify_all();
    }
    d->worker.join();
    std::lock_guard<std::mutex> lk(g_mtx);
    for (Es* e : d->es) g_es.erase(e->handle);
    g_dmux.erase(ARG32(0));
    RET(0);
}
// (handle, stream addr, size, discontinuity, u64 userData)
HLE(cellDmux, cellDmuxSetStream) {
    Demuxer* d = get(ARG32(0));
    if (!d) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(d->mtx);
    if (d->busy) RET(ERR_BUSY);
    d->busy = true;
    if (ARG32(3)) {  // discontinuity: a new position in the stream (seek / new movie)
        d->first_pts = TS_INVALID;
        d->cut = false;
    }
    d->chunks.push_back({ARG32(1), ARG32(2), ARG(4)});
    d->cv.notify_all();
    RET(0);
}
HLE(cellDmux, cellDmuxResetStream) {
    Demuxer* d = get(ARG32(0));
    if (!d) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(d->mtx);
    // GT6's movie player (f_008ae280, object in r30, holding its locks) takes the next DEMUX_DONE as the answer to
    // this reset. Our worker is quicker than a PS3's, so the last chunk's DONE may still be on its way: a second one
    // would leave the player's done count (+624) past its fed count (+616), and stopping the movie waits for them
    // to match, for ever, on the GT logo. So the chunk counts as done now and its DONE is the answer.
    bool done_on_its_way = false;
    if ((u32)c.lr == 0x008ae2e0) {
        const u32 player = (u32)c.r[30];
        const u64 fed = vm_r64(player + 616);
        done_on_its_way = fed != vm_r64(player + 624);
        if (done_on_its_way) vm_w64(player + 624, fed);
    }
    if (d->busy) d->reset = true;  // the worker stops the chunk and reports DEMUX_DONE
    else if (!done_on_its_way) post_demux(d, MSG_DEMUX_DONE, 0);
    d->cv.notify_all();
    RET(0);
}
// (handle, esFilterId*, CellDmuxEsResource* {memAddr, memSize}, CellDmuxEsCb* {func, arg}, specific, esHandle*)
HLE(cellDmux, cellDmuxEnableEs) {
    Demuxer* d = get(ARG32(0));
    if (!d) RET(ERR_ARG);
    Es* e = new Es();
    e->major = vm_r32(ARG32(1));
    e->minor = vm_r32(ARG32(1) + 4);
    e->mem = vm_r32(ARG32(2));
    e->mem_size = vm_r32(ARG32(2) + 4);
    e->cb = vm_r32(ARG32(3));
    e->cb_arg = vm_r32(ARG32(3) + 4);
    e->info_pool = vm::alloc(vm::MAIN, INFO_SLOTS * INFO_SIZE, 0x10000);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        e->handle = g_next_handle++;
        g_es[e->handle] = {d, e};
    }
    {
        std::lock_guard<std::mutex> lk(d->mtx);
        d->es.push_back(e);
    }
    vm_w32(ARG32(5), e->handle);
    LOGI("cellDmuxEnableEs(%x, filter %x/%x, buffer %08x+%x) -> %x", d->handle, e->major, e->minor, e->mem,
         e->mem_size, e->handle);
    RET(0);
}
HLE(cellDmux, cellDmuxDisableEs) {
    Demuxer* d;
    Es* e;
    if (!get_es(ARG32(0), &d, &e)) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(d->mtx);
    d->es.erase(std::find(d->es.begin(), d->es.end(), e));
    {
        std::lock_guard<std::mutex> lk2(g_mtx);
        g_es.erase(e->handle);
    }
    d->cv.notify_all();
    RET(0);
}
HLE(cellDmux, cellDmuxResetEs) {
    Demuxer* d;
    Es* e;
    if (!get_es(ARG32(0), &d, &e)) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(d->mtx);
    e->queue.clear();
    e->got = 0;
    e->cur.clear();
    e->pending.clear();
    e->next_pts = e->next_dts = TS_INVALID;
    e->tail = 0;
    d->cv.notify_all();
    RET(0);
}
// (esHandle, const CellDmuxAuInfo** info, const void** specific)
HLE(cellDmux, cellDmuxGetAu) {
    Demuxer* d;
    Es* e;
    if (!get_es(ARG32(0), &d, &e)) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(d->mtx);
    if (e->got >= e->queue.size()) RET(ERR_EMPTY);
    const Au& a = e->queue[e->got++];  // (each AU is handed out once; PeekAu would look without moving on)
    if (ARG32(1)) vm_w32(ARG32(1), a.info);
    if (ARG32(2)) vm_w32(ARG32(2), a.info + 48);  // codec-specific info: zeros
    RET(0);
}
HLE(cellDmux, cellDmuxReleaseAu) {
    Demuxer* d;
    Es* e;
    if (!get_es(ARG32(0), &d, &e)) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(d->mtx);
    if (!e->got) RET(ERR_SEQ);
    e->queue.pop_front();
    e->got--;
    d->cv.notify_all();
    RET(0);
}
// Finish the AU being gathered (end of stream), then FLUSH_DONE.
HLE(cellDmux, cellDmuxFlushEs) {
    Demuxer* d;
    Es* e;
    if (!get_es(ARG32(0), &d, &e)) RET(ERR_ARG);
    std::thread([d, e] {
        std::unique_lock<std::mutex> lk(d->mtx);
        finish_au(d, e, lk);
        post_es(d, e, ES_MSG_FLUSH_DONE, 0);
    }).detach();
    RET(0);
}
