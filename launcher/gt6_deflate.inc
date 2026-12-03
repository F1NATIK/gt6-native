// A deflate compressor that gives exactly the bytes GT6's own zlib 1.2.8 gives for the settings the game's update
// install uses (deflateInit2: level 6, raw deflate with a 32 KB window, memLevel 8, default strategy). The launcher
// needs the same bytes because the game's file tables record each file's compressed size in advance.
//
// Written for this launcher from the deflate format (RFC 1951) and zlib's documented behaviour at level 6: hash
// chains, lazy matching, blocks of 16383 symbols, and the choice between stored, fixed and dynamic blocks.
// Checked against the game's own output for every patched file of updates 1.07 to 1.22.
// Uses only the standard library.

namespace gtz {

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned u32;

class Deflater {
public:
    // Compresses `n` bytes into raw deflate data, appended to `out`. The input goes in as the game feeds it
    // (64 KB at a time, then finish), though the result does not depend on that.
    static void compress(const u8* in, size_t n, std::vector<u8>& out) {
        std::unique_ptr<Deflater> d(new Deflater(out));
        const size_t kChunk = 0x10000;
        size_t pos = 0;
        for (;;) {
            const size_t take = std::min(kChunk, n - pos);
            d->next_in_ = in + pos;
            d->avail_in_ = take;
            pos += take;
            const bool last = take < kChunk;  // as the game does: a short (or empty) read is the last one
            d->deflate(last ? kFinish : kNoFlush);
            if (last) break;
        }
    }

private:
    static constexpr int kNoFlush = 0, kFinish = 4;
    static constexpr int kWSize = 32768, kWMask = kWSize - 1, kWindow = 2 * kWSize;
    static constexpr int kHashBits = 15, kHashSize = 1 << kHashBits, kHashMask = kHashSize - 1, kHashShift = (kHashBits + 2) / 3;
    static constexpr int kMinMatch = 3, kMaxMatch = 258, kMinLookahead = kMaxMatch + kMinMatch + 1, kMaxDist = kWSize - kMinLookahead;
    static constexpr int kWinInit = kMaxMatch, kTooFar = 4096, kLitBufSize = 1 << (8 + 6);
    static constexpr int kGoodLength = 8, kMaxLazy = 16, kNiceLength = 128, kMaxChain = 128;  // level 6
    enum { kLengthCodes = 29, kLiterals = 256, kLCodes = kLiterals + 1 + kLengthCodes, kDCodes = 30, kBLCodes = 19 };
    enum { kHeapSize = 2 * kLCodes + 1, kMaxBits = 15, kMaxBLBits = 7, kEndBlock = 256 };
    enum { kRep3_6 = 16, kRepz3_10 = 17, kRepz11_138 = 18 };

    struct Ct {
        u16 fc = 0;  // frequency, or code
        u16 dl = 0;  // parent, or bit length
    };
    struct Desc {
        Ct* dyn;
        int max_code;
        const Ct* stat;
        const int* extra;
        int extra_base, elems, max_length;
    };

    // ---- static tables ----
    struct Tables {
        Ct ltree[kLCodes + 2], dtree[kDCodes];
        u8 dist_code[512], length_code[256];
        int base_length[kLengthCodes], base_dist[kDCodes];
        Tables() {
            int length = 0, code;
            for (code = 0; code < kLengthCodes - 1; code++) {
                base_length[code] = length;
                for (int n = 0; n < (1 << kExtraL[code]); n++) length_code[length++] = (u8)code;
            }
            length_code[length - 1] = (u8)code;  // length 258 has its own code
            base_length[kLengthCodes - 1] = 0;
            int dist = 0;
            for (code = 0; code < 16; code++) {
                base_dist[code] = dist;
                for (int n = 0; n < (1 << kExtraD[code]); n++) dist_code[dist++] = (u8)code;
            }
            dist >>= 7;
            for (; code < kDCodes; code++) {
                base_dist[code] = dist << 7;
                for (int n = 0; n < (1 << (kExtraD[code] - 7)); n++) dist_code[256 + dist++] = (u8)code;
            }
            u16 bl_count[kMaxBits + 1] = {};
            int n = 0;
            while (n <= 143) ltree[n++].dl = 8, bl_count[8]++;
            while (n <= 255) ltree[n++].dl = 9, bl_count[9]++;
            while (n <= 279) ltree[n++].dl = 7, bl_count[7]++;
            while (n <= 287) ltree[n++].dl = 8, bl_count[8]++;
            gen_codes(ltree, kLCodes + 1, bl_count);
            for (n = 0; n < kDCodes; n++) dtree[n].dl = 5, dtree[n].fc = (u16)reverse((unsigned)n, 5);
        }
    };
    static const Tables& tab() {
        static const Tables t;
        return t;
    }
    static constexpr int kExtraL[kLengthCodes] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static constexpr int kExtraD[kDCodes] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static constexpr int kExtraBL[kBLCodes] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 7};
    static constexpr u8 kBLOrder[kBLCodes] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    static unsigned reverse(unsigned code, int len) {
        unsigned r = 0;
        do r |= code & 1, code >>= 1, r <<= 1;
        while (--len > 0);
        return r >> 1;
    }
    static void gen_codes(Ct* tree, int max_code, const u16* bl_count) {
        u16 next[kMaxBits + 1];
        unsigned code = 0;
        for (int bits = 1; bits <= kMaxBits; bits++) next[bits] = (u16)(code = (code + bl_count[bits - 1]) << 1);
        for (int n = 0; n <= max_code; n++) {
            const int len = tree[n].dl;
            if (len) tree[n].fc = (u16)reverse(next[len]++, len);
        }
    }

    explicit Deflater(std::vector<u8>& out) : out_(out), window_(kWindow), prev_(kWSize), head_(kHashSize) {
        const Tables& t = tab();
        l_desc_ = {dyn_ltree_, 0, t.ltree, kExtraL, kLiterals + 1, kLCodes, kMaxBits};
        d_desc_ = {dyn_dtree_, 0, t.dtree, kExtraD, 0, kDCodes, kMaxBits};
        bl_desc_ = {bl_tree_, 0, nullptr, kExtraBL, 0, kBLCodes, kMaxBLBits};
        sym_d_.resize(kLitBufSize);
        sym_l_.resize(kLitBufSize);
        init_block();
    }

    // ---- input and the window ----
    void fill_window() {
        do {
            unsigned more = (unsigned)(kWindow - lookahead_ - strstart_);
            if (strstart_ >= kWSize + kMaxDist) {
                memcpy(&window_[0], &window_[kWSize], kWSize);
                match_start_ -= kWSize;
                strstart_ -= kWSize;
                block_start_ -= kWSize;
                for (auto& h : head_) h = (u16)(h >= kWSize ? h - kWSize : 0);
                for (auto& p : prev_) p = (u16)(p >= kWSize ? p - kWSize : 0);
                more += kWSize;
            }
            if (!avail_in_) break;
            const size_t n = std::min<size_t>(avail_in_, more);
            memcpy(&window_[strstart_ + lookahead_], next_in_, n);
            next_in_ += n;
            avail_in_ -= n;
            lookahead_ += (unsigned)n;
            if (lookahead_ + insert_ >= kMinMatch) {
                unsigned str = strstart_ - insert_;
                ins_h_ = window_[str];
                ins_h_ = ((ins_h_ << kHashShift) ^ window_[str + 1]) & kHashMask;
                while (insert_) {
                    ins_h_ = ((ins_h_ << kHashShift) ^ window_[str + kMinMatch - 1]) & kHashMask;
                    prev_[str & kWMask] = head_[ins_h_];
                    head_[ins_h_] = (u16)str;
                    str++;
                    insert_--;
                    if (lookahead_ + insert_ < kMinMatch) break;
                }
            }
        } while (lookahead_ < kMinLookahead && avail_in_ != 0);
        // what lies just past the data is zero until real data arrives there
        if (high_water_ < kWindow) {
            const unsigned curr = strstart_ + lookahead_;
            if (high_water_ < curr) {
                const unsigned init = std::min<unsigned>(kWindow - curr, kWinInit);
                memset(&window_[curr], 0, init);
                high_water_ = curr + init;
            } else if (high_water_ < curr + kWinInit) {
                const unsigned init = std::min<unsigned>(curr + kWinInit - high_water_, kWindow - high_water_);
                memset(&window_[high_water_], 0, init);
                high_water_ += init;
            }
        }
    }
    unsigned insert_string(unsigned str) {
        ins_h_ = ((ins_h_ << kHashShift) ^ window_[str + kMinMatch - 1]) & kHashMask;
        const unsigned h = prev_[str & kWMask] = head_[ins_h_];
        head_[ins_h_] = (u16)str;
        return h;
    }

    unsigned longest_match(unsigned cur_match) {
        unsigned chain = kMaxChain;
        const u8* scan = &window_[strstart_];
        int best_len = (int)prev_length_;
        unsigned nice = kNiceLength;
        const unsigned limit = strstart_ > kMaxDist ? strstart_ - kMaxDist : 0;
        const u8* strend = &window_[strstart_ + kMaxMatch];
        u8 scan_end1 = scan[best_len - 1], scan_end = scan[best_len];
        if (prev_length_ >= kGoodLength) chain >>= 2;
        if (nice > lookahead_) nice = lookahead_;
        do {
            const u8* match = &window_[cur_match];
            if (match[best_len] != scan_end || match[best_len - 1] != scan_end1 || match[0] != scan[0] || match[1] != scan[1]) continue;
            // byte 2 is not compared: equal hashes and equal bytes 0 and 1 make it equal
            const u8* s = scan + 3;
            const u8* mm = match + 3;
            while (s < strend && *s == *mm) s++, mm++;  // (the window always holds the bytes up to strend)
            const int len = kMaxMatch - (int)(strend - s);
            if (len > best_len) {
                match_start_ = cur_match;
                best_len = len;
                if (len >= (int)nice) break;
                scan_end1 = scan[best_len - 1];
                scan_end = scan[best_len];
            }
        } while ((cur_match = prev_[cur_match & kWMask]) > limit && --chain != 0);
        return (unsigned)best_len <= lookahead_ ? (unsigned)best_len : lookahead_;
    }

    // ---- the lazy match loop (resumable: it returns when it needs more input) ----
    void deflate(int flush) {
        if (finished_) return;
        if (!(avail_in_ != 0 || lookahead_ != 0 || flush != kNoFlush)) return;
        for (;;) {
            if (lookahead_ < kMinLookahead) {
                fill_window();
                if (lookahead_ < kMinLookahead && flush == kNoFlush) return;
                if (lookahead_ == 0) break;
            }
            unsigned hash_head = 0;
            if (lookahead_ >= kMinMatch) hash_head = insert_string(strstart_);
            prev_length_ = match_length_;
            prev_match_ = match_start_;
            match_length_ = kMinMatch - 1;
            if (hash_head != 0 && prev_length_ < kMaxLazy && strstart_ - hash_head <= kMaxDist) {
                match_length_ = longest_match(hash_head);
                if (match_length_ <= 5 && match_length_ == kMinMatch && strstart_ - match_start_ > kTooFar) match_length_ = kMinMatch - 1;
            }
            if (prev_length_ >= kMinMatch && match_length_ <= prev_length_) {
                const unsigned max_insert = strstart_ + lookahead_ - kMinMatch;
                const bool full = tally(strstart_ - 1 - prev_match_, prev_length_ - kMinMatch);
                lookahead_ -= prev_length_ - 1;
                prev_length_ -= 2;
                do {
                    if (++strstart_ <= max_insert) insert_string(strstart_);
                } while (--prev_length_ != 0);
                match_available_ = false;
                match_length_ = kMinMatch - 1;
                strstart_++;
                if (full) flush_block(false);
            } else if (match_available_) {
                if (tally(0, window_[strstart_ - 1])) flush_block(false);
                strstart_++;
                lookahead_--;
            } else {
                match_available_ = true;
                strstart_++;
                lookahead_--;
            }
        }
        if (match_available_) {
            tally(0, window_[strstart_ - 1]);
            match_available_ = false;
        }
        insert_ = strstart_ < kMinMatch - 1 ? strstart_ : kMinMatch - 1;
        if (flush == kFinish) {
            flush_block(true);
            finished_ = true;
            return;
        }
        if (last_lit_) flush_block(false);
    }

    // ---- symbols and blocks ----
    bool tally(unsigned dist, unsigned lc) {
        const Tables& t = tab();
        sym_d_[last_lit_] = (u16)dist;
        sym_l_[last_lit_++] = (u8)lc;
        if (dist == 0) {
            dyn_ltree_[lc].fc++;
        } else {
            dist--;
            dyn_ltree_[t.length_code[lc] + kLiterals + 1].fc++;
            dyn_dtree_[d_code(dist)].fc++;
        }
        return last_lit_ == kLitBufSize - 1;
    }
    static unsigned d_code(unsigned dist) { return dist < 256 ? tab().dist_code[dist] : tab().dist_code[256 + (dist >> 7)]; }
    void init_block() {
        for (auto& c : dyn_ltree_) c.fc = 0;
        for (auto& c : dyn_dtree_) c.fc = 0;
        for (auto& c : bl_tree_) c.fc = 0;
        dyn_ltree_[kEndBlock].fc = 1;
        opt_len_ = static_len_ = 0;
        last_lit_ = 0;
    }
    void flush_block(bool last) {
        const u8* buf = block_start_ >= 0 ? &window_[(size_t)block_start_] : nullptr;
        const unsigned long stored_len = (unsigned long)((long)strstart_ - block_start_);
        build_tree(l_desc_);
        build_tree(d_desc_);
        const int max_blindex = build_bl_tree();
        unsigned long opt_lenb = (opt_len_ + 3 + 7) >> 3;
        const unsigned long static_lenb = (static_len_ + 3 + 7) >> 3;
        if (static_lenb <= opt_lenb) opt_lenb = static_lenb;
        if (stored_len + 4 <= opt_lenb && buf) {
            send_bits((0 << 1) + last, 3);
            windup();
            put_byte((u8)stored_len);
            put_byte((u8)(stored_len >> 8));
            put_byte((u8)~stored_len);
            put_byte((u8)(~stored_len >> 8));
            out_.insert(out_.end(), buf, buf + stored_len);
        } else if (static_lenb == opt_lenb) {
            send_bits((1 << 1) + last, 3);
            compress_block(tab().ltree, tab().dtree);
        } else {
            send_bits((2 << 1) + last, 3);
            send_all_trees(l_desc_.max_code + 1, d_desc_.max_code + 1, max_blindex + 1);
            compress_block(dyn_ltree_, dyn_dtree_);
        }
        init_block();
        if (last) windup();
        block_start_ = strstart_;
    }

    // ---- Huffman trees ----
    bool smaller(const Ct* tree, int n, int m) const {
        return tree[n].fc < tree[m].fc || (tree[n].fc == tree[m].fc && depth_[n] <= depth_[m]);
    }
    void pqdownheap(const Ct* tree, int k) {
        const int v = heap_[k];
        int j = k << 1;
        while (j <= heap_len_) {
            if (j < heap_len_ && smaller(tree, heap_[j + 1], heap_[j])) j++;
            if (smaller(tree, v, heap_[j])) break;
            heap_[k] = heap_[j];
            k = j;
            j <<= 1;
        }
        heap_[k] = v;
    }
    void build_tree(Desc& desc) {
        Ct* tree = desc.dyn;
        const Ct* stree = desc.stat;
        const int elems = desc.elems;
        int max_code = -1, node;
        heap_len_ = 0;
        heap_max_ = kHeapSize;
        for (int n = 0; n < elems; n++) {
            if (tree[n].fc) heap_[++heap_len_] = max_code = n, depth_[n] = 0;
            else tree[n].dl = 0;
        }
        while (heap_len_ < 2) {  // at least two codes, even when there is no data
            node = heap_[++heap_len_] = max_code < 2 ? ++max_code : 0;
            tree[node].fc = 1;
            depth_[node] = 0;
            opt_len_--;
            if (stree) static_len_ -= stree[node].dl;
        }
        desc.max_code = max_code;
        for (int n = heap_len_ / 2; n >= 1; n--) pqdownheap(tree, n);
        node = elems;
        do {
            const int n = heap_[1];
            heap_[1] = heap_[heap_len_--];
            pqdownheap(tree, 1);
            const int m = heap_[1];
            heap_[--heap_max_] = n;
            heap_[--heap_max_] = m;
            tree[node].fc = (u16)(tree[n].fc + tree[m].fc);
            depth_[node] = (u8)((depth_[n] >= depth_[m] ? depth_[n] : depth_[m]) + 1);
            tree[n].dl = tree[m].dl = (u16)node;
            heap_[1] = node++;
            pqdownheap(tree, 1);
        } while (heap_len_ >= 2);
        heap_[--heap_max_] = heap_[1];
        gen_bitlen(desc);
        gen_codes(tree, max_code, bl_count_);
    }
    void gen_bitlen(const Desc& desc) {
        Ct* tree = desc.dyn;
        const int max_code = desc.max_code;
        const Ct* stree = desc.stat;
        const int* extra = desc.extra;
        const int base = desc.extra_base, max_length = desc.max_length;
        int h, overflow = 0;
        for (int bits = 0; bits <= kMaxBits; bits++) bl_count_[bits] = 0;
        tree[heap_[heap_max_]].dl = 0;
        for (h = heap_max_ + 1; h < kHeapSize; h++) {
            const int n = heap_[h];
            int bits = tree[tree[n].dl].dl + 1;
            if (bits > max_length) bits = max_length, overflow++;
            tree[n].dl = (u16)bits;
            if (n > max_code) continue;
            bl_count_[bits]++;
            const int xbits = n >= base ? extra[n - base] : 0;
            const unsigned long f = tree[n].fc;
            opt_len_ += f * (unsigned long)(bits + xbits);
            if (stree) static_len_ += f * (unsigned long)(stree[n].dl + xbits);
        }
        if (overflow == 0) return;
        do {
            int bits = max_length - 1;
            while (bl_count_[bits] == 0) bits--;
            bl_count_[bits]--;
            bl_count_[bits + 1] += 2;
            bl_count_[max_length]--;
            overflow -= 2;
        } while (overflow > 0);
        for (int bits = max_length; bits != 0; bits--) {
            int n = bl_count_[bits];
            while (n != 0) {
                const int m = heap_[--h];
                if (m > max_code) continue;
                if (tree[m].dl != (unsigned)bits) {
                    opt_len_ += ((unsigned long)bits - tree[m].dl) * tree[m].fc;
                    tree[m].dl = (u16)bits;
                }
                n--;
            }
        }
    }
    void scan_tree(Ct* tree, int max_code) {
        int prevlen = -1, curlen, nextlen = tree[0].dl, count = 0, max_count = 7, min_count = 4;
        if (nextlen == 0) max_count = 138, min_count = 3;
        tree[max_code + 1].dl = 0xffff;  // guard
        for (int n = 0; n <= max_code; n++) {
            curlen = nextlen;
            nextlen = tree[n + 1].dl;
            if (++count < max_count && curlen == nextlen) continue;
            else if (count < min_count) bl_tree_[curlen].fc = (u16)(bl_tree_[curlen].fc + count);
            else if (curlen != 0) {
                if (curlen != prevlen) bl_tree_[curlen].fc++;
                bl_tree_[kRep3_6].fc++;
            } else if (count <= 10) bl_tree_[kRepz3_10].fc++;
            else bl_tree_[kRepz11_138].fc++;
            count = 0;
            prevlen = curlen;
            if (nextlen == 0) max_count = 138, min_count = 3;
            else if (curlen == nextlen) max_count = 6, min_count = 3;
            else max_count = 7, min_count = 4;
        }
    }
    void send_tree(const Ct* tree, int max_code) {
        int prevlen = -1, curlen, nextlen = tree[0].dl, count = 0, max_count = 7, min_count = 4;
        if (nextlen == 0) max_count = 138, min_count = 3;
        for (int n = 0; n <= max_code; n++) {
            curlen = nextlen;
            nextlen = tree[n + 1].dl;
            if (++count < max_count && curlen == nextlen) continue;
            else if (count < min_count) {
                do send_code(curlen, bl_tree_);
                while (--count != 0);
            } else if (curlen != 0) {
                if (curlen != prevlen) send_code(curlen, bl_tree_), count--;
                send_code(kRep3_6, bl_tree_);
                send_bits(count - 3, 2);
            } else if (count <= 10) {
                send_code(kRepz3_10, bl_tree_);
                send_bits(count - 3, 3);
            } else {
                send_code(kRepz11_138, bl_tree_);
                send_bits(count - 11, 7);
            }
            count = 0;
            prevlen = curlen;
            if (nextlen == 0) max_count = 138, min_count = 3;
            else if (curlen == nextlen) max_count = 6, min_count = 3;
            else max_count = 7, min_count = 4;
        }
    }
    int build_bl_tree() {
        scan_tree(dyn_ltree_, l_desc_.max_code);
        scan_tree(dyn_dtree_, d_desc_.max_code);
        build_tree(bl_desc_);
        int max_blindex;
        for (max_blindex = kBLCodes - 1; max_blindex >= 3; max_blindex--)
            if (bl_tree_[kBLOrder[max_blindex]].dl != 0) break;
        opt_len_ += 3 * ((unsigned long)max_blindex + 1) + 5 + 5 + 4;
        return max_blindex;
    }
    void send_all_trees(int lcodes, int dcodes, int blcodes) {
        send_bits(lcodes - 257, 5);
        send_bits(dcodes - 1, 5);
        send_bits(blcodes - 4, 4);
        for (int rank = 0; rank < blcodes; rank++) send_bits(bl_tree_[kBLOrder[rank]].dl, 3);
        send_tree(dyn_ltree_, lcodes - 1);
        send_tree(dyn_dtree_, dcodes - 1);
    }
    void compress_block(const Ct* ltree, const Ct* dtree) {
        const Tables& t = tab();
        for (unsigned i = 0; i < last_lit_; i++) {
            unsigned dist = sym_d_[i];
            int lc = sym_l_[i];
            if (dist == 0) {
                send_code(lc, ltree);
            } else {
                int code = t.length_code[lc];
                send_code(code + kLiterals + 1, ltree);
                int extra = kExtraL[code];
                if (extra) send_bits(lc - t.base_length[code], extra);
                dist--;
                code = (int)d_code(dist);
                send_code(code, dtree);
                extra = kExtraD[code];
                if (extra) send_bits((int)dist - t.base_dist[code], extra);
            }
        }
        send_code(kEndBlock, ltree);
    }

    // ---- bits out (least significant bit first) ----
    void send_code(int c, const Ct* tree) { send_bits(tree[c].fc, tree[c].dl); }
    void send_bits(int value, int length) {
        bit_buf_ |= (unsigned long long)(unsigned)value << bit_count_;
        bit_count_ += length;
        while (bit_count_ >= 8) put_byte((u8)bit_buf_), bit_buf_ >>= 8, bit_count_ -= 8;
    }
    void windup() {
        if (bit_count_ > 0) put_byte((u8)bit_buf_);
        bit_buf_ = 0;
        bit_count_ = 0;
    }
    void put_byte(u8 b) { out_.push_back(b); }

    std::vector<u8>& out_;
    const u8* next_in_ = nullptr;
    size_t avail_in_ = 0;
    std::vector<u8> window_;
    std::vector<u16> prev_, head_;
    unsigned ins_h_ = 0, strstart_ = 0, lookahead_ = 0, insert_ = 0, match_start_ = 0, prev_match_ = 0;
    unsigned match_length_ = kMinMatch - 1, prev_length_ = kMinMatch - 1, high_water_ = 0;
    long block_start_ = 0;
    bool match_available_ = false, finished_ = false;
    std::vector<u16> sym_d_;
    std::vector<u8> sym_l_;
    unsigned last_lit_ = 0;
    Ct dyn_ltree_[kHeapSize], dyn_dtree_[2 * kDCodes + 1], bl_tree_[2 * kBLCodes + 1];
    Desc l_desc_, d_desc_, bl_desc_;
    u16 bl_count_[kMaxBits + 1] = {};
    int heap_[kHeapSize] = {};
    int heap_len_ = 0, heap_max_ = 0;
    u8 depth_[kHeapSize] = {};
    unsigned long opt_len_ = 0, static_len_ = 0;
    unsigned long long bit_buf_ = 0;
    int bit_count_ = 0;
};

}  // namespace gtz
