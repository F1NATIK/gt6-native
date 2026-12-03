// SPU (Synergistic Processor Unit) emulation: 256 KB local store, 128 x 128-bit registers,
// channel interface (mailboxes, signals, events, decrementer) and the MFC DMA engine.
// Registers use the same byte-reversed layout as PPU vectors (see ppu_vmx.h):
// the preferred slot (word 0) is host lane w[3].
#pragma once
#include "core/common.h"

#include <condition_variable>
#include <deque>

namespace spu {

constexpr u32 LS_SIZE = 0x40000;
constexpr u32 THREAD_BASE = 0xF0000000;   // SPU thread LS/problem-state window for SPU-to-SPU DMA
constexpr u32 THREAD_OFFSET = 0x00100000;
constexpr u32 SNR1_OFFSET = 0x5400C, SNR2_OFFSET = 0x5C00C;

enum Event : u32 {
    EV_MS = 0x1000, EV_A = 0x800, EV_LR = 0x400, EV_S1 = 0x200, EV_S2 = 0x100, EV_LE = 0x80, EV_ME = 0x40,
    EV_TM = 0x20, EV_MB = 0x10, EV_QV = 0x8, EV_SN = 0x2, EV_TG = 0x1,
};

struct Group;
struct BlockInfo;
struct Thread;
// Compiled blocks keep no registers for their caller: they may use all of them without saving any.
#define SPU_BLOCK __attribute__((preserve_none))
typedef u32 (SPU_BLOCK *BlockFn)(Thread& t);

struct Thread {
    u32 id = 0;
    u32 index = 0;  // SPU number inside the group
    Group* group = nullptr;
    std::string name;
    alignas(64) v128 gpr[128];
    u32 pc = 0;
    u8* ls = nullptr;
    // image + arguments (applied at group start)
    u32 entry = 0;
    std::vector<std::pair<u32, std::vector<u8>>> image;  // (ls address, bytes); fill segments are zero bytes
    u64 args[4] = {};

    // channels
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<u32> in_mbox;   // PPU -> SPU, 4 entries
    bool out_mbox_full = false;
    u32 out_mbox = 0;
    u32 snr[2] = {0, 0};
    bool snr_or[2] = {false, false};
    u32 event_mask = 0, event_stat = 0;
    u64 dec_start_tb = 0;
    u32 dec_start = 0;
    bool dec_running = false;

    // MFC
    u32 mfc_lsa = 0, mfc_eah = 0, mfc_eal = 0, mfc_size = 0, mfc_tag = 0;
    u32 tag_mask = 0, tag_update = 0;
    u32 tag_busy = 0;          // tags with a stalled DMA list
    u32 list_stall_stat = 0;   // MFC_RdListStallStat bits
    struct StalledList {
        bool active = false, put = false;
        u32 list = 0, index = 0, count = 0, lsa = 0;
    } stalled[32];
    u32 atomic_stat = 0;
    bool resv_valid = false;
    u32 resv_addr = 0;
    alignas(16) u8 resv_data[128];

    // spu port -> event queue (sys_spu_thread_connect_event / group_connect_event_all_threads)
    u32 port_queue[64] = {};
    // spu queue number -> event queue (sys_spu_thread_bind_queue)
    std::vector<std::pair<u32, u32>> bound_queues;

    // run state
    std::atomic<int> waiting_ch{-1};  // channel the thread is blocked on (diagnostics)
    u64 insts = 0;                    // executed instructions
    u64 insts_low = 0;                // of those, below LS 0x3000 (the SPURS kernel; diagnostics)
    bool ie = false;                  // interrupts enabled (bi/iret E/D flags)
    u32 srr0 = 0;                     // interrupt return address
    u32 irq_poll = 0;
    u32 bpos = 0, btrace[32] = {};    // recent taken-branch targets
    // dispatch statistics (diagnostics, GT6_FPS_SPUSTATS): compiled block calls, block word checks
    // after an LS page changed, per-thread / shared block map lookups, interpreted instructions,
    // interrupt checks
    u64 st_calls = 0, st_verify = 0, st_known = 0, st_shared = 0, st_interp = 0, st_irq = 0;
    u64 st_getllar = 0, st_putllc[2] = {};  // line loads; failed, succeeded conditional stores
    u64 st_same = 0, st_alt = 0;            // block word checks that found the same block again; blocks changing places with the one before
    u64 st_memo = 0;                        // blocks found by their pages' content ids
    u64 st_same_store = 0;                  // of st_same, those under a store generation (the SPU wrote into a code line)
    // Compiled (or known uncompiled) block per LS word, with the generations of the LS pages it spans
    // when its words were last checked: while both are what the pages have now, the words are still there.
    // A page's generation is one of
    //   0: lines that ever held checked code (code_lines) were written from outside (DMA, image loads, native
    //      kernels) and nobody has looked since. Whoever looks next hashes those lines and finds the page's
    //      content generation in page_ids: the same number as the last time they held exactly this. Jobs are
    //      loaded over each other all the time, and the same code back at the same place needs no second look
    //      at its blocks' words.
    //   top bit set: a count, new at each of the SPU's own stores into a line holding code that is checked
    //      NOW (live_lines; never seen twice).
    // live_lines belongs to the generation: a job's buffers often lie where another job's code was, and those
    // lines stop counting as code when the page's content is one not seen before, and count again when the old
    // content is back. Writes that miss these lines leave the generation alone.
    struct alignas(64) BlockSlot {
        BlockFn fn;             // compiled code (nullptr: not compiled, or nothing checked here yet)
        const BlockInfo* b;
        u64 g0, g1;
        const BlockInfo* alt;   // the block that was here before (jobs take turns at the same addresses),
        u64 ag0, ag1;           // and the generations it was last checked under
        u32 n;                  // b's size
        u16 p1, ap1;            // the last page of b and of alt
    };
    BlockSlot* blocks = nullptr;
    bool chain = false;  // compiled blocks go straight on to the next one (off while a debug feature watches every block)
    // Blocks met before, by where they start and the content ids of their pages: when a third job (or a tenth) takes
    // its turn at an address, the block is found here without hashing or comparing its words.
    struct GenMemo {
        u64 g0, g1;
        const BlockInfo* b;
        u32 pc;
        u32 p1;
    };
    static constexpr u32 GEN_MEMO_SIZE = 1u << 16;
    GenMemo* gen_memo = nullptr;
    u64 ls_gen[LS_SIZE / 4096] = {};
    u64 gen_seq = 1ull << 63;             // the last store generation given out
    u64 code_lines[LS_SIZE / 4096] = {};  // per page, a bit per 64-byte line that ever held checked code
    u64 live_lines[LS_SIZE / 4096] = {};  // per page, the lines of blocks checked under its generation as it is now
    struct PageId {
        u64 hash, gen, lines;             // a content met before: its generation, and the lines that were live under it
    };
    static constexpr u32 PAGE_IDS = 1u << 15;
    PageId* page_ids = nullptr;
    PageId* cur_id[LS_SIZE / 4096] = {};  // the entry each page's generation came from (it may have been reused since)
    u64 id_seq = 0;                       // the last content generation given out
    std::atomic<bool> stop_requested{false};
    bool running = false;
    bool exited = false;
    u32 exit_status = 0;
    u32 stop_code = 0;
    void* host = nullptr;
};

struct Group {
    u32 id = 0;
    std::string name;
    s32 prio = 0;
    u32 type = 0;
    std::vector<Thread*> threads;  // indexed by SPU number
    u32 num = 0;
    std::mutex mtx;
    std::condition_variable cv;
    bool started = false;
    u32 running = 0;
    u32 join_cause = 0;
    u32 exit_status = 0;
    bool joined_ready = false;
    u32 run_queue = 0;       // group event queue (SYS_SPU_THREAD_GROUP_EVENT_*)
    u32 event_types = 0;
};

void dump_threads();
void fps_stats();  // diagnostics (GT6_FPS_SPUSTATS): per-thread instruction and dispatch counts
void blockprof_report();  // diagnostics (GT6_SPU_BLOCKPROF): most called blocks since the last report
// Diagnostics: per running SPU thread, 0x80000000 if blocked on a channel | index << 24 | pc.
int sample_states(u32* out, int max);
extern std::atomic<u64> g_xf_slow;  // diagnostics: float lanes redone for the extended range (approximate count)
void xf_sample();        // diagnostics: where extended-range lanes come from (every 65536th)
void xf_sample_report();
// Host thread handles of the SPU threads that are running (profiling).
std::vector<void*> host_threads();
// SPU thread running on the calling host thread (nullptr on other threads).
Thread* current();

// Execute until the thread stops (stop instruction, exit, termination).
void run(Thread& t);

// Channel access from the PPU side.
bool write_in_mbox(Thread& t, u32 value);
void write_snr(Thread& t, int which, u32 value);

// DMA helper: resolve an effective address used by the MFC (main memory or another SPU's LS).
u8* ea_ptr(Thread& t, u32 ea, u32 size);

// LS [lsa, lsa + size) was written other than by the SPU's own stores (DMA, image load): compiled
// blocks there must check their words again.
inline void ls_written(Thread& t, u32 lsa, u32 size) {
    if (!size) return;
    u32 first = lsa & (LS_SIZE - 1);
    u32 last = std::min<u32>((lsa + size - 1) & (LS_SIZE - 1), LS_SIZE - 1);
    for (u32 p = first >> 12; p <= last >> 12; p++) {
        u32 lo = p == first >> 12 ? (first >> 6) & 63 : 0, hi = p == last >> 12 ? (last >> 6) & 63 : 63;
        u64 lines = (~0ull >> (63 - (hi - lo))) << lo;
        if (t.code_lines[p] & lines) t.ls_gen[p] = 0;
    }
}
// The same from a thread other than the SPU's own (another SPU's DMA into this LS, a PPU write to it): the pages get
// a generation never seen before, which the SPU's dispatcher cannot take for a page it has just looked at.
inline std::atomic<u64> g_ls_foreign_gen{3ull << 62};
inline void ls_written_foreign(Thread& t, u32 lsa, u32 size) {
    if (!size) return;
    const u32 first = lsa & (LS_SIZE - 1), last = std::min<u32>((lsa + size - 1) & (LS_SIZE - 1), LS_SIZE - 1);
    for (u32 p = first >> 12; p <= last >> 12; p++) {
        const u32 lo = p == first >> 12 ? (first >> 6) & 63 : 0, hi = p == last >> 12 ? (last >> 6) & 63 : 63;
        const u64 lines = (~0ull >> (63 - (hi - lo))) << lo;
        if (t.code_lines[p] & lines) __atomic_store_n(&t.ls_gen[p], g_ls_foreign_gen.fetch_add(1) + 1, __ATOMIC_RELAXED);
    }
}
// An SPU store is about to land in a line of page p holding live code (spu_interp.cpp).
void store_into_code(Thread& t, u32 p, u32 line);
inline void ls_written_all(Thread& t) {
    for (u64& g : t.ls_gen) g = 0;
}

// The end of a compiled block: on to the block at npc without going back through the dispatcher, when that block is
// compiled and its code is still what was checked. It does for the next block exactly what run() does between two
// blocks (stop request, interrupt poll, instruction count, pc), so nothing else changes; a block the dispatcher has
// to look at (not compiled, code pages written, an interrupt check due) returns to it as before. Every block ends in
// its own indirect jump this way, which the CPU predicts far better than the dispatcher's one call for all blocks.
#define SPU_CHAIN(t, npc)                                                                                      \
    do {                                                                                                       \
        if (__builtin_expect((npc) != ~0u && (t).chain, 1)) {                                                  \
            const u32 chain_pc = (npc) & 0x3FFFC;                                                              \
            const Thread::BlockSlot& chain_s = (t).blocks[chain_pc >> 2];                                      \
            if (chain_s.fn && chain_s.g0 == (t).ls_gen[chain_pc >> 12] && chain_s.g1 == (t).ls_gen[chain_s.p1] && \
                !(t).stop_requested.load(std::memory_order_relaxed) && !((t).ie && (((t).irq_poll + 1) & 15) == 0)) { \
                (t).irq_poll += (t).ie;                                                                        \
                (t).insts += chain_s.n;                                                                        \
                (t).pc = chain_pc;                                                                             \
                [[clang::musttail]] return chain_s.fn(t);                                                      \
            }                                                                                                  \
        }                                                                                                      \
    } while (0)

// Load an SPU ELF image (from guest memory) into an LS-image description.
bool parse_elf(const u8* elf, u32 size, u32* entry, std::vector<std::pair<u32, std::vector<u8>>>* segs);

}  // namespace spu
