// SPU instruction interpreter, and dispatch to compiled blocks (generated\spu).
#include <algorithm>
#include <array>
#include <unordered_map>
#include <utility>

#include "spu/spu_exec.h"

namespace spu {

static u8 g_dec[2048];  // indexed by the top 11 bits

static void fill(int bits, u32 code, Op op) {
    int span = 1 << (11 - bits);
    for (int i = 0; i < span; i++) g_dec[(code << (11 - bits)) | i] = op;
}

static struct DecInit {
    DecInit() {
        // longest opcodes last so they override shorter prefixes that share bits
        fill(4, 0x8, O_SELB); fill(4, 0xB, O_SHUFB); fill(4, 0xC, O_MPYA); fill(4, 0xD, O_FNMS);
        fill(4, 0xE, O_FMA); fill(4, 0xF, O_FMS);
        fill(7, 0x08, O_HBRA); fill(7, 0x09, O_HBRR); fill(7, 0x21, O_ILA);
        const std::pair<u32, Op> ri10[] = {
            {0x04, O_ORI}, {0x05, O_ORHI}, {0x06, O_ORBI}, {0x0C, O_SFI}, {0x0D, O_SFHI}, {0x14, O_ANDI},
            {0x15, O_ANDHI}, {0x16, O_ANDBI}, {0x1C, O_AI}, {0x1D, O_AHI}, {0x24, O_STQD}, {0x34, O_LQD},
            {0x44, O_XORI}, {0x45, O_XORHI}, {0x46, O_XORBI}, {0x4C, O_CGTI}, {0x4D, O_CGTHI}, {0x4E, O_CGTBI},
            {0x4F, O_HGTI}, {0x5C, O_CLGTI}, {0x5D, O_CLGTHI}, {0x5E, O_CLGTBI}, {0x5F, O_HLGTI}, {0x74, O_MPYI},
            {0x75, O_MPYUI}, {0x7C, O_CEQI}, {0x7D, O_CEQHI}, {0x7E, O_CEQBI}, {0x7F, O_HEQI}};
        for (auto& p : ri10) fill(8, p.first, p.second);
        const std::pair<u32, Op> ri16[] = {
            {0x040, O_BRZ}, {0x041, O_STQA}, {0x042, O_BRNZ}, {0x044, O_BRHZ}, {0x046, O_BRHNZ}, {0x047, O_STQR},
            {0x060, O_BRA}, {0x061, O_LQA}, {0x062, O_BRASL}, {0x064, O_BR}, {0x065, O_FSMBI}, {0x066, O_BRSL},
            {0x067, O_LQR}, {0x081, O_IL}, {0x082, O_ILHU}, {0x083, O_ILH}, {0x0C1, O_IOHL}};
        for (auto& p : ri16) fill(9, p.first, p.second);
        fill(10, 0x1D8, O_CFLTS); fill(10, 0x1D9, O_CFLTU); fill(10, 0x1DA, O_CSFLT); fill(10, 0x1DB, O_CUFLT);
        const std::pair<u32, Op> rr[] = {
            {0x000, O_STOP}, {0x001, O_LNOP}, {0x002, O_SYNC}, {0x003, O_DSYNC}, {0x00C, O_MFSPR}, {0x00D, O_RDCH},
            {0x00F, O_RCHCNT}, {0x040, O_SF}, {0x041, O_OR}, {0x042, O_BG}, {0x048, O_SFH}, {0x049, O_NOR},
            {0x053, O_ABSDB}, {0x058, O_ROT}, {0x059, O_ROTM}, {0x05A, O_ROTMA}, {0x05B, O_SHL}, {0x05C, O_ROTH},
            {0x05D, O_ROTHM}, {0x05E, O_ROTMAH}, {0x05F, O_SHLH}, {0x078, O_ROTI}, {0x079, O_ROTMI},
            {0x07A, O_ROTMAI}, {0x07B, O_SHLI}, {0x07C, O_ROTHI}, {0x07D, O_ROTHMI}, {0x07E, O_ROTMAHI},
            {0x07F, O_SHLHI}, {0x0C0, O_A}, {0x0C1, O_AND}, {0x0C2, O_CG}, {0x0C8, O_AH}, {0x0C9, O_NAND},
            {0x0D3, O_AVGB}, {0x10C, O_MTSPR}, {0x10D, O_WRCH}, {0x128, O_BIZ}, {0x129, O_BINZ}, {0x12A, O_BIHZ},
            {0x12B, O_BIHNZ}, {0x140, O_STOPD}, {0x144, O_STQX}, {0x1A8, O_BI}, {0x1A9, O_BISL}, {0x1AA, O_IRET},
            {0x1AB, O_BISLED}, {0x1AC, O_HBR}, {0x1B0, O_GB}, {0x1B1, O_GBH}, {0x1B2, O_GBB}, {0x1B4, O_FSM},
            {0x1B5, O_FSMH}, {0x1B6, O_FSMB}, {0x1B8, O_FREST}, {0x1B9, O_FRSQEST}, {0x1C4, O_LQX},
            {0x1CC, O_ROTQBYBI}, {0x1CD, O_ROTQMBYBI}, {0x1CF, O_SHLQBYBI}, {0x1D4, O_CBX}, {0x1D5, O_CHX},
            {0x1D6, O_CWX}, {0x1D7, O_CDX}, {0x1D8, O_ROTQBI}, {0x1D9, O_ROTQMBI}, {0x1DB, O_SHLQBI},
            {0x1DC, O_ROTQBY}, {0x1DD, O_ROTQMBY}, {0x1DF, O_SHLQBY}, {0x1F0, O_ORX}, {0x1F4, O_CBD},
            {0x1F5, O_CHD}, {0x1F6, O_CWD}, {0x1F7, O_CDD}, {0x1F8, O_ROTQBII}, {0x1F9, O_ROTQMBII},
            {0x1FB, O_SHLQBII}, {0x1FC, O_ROTQBYI}, {0x1FD, O_ROTQMBYI}, {0x1FF, O_SHLQBYI}, {0x201, O_NOP},
            {0x240, O_CGT}, {0x241, O_XOR}, {0x248, O_CGTH}, {0x249, O_EQV}, {0x250, O_CGTB}, {0x253, O_SUMB},
            {0x258, O_HGT}, {0x2A5, O_CLZ}, {0x2A6, O_XSWD}, {0x2AE, O_XSHW}, {0x2B4, O_CNTB}, {0x2B6, O_XSBH},
            {0x2C0, O_CLGT}, {0x2C1, O_ANDC}, {0x2C2, O_FCGT}, {0x2C3, O_DFCGT}, {0x2C4, O_FA}, {0x2C5, O_FS},
            {0x2C6, O_FM}, {0x2C8, O_CLGTH}, {0x2C9, O_ORC}, {0x2CA, O_FCMGT}, {0x2CB, O_DFCMGT}, {0x2CC, O_DFA},
            {0x2CD, O_DFS}, {0x2CE, O_DFM}, {0x2D0, O_CLGTB}, {0x2D8, O_HLGT}, {0x35C, O_DFMA}, {0x35D, O_DFMS},
            {0x35E, O_DFNMS}, {0x35F, O_DFNMA}, {0x3C0, O_CEQ}, {0x3CE, O_MPYHHU}, {0x340, O_ADDX}, {0x341, O_SFX},
            {0x342, O_CGX}, {0x343, O_BGX}, {0x346, O_MPYHHA}, {0x34E, O_MPYHHAU}, {0x398, O_FSCRRD},
            {0x3B8, O_FESD}, {0x3B9, O_FRDS}, {0x3BA, O_FSCRWR}, {0x3BF, O_DFTSV}, {0x3C2, O_FCEQ},
            {0x3C3, O_DFCEQ}, {0x3C4, O_MPY}, {0x3C5, O_MPYH}, {0x3C6, O_MPYHH}, {0x3C7, O_MPYS}, {0x3C8, O_CEQH},
            {0x3CA, O_FCMEQ}, {0x3CB, O_DFCMEQ}, {0x3CC, O_MPYU}, {0x3D0, O_CEQB}, {0x3D4, O_FI}, {0x3D8, O_HEQ}};
        for (auto& p : rr) fill(11, p.first, p.second);
    }
} g_dec_init;


// ---- dispatch ------------------------------------------------------------------------------
typedef bool (*ExecFn)(Thread&, v128*, u32, u32, u32&);
template <int OP>
static bool exec_fn(Thread& t, v128* g, u32 w, u32 pc, u32& npc) {
    return exec<OP>(t, t.ls, g, w, pc, npc);
}
template <int... I>
static constexpr std::array<ExecFn, sizeof...(I)> make_exec_table(std::integer_sequence<int, I...>) {
    return {&exec_fn<I>...};
}
static constexpr auto k_exec = make_exec_table(std::make_integer_sequence<int, O_COUNT>{});

Op decode_op(u32 w) { return (Op)g_dec[w >> 21]; }

// Instructions after which execution may not continue at pc + 4: they end a block.
static bool ends_block(Op op) {
    switch (op) {
    case O_BR: case O_BRA: case O_BRSL: case O_BRASL: case O_BI: case O_BISL: case O_IRET: case O_BISLED:
    case O_BRZ: case O_BRNZ: case O_BRHZ: case O_BRHNZ: case O_BIZ: case O_BINZ: case O_BIHZ: case O_BIHNZ:
    case O_STOP: case O_STOPD: case O_UNK:
        return true;
    default:
        return false;
    }
}
static const u32 MAX_BLOCK = 256;

// ---- compiled blocks -------------------------------------------------------------------------
// Blocks are found by (pc, words); every distinct block the interpreter runs is appended to
// run\spu_blocks.txt for tools\spu_gen.py, which turns them into generated\spu (rebuild to use them).
// A thread caches the block for each pc and checks its words are still in LS before running it,
// since jobs are loaded over each other all the time.
static std::mutex g_blk_mtx;
static std::unordered_map<u64, const BlockInfo*> g_blk_map;  // hash -> compiled block or a miss entry
static bool g_blk_ready;
static FILE* g_blk_log;
static bool g_blk_use = true, g_blk_record = true;

static u64 block_hash(const u8* ls, u32 pc, u32* n_out) {
    u64 h = 0xcbf29ce484222325ull ^ pc;
    u32 n = 0, a = pc;
    while (n < MAX_BLOCK && a < LS_SIZE) {
        u32 raw;
        memcpy(&raw, ls + a, 4);
        h = (h ^ raw) * 0x100000001b3ull;
        n++;
        a += 4;
        if (ends_block((Op)g_dec[__builtin_bswap32(raw) >> 21])) break;
    }
    *n_out = n;
    return h;
}

static void natives_install(std::unordered_map<u64, const BlockInfo*>& map);

static void blocks_init() {
    // under g_blk_mtx
    g_blk_ready = true;
    g_blk_use = !getenv("GT6_SPU_INTERP");
    g_blk_record = !getenv("GT6_SPU_NORECORD");
    for (u32 i = 0; i < g_spu_block_count; i++) g_blk_map[g_spu_blocks[i].hash] = &g_spu_blocks[i];
    if (g_blk_use) natives_install(g_blk_map);
    if (g_blk_record) g_blk_log = fopen("spu_blocks.txt", "a");
    LOGI("SPU: %u compiled blocks%s", g_spu_block_count, g_blk_use ? "" : " (not used: GT6_SPU_INTERP)");
}

// A hash of the page's lines that ever held checked code, and of which those are (see Thread::BlockSlot): never 0.
static inline u64 mum(u64 a, u64 b) {
    const unsigned __int128 r = (unsigned __int128)a * b;
    return (u64)r ^ (u64)(r >> 64);
}
static __attribute__((noinline)) u64 page_id(const Thread& t, u32 p) {
    u64 bits = t.code_lines[p];
    const u8* base = t.ls + ((size_t)p << 12);
    u64 h0 = bits ^ 0x9E3779B97F4A7C15ull, h1 = (u64)p + 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    while (bits) {
        u64 w[8];
        memcpy(w, base + (size_t)__builtin_ctzll(bits) * 64, 64);
        bits &= bits - 1;
        h0 = mum(w[0] ^ 0xA0761D6478BD642Full, w[1] ^ h0);
        h1 = mum(w[2] ^ 0xE7037ED1A0B428DBull, w[3] ^ h1);
        h2 = mum(w[4] ^ 0x8EBC6AF09C88C6E3ull, w[5] ^ h2);
        h3 = mum(w[6] ^ 0x589965CC75374CC3ull, w[7] ^ h3);
    }
    const u64 h = mum(mum(h0 ^ 0x1D8E4E27C47D124Full, h1 ^ h2), h3 ^ 0xEB44ACCAB455D165ull);
    return (h >> 1) | 1;
}
// A page written from outside is looked at: the generation its content had the last time it was here, with the
// lines that were live then; for content not met before a new generation with no live lines yet (remembered when
// `remember`: the dispatcher is about to check blocks under it). (Another thread writing into this LS gives the page
// a generation of its own from that thread: this one only goes in over a zero.)
static __attribute__((noinline)) u64 page_resolve(Thread& t, u32 p, bool remember) {
    const u64 h = page_id(t, p);
    Thread::PageId& e = t.page_ids[(h * 0x9E3779B97F4A7C15ull) >> 49];
    u64 g, lines = 0;
    Thread::PageId* from = nullptr;
    if (e.hash == h && e.gen) {
        g = e.gen;
        lines = e.lines;
        from = &e;
    } else if (remember) {
        e.hash = h;
        e.gen = g = ++t.id_seq;
        e.lines = 0;
        from = &e;
    } else {
        g = ++t.gen_seq;
    }
    u64 zero = 0;
    if (!__atomic_compare_exchange_n(&t.ls_gen[p], &zero, g, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        t.live_lines[p] = t.code_lines[p];  // (written from another thread meanwhile: its generation, every line counts)
        t.cur_id[p] = nullptr;
        return zero;
    }
    t.live_lines[p] = lines;
    t.cur_id[p] = from;
    return g;
}
static inline u64 page_gen(Thread& t, u32 p) {
    const u64 g = __atomic_load_n(&t.ls_gen[p], __ATOMIC_RELAXED);
    if (__builtin_expect(g != 0, 1)) return g;
    return page_resolve(t, p, true);
}

void store_into_code(Thread& t, u32 p, u32 line) {
    if (!__atomic_load_n(&t.ls_gen[p], __ATOMIC_RELAXED)) {
        // the page was written from outside and nothing has run in it since: is this line still code?
        page_resolve(t, p, false);
        if (!((t.live_lines[p] >> line) & 1)) return;
    }
    // A store into code: the page's blocks check their words again, and the lines of those that are still there
    // become live again as they do. (A line that was only data by now stays out, and later stores to it cost nothing.)
    t.ls_gen[p] = ++t.gen_seq;
    t.live_lines[p] = 0;
    t.cur_id[p] = nullptr;
}

static inline u32 gen_memo_index(u32 pc, u64 g0) { return (u32)(((g0 ^ pc) * 0x9E3779B97F4A7C15ull) >> 48); }

// The block c, whose words were just found at pc, goes into the slot.
static void slot_set(Thread& t, Thread::BlockSlot& s, const BlockInfo* c, u32 pc) {
    const u32 p0 = pc >> 12, p1 = (pc + c->n * 4 - 1) >> 12;
    s.fn = c->fn;
    s.b = c;
    s.n = c->n;
    s.p1 = (u16)p1;
    s.g0 = page_gen(t, p0);
    s.g1 = page_gen(t, p1);
    for (u32 p = p0; p <= p1; p++) {
        // its lines are live under the page's generation (and stay known for when this content is back), and count
        // as code for writes from outside from now on (a wider code_lines changes the content's hash: this
        // generation cannot come back then, which is right, since it says nothing about the new lines)
        const u32 lo = p == p0 ? (pc >> 6) & 63 : 0, hi = p == p1 ? ((pc + c->n * 4 - 1) >> 6) & 63 : 63;
        const u64 lines = (~0ull >> (63 - (hi - lo))) << lo;
        t.code_lines[p] |= lines;
        t.live_lines[p] |= lines;
        if (Thread::PageId* e = t.cur_id[p]; e && e->gen == t.ls_gen[p]) e->lines |= lines;
    }
    if (!((s.g0 | s.g1) >> 63)) {  // (store generations never come back)
        Thread::GenMemo& m = t.gen_memo[gen_memo_index(pc, s.g0)];
        m.g0 = s.g0;
        m.g1 = s.g1;
        m.b = c;
        m.pc = pc;
        m.p1 = p1;
    }
}

// The block's words still in LS: an inline compare, as most blocks are a few cache lines (memcmp's call and setup
// cost more than the compare itself, and job switches make this a hot path).
static inline bool same_words(const u8* a, const u32* w, u32 n) {
    const u8* b = (const u8*)w;
    u32 bytes = n * 4, i = 0;
    for (; i + 32 <= bytes; i += 32) {
        __m256i x = _mm256_xor_si256(_mm256_loadu_si256((const __m256i*)(a + i)), _mm256_loadu_si256((const __m256i*)(b + i)));
        if (!_mm256_testz_si256(x, x)) return false;
    }
    for (; i + 4 <= bytes; i += 4) {
        u32 x, y;
        memcpy(&x, a + i, 4);
        memcpy(&y, b + i, 4);
        if (x != y) return false;
    }
    return true;
}

static const BlockInfo* find_block(Thread& t, u32 pc) {
    Thread::BlockSlot& slot = t.blocks[pc >> 2];
    if (const BlockInfo* c = slot.b) {
        // unchanged LS pages since its words were checked, or the same contents back in them: still the same code
        const u64 g0 = page_gen(t, pc >> 12);
        if (slot.g0 == g0 && slot.g1 == page_gen(t, slot.p1)) return c->fn ? c : nullptr;
        // the job that was here before, back as it was: the two change places
        if (const BlockInfo* a = slot.alt; a && slot.ag0 == g0 && slot.ag1 == page_gen(t, slot.ap1)) {
            t.st_alt++;
            std::swap(slot.g0, slot.ag0);
            std::swap(slot.g1, slot.ag1);
            std::swap(slot.p1, slot.ap1);
            slot.alt = c;
            slot.b = a;
            slot.n = a->n;
            slot.fn = a->fn;
            return a->fn ? a : nullptr;
        }
        // a block met here before under these content ids
        if (const Thread::GenMemo& m = t.gen_memo[gen_memo_index(pc, g0)]; m.b && m.pc == pc && m.g0 == g0 && m.g1 == page_gen(t, m.p1)) {
            t.st_memo++;
            slot.alt = c;
            slot.ag0 = slot.g0;
            slot.ag1 = slot.g1;
            slot.ap1 = slot.p1;
            slot.b = m.b;
            slot.g0 = m.g0;
            slot.g1 = m.g1;
            slot.p1 = (u16)m.p1;
            slot.n = m.b->n;
            slot.fn = m.b->fn;
            return m.b->fn ? m.b : nullptr;
        }
        t.st_verify++;
        if (same_words(t.ls + pc, c->words, c->n)) {
            t.st_same++;
            if ((g0 | page_gen(t, slot.p1)) >> 63) t.st_same_store++;
            slot_set(t, slot, c, pc);
            return c->fn ? c : nullptr;
        }
        // another job's code: usually the one that was here before
        const BlockInfo* alt = slot.alt;
        slot.alt = c;
        slot.ag0 = slot.g0;
        slot.ag1 = slot.g1;
        slot.ap1 = slot.p1;
        if (alt && same_words(t.ls + pc, alt->words, alt->n)) {
            slot_set(t, slot, alt, pc);
            return alt->fn ? alt : nullptr;
        }
    }
    u32 n;
    u64 h = block_hash(t.ls, pc, &n);
    // jobs swapped in and out of the same LS keep coming back: each thread remembers the blocks it
    // has met, so only a block new to the thread takes the shared lock
    static thread_local std::unordered_map<u64, const BlockInfo*> known;
    t.st_known++;
    auto kn = known.find(h);
    if (kn != known.end() && kn->second->pc == pc && kn->second->n == n &&
        same_words(t.ls + pc, kn->second->words, n)) {
        slot_set(t, slot, kn->second, pc);
        return kn->second->fn ? kn->second : nullptr;
    }
    t.st_shared++;
    std::lock_guard<std::mutex> lk(g_blk_mtx);
    if (!g_blk_ready) blocks_init();
    const BlockInfo* c;
    auto it = g_blk_map.find(h);
    if (it == g_blk_map.end() || it->second->pc != pc || it->second->n != n ||
        memcmp(t.ls + pc, it->second->words, n * 4) != 0) {
        // not compiled: remember the words so the next visit is a cheap check, and record it once
        u32* words = new u32[n];
        memcpy(words, t.ls + pc, n * 4);
        BlockInfo* miss = new BlockInfo{h, pc, n, words, nullptr};
        bool fresh = it == g_blk_map.end();
        if (fresh) g_blk_map[h] = miss;
        if (fresh && g_blk_log) {
            fprintf(g_blk_log, "%05x %016llx %u", pc, (unsigned long long)h, n);
            for (u32 i = 0; i < n; i++) {
                u32 w = __builtin_bswap32(words[i]);
                fprintf(g_blk_log, " %08x:%u", w, (unsigned)g_dec[w >> 21]);
            }
            fputc('\n', g_blk_log);
            fflush(g_blk_log);
        }
        c = miss;
    } else {
        c = it->second;
    }
    if (c->pc == pc && c->n == n) known[h] = c;
    slot_set(t, slot, c, pc);
    return c->fn ? c : nullptr;
}

#include "spu/spu_native.h"

// SPU interrupts: with IE set, a pending enabled event diverts execution to LS 0.
static u32 check_irq(Thread& t, u32 npc) {
    if (!t.event_mask) return npc;  // nothing can be pending (only this thread writes the mask)
    t.st_irq++;
    bool pending;
    {
        std::lock_guard<std::mutex> lk(t.mtx);
        update_events(t);
        pending = (t.event_stat & t.event_mask) != 0;
    }
    if (!pending) return npc;
    t.srr0 = npc & 0x3FFFC;
    t.ie = false;
    return 0;
}

// Debug (GT6_SPU_VERIFY): run a compiled block, then the interpreter over the same block from the
// same state, and report blocks whose results differ (blocks touching channels are skipped).
static u32 verify_block(Thread& t, const BlockInfo* b) {
    for (u32 k = 0; k < b->n; k++) {
        Op op = (Op)g_dec[__builtin_bswap32(b->words[k]) >> 21];
        if (op == O_RDCH || op == O_WRCH || op == O_RCHCNT || op == O_STOP || op == O_STOPD) return b->fn(t);
    }
    static thread_local std::vector<u8> ls0, ls1;
    static thread_local v128 g0[128], g1[128];
    ls0.assign(t.ls, t.ls + LS_SIZE);
    memcpy(g0, t.gpr, sizeof(g0));
    u64 insts0 = t.insts;
    u32 npc_c = b->fn(t);
    // a block that loops on itself runs its iterations in compiled form (adding n per extra one)
    u64 passes = (t.insts - insts0) / b->n + 1;
    t.insts = insts0;
    ls1.assign(t.ls, t.ls + LS_SIZE);
    memcpy(g1, t.gpr, sizeof(g1));
    memcpy(t.ls, ls0.data(), LS_SIZE);
    memcpy(t.gpr, g0, sizeof(g0));
    u32 npc = b->pc;
    for (u64 p = 0; p < passes; p++) {
        u32 pc = b->pc;
        for (u32 k = 0; k < b->n; k++, pc += 4) {
            u32 w = __builtin_bswap32(b->words[k]);
            npc = pc + 4;
            k_exec[g_dec[w >> 21]](t, t.gpr, w, pc, npc);
        }
    }
    static std::atomic<int> reported{0};
    static std::mutex seen_mtx;
    static std::unordered_map<u64, bool> seen;
    bool bad = npc != npc_c || memcmp(g1, t.gpr, sizeof(g1)) != 0 || memcmp(ls1.data(), t.ls, LS_SIZE) != 0;
    {  // (diagnostics: how many runs were compared)
        static std::atomic<u64> checked{0};
        u64 c = ++checked;
        if ((c & (c - 1)) == 0 && c >= 1024) LOGI("SPU verify: %llu block runs compared", (unsigned long long)c);
    }
    if (bad) {
        std::lock_guard<std::mutex> lk(seen_mtx);
        if (seen[b->hash]) bad = false;  // each block once
        seen[b->hash] = true;
    }
    if (bad && reported++ < 12) {
        LOGW("SPU verify: block %016llx at %05x differs (npc %05x compiled %05x)", (unsigned long long)b->hash, b->pc,
             npc, npc_c);
        for (int r = 0; r < 128; r++)
            if (memcmp(&g1[r], &t.gpr[r], 16))
                LOGW("  r%d interp %08x %08x %08x %08x compiled %08x %08x %08x %08x", r, GW(t.gpr[r], 0),
                     GW(t.gpr[r], 1), GW(t.gpr[r], 2), GW(t.gpr[r], 3), GW(g1[r], 0), GW(g1[r], 1), GW(g1[r], 2),
                     GW(g1[r], 3));
        std::string ops;
        for (u32 k = 0; k < b->n; k++) ops += " " + std::to_string(g_dec[__builtin_bswap32(b->words[k]) >> 21]);
        LOGW("  ops:%s", ops.c_str());
    }
    return npc;  // the interpreter's result stands
}

// Debug (GT6_SPU_BLOCKPROF): every 256th compiled block call is counted by (thread name, block); the
// report lists the most called blocks since the last report.
static std::mutex g_bp_mtx;
static std::unordered_map<const BlockInfo*, u64> g_bp_counts[8];
static void blockprof_sample(Thread& t, const BlockInfo* b) {
    std::lock_guard<std::mutex> lk(g_bp_mtx);
    g_bp_counts[t.name.rfind("PDI", 0) == 0 ? 0 : 1][b]++;
}
void blockprof_report() {
    std::lock_guard<std::mutex> lk(g_bp_mtx);
    for (int k = 0; k < 2; k++) {
        std::vector<std::pair<u64, const BlockInfo*>> v;
        u64 total = 0;
        for (auto& e : g_bp_counts[k]) {
            v.push_back({e.second, e.first});
            total += e.second;
        }
        if (!total) continue;
        std::sort(v.rbegin(), v.rend());
        LOGI("SPU block calls (%s threads): %llu samples, %zu blocks", k ? "other" : "PDI", (unsigned long long)total, v.size());
        for (size_t i = 0; i < v.size() && i < 60; i++)
            LOGI("  %5.2f%% pc %05x n %3u %016llx", 100.0 * v[i].first / total, v[i].second->pc, v[i].second->n,
                 (unsigned long long)v[i].second->hash);
        g_bp_counts[k].clear();
    }
}

// Debug (GT6_SPU_CONSTPROF=<hash>,<hash>...): which registers hold the same value at every entry of those
// blocks; written to spu_const_hints.txt (hash register word0..word3, host lanes) for tools\spu_gen.py,
// which compiles a version of the block for those values behind a check that they are there.
static void constprof_entry(Thread& t, const BlockInfo* b) {
    static const char* spec = getenv("GT6_SPU_CONSTPROF");
    if (!spec || !strstr(spec, [&] { static thread_local char h[20]; snprintf(h, sizeof(h), "%016llx", (unsigned long long)b->hash); return h; }())) return;
    struct Prof {
        v128 base[128];
        bool stable[128];
        u64 n = 0;
    };
    static std::mutex mtx;
    static std::unordered_map<u64, Prof> profs;
    std::lock_guard<std::mutex> lk(mtx);
    Prof& p = profs[b->hash];
    if (!p.n) {
        memcpy(p.base, t.gpr, sizeof(p.base));
        memset(p.stable, 1, sizeof(p.stable));
    } else {
        for (int r = 0; r < 128; r++)
            if (p.stable[r] && memcmp(&p.base[r], &t.gpr[r], 16)) p.stable[r] = false;
    }
    if ((++p.n & 0xFFF) == 0) {
        if (FILE* f = fopen("spu_const_hints.txt", "w")) {
            for (auto& e : profs)
                for (int r = 0; r < 128; r++)
                    if (e.second.stable[r])
                        fprintf(f, "%016llx %d %08x %08x %08x %08x\n", (unsigned long long)e.first, r, e.second.base[r].w[0], e.second.base[r].w[1],
                                e.second.base[r].w[2], e.second.base[r].w[3]);
            fclose(f);
        }
    }
}

// Debug (GT6_SPU_CAPTURE=<pc hex>[,<captures>[,<every n-th call>[,<from seconds>]]]): at the entry of the
// function at pc and at its return (pc = its link register, same stack pointer), writes LS and registers
// to cap_<pc>_<n>_in.bin / _out.bin: test vectors for native versions of SPU kernels.
static void capture_write(Thread& t, u32 pc0, int id, const char* what) {
    char name[64];
    snprintf(name, sizeof(name), "cap_%05x_%03d_%s.bin", pc0, id, what);
    if (FILE* f = fopen(name, "wb")) {
        fwrite(t.ls, 1, LS_SIZE, f);
        fwrite(t.gpr, 1, sizeof(t.gpr), f);
        fclose(f);
    }
}
static void capture_check(Thread& t, u32 pc) {
    static const char* spec = getenv("GT6_SPU_CAPTURE");
    if (!spec) return;
    static const u32 cap_pc = (u32)strtoul(spec, nullptr, 16);
    static const int cap_max = strchr(spec, ',') ? atoi(strchr(spec, ',') + 1) : 8;
    static const int cap_every = [] {
        const char* c = strchr(spec, ',');
        c = c ? strchr(c + 1, ',') : nullptr;
        return c ? atoi(c + 1) : 1;
    }();
    static const u64 cap_from = [] {
        const char* c = strchr(spec, ',');
        c = c ? strchr(c + 1, ',') : nullptr;
        c = c ? strchr(c + 1, ',') : nullptr;
        return host_time_us() + (c ? (u64)(atof(c + 1) * 1e6) : 0);
    }();
    static std::atomic<int> calls{0}, taken{0};
    static thread_local bool open;
    static thread_local u32 ret, sp;
    static thread_local int id;
    if (open) {
        if (pc == ret && pref(t.gpr[1].i) == sp) {
            capture_write(t, cap_pc, id, "out");
            open = false;
        }
        return;
    }
    if (pc != cap_pc || host_time_us() < cap_from) return;
    if (calls++ % cap_every != 0) return;
    id = taken++;
    if (id >= cap_max) return;
    capture_write(t, cap_pc, id, "in");
    open = true;
    ret = pref(t.gpr[0].i) & 0x3FFFC;
    sp = pref(t.gpr[1].i);
}

// The block call with everything diagnostic around it (only when some debug feature is on).
static u32 call_block_debug(Thread& t, const BlockInfo* b, u32 pc) {
    static const u32 trip_pc = getenv("GT6_SPU_TRIPS") ? (u32)strtoul(getenv("GT6_SPU_TRIPS"), nullptr, 16) : ~0u;
    u64 before = t.insts;
    // GT6_SPU_VERIFY=1 checks every block, =<hash hex> only that one (the rest at full speed)
    static const bool verify = getenv("GT6_SPU_VERIFY") != nullptr;
    static const u64 verify_only = verify ? strtoull(getenv("GT6_SPU_VERIFY"), nullptr, 16) : 0;
    bool check = verify && (verify_only <= 1 || b->hash == verify_only);
    t.st_calls++;
    static const bool blockprof = getenv("GT6_SPU_BLOCKPROF") != nullptr;
    if (blockprof && (t.st_calls & 255) == 0) blockprof_sample(t, b);
    {  // GT6_SPU_STALE=1: every block about to run is compared with the words in LS (a check of the page generations)
        static const bool stale = getenv("GT6_SPU_STALE") != nullptr;
        static std::atomic<u64> checked{0}, bad{0};
        if (stale) {
            const u64 n = ++checked;
            if (!same_words(t.ls + pc, b->words, b->n) && bad++ < 20)
                LOGE("SPU stale block: %s pc %05x, block %016llx (%u words) is not what LS holds", t.name.c_str(), pc, (unsigned long long)b->hash, b->n);
            if ((n & (n - 1)) == 0 && n >= (1u << 20)) LOGI("SPU stale check: %llu blocks compared, %llu stale", (unsigned long long)n, (unsigned long long)bad.load());
        }
    }
    capture_check(t, pc);
    constprof_entry(t, b);
    u32 npc = check ? verify_block(t, b) : b->fn(t);
    if (pc == trip_pc) {  // how many iterations a self-looping block runs per entry
        static std::atomic<u64> entries, iters;
        entries++;
        iters += (t.insts - before) / b->n + 1;
        if ((entries & 0xFFFFF) == 0) LOGI("SPU block %05x: %.1f iterations per entry", pc, (double)iters / entries);
    }
    if (npc == ~0u) return npc;
    if (pc < 0x3000) t.insts_low += b->n;
    t.btrace[t.bpos++ & 31] = npc;
    return npc;
}

// GT6_XF_SELFTEST=<millions>: xf_op4 against its reference on random operands, weighted to the edges of the range
// (run on the first SPU thread, which has the SPU's rounding and flush modes set).
static void xf_selftest() {
    static std::atomic<bool> done{false};
    const char* e = getenv("GT6_XF_SELFTEST");
    if (!e || done.exchange(true)) return;
    const u64 n = (u64)atoi(e) * 1000000ull;
    u64 s = 0x9E3779B97F4A7C15ull, bad = 0;
    const auto rnd = [&] {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    };
    static const u32 exps[] = {0, 1, 2, 3, 24, 63, 64, 100, 125, 126, 127, 128, 129, 150, 189, 190, 191, 192, 230, 252, 253, 254, 255};
    const auto operand = [&] {
        const u64 r = rnd();
        u32 ex = (r & 3) ? exps[(r >> 2) % (sizeof(exps) / sizeof(exps[0]))] : (u32)(r >> 8) & 0xFF;
        u32 man = (u32)(r >> 20) & 0x7FFFFF;
        if (((r >> 44) & 7) == 0) man = 0;
        if (((r >> 44) & 7) == 1) man = 0x7FFFFF;
        return (u32)(r >> 63) << 31 | ex << 23 | man;
    };
    for (u64 i = 0; i < n && bad < 10; i++) {
        alignas(16) u32 a[4], b[4], c[4], x[4], y[4];
        for (int k = 0; k < 4; k++) a[k] = operand(), b[k] = operand(), c[k] = operand();
        const int op = (int)(i % 6);
        const __m128i va = _mm_load_si128((const __m128i*)a), vb = _mm_load_si128((const __m128i*)b), vc = _mm_load_si128((const __m128i*)c);
        _mm_store_si128((__m128i*)x, xf_pos0(xf_op4(op, va, vb, vc)));
        _mm_store_si128((__m128i*)y, xf_pos0(xf_op4_ref(op, va, vb, vc)));
        for (int k = 0; k < 4; k++)
            if (x[k] != y[k] && bad++ < 10) LOGE("xf selftest: op %d a %08x b %08x c %08x: %08x, reference %08x", op, a[k], b[k], c[k], x[k], y[k]);
    }
    LOGI("xf selftest: %llu million operations x 4 lanes compared, %llu differ", (unsigned long long)(n / 1000000), (unsigned long long)bad);
    // the whole of an operation as compiled blocks have it (xf_finish) against the way it was first written
    u64 bad2 = 0, redone = 0;
    for (u64 i = 0; i < n && bad2 < 10; i++) {
        alignas(16) u32 a[4], b[4], c[4], x[4], y[4];
        // (half of them with every operand inside the range, so that the native path is what is compared)
        for (int k = 0; k < 4; k++) {
            a[k] = operand(), b[k] = operand(), c[k] = operand();
            if (i & 8) {
                if ((a[k] & 0x7F800000) == 0x7F800000) a[k] ^= 0x01000000;
                if ((b[k] & 0x7F800000) == 0x7F800000) b[k] ^= 0x01000000;
                if ((c[k] & 0x7F800000) == 0x7F800000) c[k] ^= 0x01000000;
            }
        }
        const int op = (int)(i % 6);
        const __m128i va = _mm_load_si128((const __m128i*)a), vb = _mm_load_si128((const __m128i*)b), vc = _mm_load_si128((const __m128i*)c);
        const __m128 fa = _mm_castsi128_ps(va), fb = _mm_castsi128_ps(vb), fc = _mm_castsi128_ps(vc);
        const __m128i z = _mm_setzero_si128();
        __m128i vx, vy;
        switch (op) {
        case XF_A: vx = xf_finish<XF_A, false>(_mm_add_ps(fa, fb), va, vb, z), vy = xf_finish_ref<XF_A>(_mm_add_ps(fa, fb), va, vb, z); break;
        case XF_S: vx = xf_finish<XF_S, false>(_mm_sub_ps(fa, fb), va, vb, z), vy = xf_finish_ref<XF_S>(_mm_sub_ps(fa, fb), va, vb, z); break;
        case XF_M: vx = xf_finish<XF_M, false>(_mm_mul_ps(fa, fb), va, vb, z), vy = xf_finish_ref<XF_M>(_mm_mul_ps(fa, fb), va, vb, z); break;
        case XF_MA: vx = xf_finish<XF_MA, false>(_mm_fmadd_ps(fa, fb, fc), va, vb, vc), vy = xf_finish_ref<XF_MA>(_mm_fmadd_ps(fa, fb, fc), va, vb, vc); break;
        case XF_MS: vx = xf_finish<XF_MS, false>(_mm_fmsub_ps(fa, fb, fc), va, vb, vc), vy = xf_finish_ref<XF_MS>(_mm_fmsub_ps(fa, fb, fc), va, vb, vc); break;
        default: vx = xf_finish<XF_NMS, false>(_mm_fnmadd_ps(fa, fb, fc), va, vb, vc), vy = xf_finish_ref<XF_NMS>(_mm_fnmadd_ps(fa, fb, fc), va, vb, vc); break;
        }
        _mm_store_si128((__m128i*)x, vx);
        _mm_store_si128((__m128i*)y, vy);
        for (int k = 0; k < 4; k++) {
            if ((x[k] & 0x7FFFFFFF) >= 0x7F7FFFFF) redone++;
            if (x[k] != y[k] && bad2++ < 10) LOGE("xf finish selftest: op %d a %08x b %08x c %08x: %08x, reference %08x", op, a[k], b[k], c[k], x[k], y[k]);
        }
    }
    LOGI("xf finish selftest: %llu million operations x 4 lanes compared, %llu differ (%llu results at or past FLT_MAX)", (unsigned long long)(n / 1000000),
         (unsigned long long)bad2, (unsigned long long)redone);
}

void run(Thread& t) {
    xf_selftest();
    v128* g = t.gpr;
    // any of these debug features: blocks go through call_block_debug (status dumps show the recent branches)
    static const bool debug_on = getenv("GT6_SPU_VERIFY") || getenv("GT6_SPU_TRIPS") || getenv("GT6_SPU_BLOCKPROF") ||
                                 getenv("GT6_SPU_CAPTURE") || getenv("GT6_SPU_CONSTPROF") || getenv("GT6_FPS_SPUSTATS") || getenv("GT6_STATUS");
    const bool debug = debug_on;
    static const bool no_chain = getenv("GT6_SPU_NO_CHAIN") != nullptr;
    t.chain = !debug && !no_chain;
    if (!t.blocks) t.blocks = new Thread::BlockSlot[LS_SIZE / 4]();
    if (!t.gen_memo) t.gen_memo = new Thread::GenMemo[Thread::GEN_MEMO_SIZE]();
    if (!t.page_ids) t.page_ids = new Thread::PageId[Thread::PAGE_IDS]();
    const Thread::BlockSlot* const slots = t.blocks;
    for (;;) {
        if (t.stop_requested.load(std::memory_order_relaxed)) return;
        u32 pc = t.pc;
        const Thread::BlockSlot& s = slots[pc >> 2];
        u32 npc = 0, n = 0;
        if (__builtin_expect(s.fn && s.g0 == t.ls_gen[pc >> 12] && s.g1 == t.ls_gen[s.p1] && !debug, 1)) {
            n = s.n;
            npc = s.fn(t);
        } else if (const BlockInfo* b = g_blk_use ? find_block(t, pc) : nullptr) {
            n = b->n;
            npc = debug ? call_block_debug(t, b, pc) : b->fn(t);
        }
        if (n) {
            if (npc == ~0u) return;
            t.insts += n;
            // with interrupts enabled, pending events are checked every 16 blocks (each check
            // takes the thread lock unless no event is enabled; SPURS jobs run with interrupts on
            // most of the time)
            if (t.ie && (++t.irq_poll & 15) == 0) npc = check_irq(t, npc);
            t.pc = npc & 0x3FFFC;
            continue;
        }
        // interpret up to the end of the block
        for (u32 k = 0; k < MAX_BLOCK; k++) {
            u32 w = __builtin_bswap32(*(const u32*)(t.ls + (pc & 0x3FFFC)));
            u32 npc = pc + 4;
            Op op = (Op)g_dec[w >> 21];
            if (!k_exec[op](t, g, w, pc, npc)) return;
            if (npc != pc + 4) t.btrace[t.bpos++ & 31] = npc;
            // checked right after interrupts get enabled (often a one-instruction window) and every
            // 64 instructions while they stay enabled
            if (t.ie && (++t.irq_poll & 63) == 0) npc = check_irq(t, npc);
            t.insts++;
            t.st_interp++;
            t.pc = npc & 0x3FFFC;
            if (ends_block(op) || npc != pc + 4) break;
            pc = t.pc;
        }
    }
}

}  // namespace spu
