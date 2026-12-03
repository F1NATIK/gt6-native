// A bzip2 decompressor, enough for the bsdiff patches in GT6's update folders, and bspatch (BSDIFF40) on top of it.
// Written from the bzip2 format: "BZh<level>", then blocks (48-bit magic 314159265359, CRC, BWT origin, the symbols
// in use, Huffman tables chosen per 50 symbols, move-to-front with RUNA/RUNB zero runs), the inverse BWT, then the
// 4-equal-bytes-and-a-count run decoding; ends with magic 177245385090 and the stream CRC. Each block's CRC is checked.
// Needs <vector>, <cstring>, <cstdint>.

namespace bz {

typedef unsigned char u8;
typedef unsigned u32;
typedef unsigned long long u64;

class Bits {
public:
    Bits(const u8* p, size_t n) : p_(p), end_(p + n) {}
    // up to 24 bits; reading past the end gives zeros and marks the stream bad
    u32 get(int k) {
        while (cnt_ < k) {
            buf_ = buf_ << 8 | (p_ < end_ ? *p_++ : (over_ = true, 0));
            cnt_ += 8;
        }
        cnt_ -= k;
        return (u32)(buf_ >> cnt_) & ((1u << k) - 1);
    }
    u32 bit() { return get(1); }
    bool over() const { return over_; }
private:
    const u8* p_;
    const u8* end_;
    u64 buf_ = 0;
    int cnt_ = 0;
    bool over_ = false;
};

inline const u32* crc_table() {  // MSB first, polynomial 04C11DB7
    static u32 t[256];
    static bool made = [] {
        for (u32 i = 0; i < 256; i++) {
            u32 c = i << 24;
            for (int j = 0; j < 8; j++) c = c & 0x80000000u ? (c << 1) ^ 0x04c11db7u : c << 1;
            t[i] = c;
        }
        return true;
    }();
    (void)made;
    return t;
}

// Huffman table for one group: codes are given in order of length, then symbol (as bzip2 makes them)
struct Huff {
    int minlen = 0, maxlen = 0;
    int first_code[22] = {}, first_index[22] = {}, count[22] = {};
    unsigned short perm[258] = {};
    bool build(const u8* len, int n) {
        minlen = 32, maxlen = 0;
        for (int i = 0; i < n; i++) minlen = std::min<int>(minlen, len[i]), maxlen = std::max<int>(maxlen, len[i]);
        if (minlen < 1 || maxlen > 20) return false;
        memset(count, 0, sizeof count);
        int k = 0;
        for (int l = minlen; l <= maxlen; l++)
            for (int s = 0; s < n; s++)
                if (len[s] == l) perm[k++] = (unsigned short)s, count[l]++;
        int code = 0, idx = 0;
        for (int l = minlen; l <= maxlen; l++) {
            first_code[l] = code, first_index[l] = idx;
            code = (code + count[l]) << 1;
            idx += count[l];
        }
        return true;
    }
    int decode(Bits& b) const {
        int l = minlen, c = (int)b.get(minlen);
        for (;;) {
            if (c >= first_code[l] && c - first_code[l] < count[l]) return perm[first_index[l] + c - first_code[l]];
            if (++l > maxlen) return -1;
            c = c << 1 | (int)b.bit();
        }
    }
};

// Decompresses one bzip2 stream. `limit` caps the output (the caller knows the size it expects). False if damaged.
inline bool decompress(const u8* in, size_t n, std::vector<u8>& out, size_t limit) {
    out.clear();
    if (n < 4 || in[0] != 'B' || in[1] != 'Z' || in[2] != 'h' || in[3] < '1' || in[3] > '9') return false;
    const u32 block_max = (in[3] - '0') * 100000u;
    Bits b(in + 4, n - 4);
    std::vector<u32> tt(block_max);
    const u32* crct = crc_table();
    u32 stream_crc = 0;
    for (;;) {
        const u64 magic = (u64)b.get(24) << 24 | b.get(24);
        if (magic == 0x177245385090ull) return b.get(32) == stream_crc && !b.over();
        if (magic != 0x314159265359ull) return false;
        const u32 want_crc = b.get(16) << 16 | b.get(16);
        if (b.bit()) return false;  // "randomised" blocks: only very old bzip2 made them
        const u32 orig = b.get(24);
        // the bytes in use
        u8 seq[256];
        int in_use = 0;
        const u32 used16 = b.get(16);
        for (int i = 0; i < 16; i++)
            if (used16 & (0x8000u >> i)) {
                const u32 u = b.get(16);
                for (int j = 0; j < 16; j++)
                    if (u & (0x8000u >> j)) seq[in_use++] = (u8)(i * 16 + j);
            }
        if (!in_use) return false;
        const int alpha = in_use + 2;
        const int groups = (int)b.get(3);
        const int nsel = (int)b.get(15);
        if (groups < 2 || groups > 6 || nsel < 1) return false;
        std::vector<u8> sel(nsel);
        {
            u8 mtf[6] = {0, 1, 2, 3, 4, 5};
            for (int i = 0; i < nsel; i++) {
                int j = 0;
                while (b.bit())
                    if (++j >= groups) return false;
                const u8 v = mtf[j];
                for (; j > 0; j--) mtf[j] = mtf[j - 1];
                mtf[0] = v;
                sel[i] = v;
            }
        }
        Huff huff[6];
        for (int t = 0; t < groups; t++) {
            u8 len[258];
            int cur = (int)b.get(5);
            for (int i = 0; i < alpha; i++) {
                for (;;) {
                    if (cur < 1 || cur > 20) return false;
                    if (!b.bit()) break;
                    cur += b.bit() ? -1 : 1;
                }
                len[i] = (u8)cur;
            }
            if (!huff[t].build(len, alpha)) return false;
        }
        // symbols -> move-to-front -> bytes, counted for the inverse BWT
        u8 mtf[256];
        for (int i = 0; i < 256; i++) mtf[i] = (u8)i;
        u32 counts[256] = {};
        u32 nblock = 0;
        const int eob = in_use + 1;
        int group_left = 0, gsel = -1;
        const Huff* h = nullptr;
        u32 run = 0, run_weight = 1;
        auto flush_run = [&]() -> bool {
            if (!run) return true;
            const u8 c = seq[mtf[0]];
            if (run > block_max - nblock) return false;
            counts[c] += run;
            for (u32 i = 0; i < run; i++) tt[nblock++] = c;
            run = 0, run_weight = 1;
            return true;
        };
        for (;;) {
            if (!group_left) {
                if (++gsel >= nsel) return false;
                h = &huff[sel[gsel]];
                group_left = 50;
            }
            group_left--;
            const int sym = h->decode(b);
            if (sym < 0 || b.over()) return false;
            if (sym <= 1) {  // RUNA / RUNB: a run of the front byte, its length in bijective base 2
                if (run_weight > block_max) return false;
                run += run_weight << sym;
                run_weight <<= 1;
                continue;
            }
            if (!flush_run()) return false;
            if (sym == eob) break;
            const int k = sym - 1;
            const u8 v = mtf[k];
            memmove(mtf + 1, mtf, k);
            mtf[0] = v;
            if (nblock >= block_max) return false;
            const u8 c = seq[v];
            counts[c]++;
            tt[nblock++] = c;
        }
        if (orig >= nblock) return false;
        // inverse BWT
        u32 start[256], sum = 0;
        for (int i = 0; i < 256; i++) start[i] = sum, sum += counts[i];
        for (u32 i = 0; i < nblock; i++) {
            const u8 c = (u8)(tt[i] & 0xff);
            tt[start[c]++] |= i << 8;
        }
        u32 pos = tt[orig] >> 8;
        // undo the first run-length step while checking the CRC
        u32 crc = 0xffffffffu;
        int last = -1, same = 0;
        for (u32 i = 0; i < nblock; i++) {
            const u32 e = tt[pos];
            const u8 c = (u8)(e & 0xff);
            pos = e >> 8;
            if (same == 4) {
                if (out.size() + c > limit) return false;
                for (u32 r = 0; r < c; r++) crc = (crc << 8) ^ crct[((crc >> 24) ^ last) & 0xff];
                out.insert(out.end(), c, (u8)last);
                same = 0;
                continue;
            }
            if (c == last) same++;
            else same = 1, last = c;
            if (out.size() >= limit) return false;
            out.push_back(c);
            crc = (crc << 8) ^ crct[((crc >> 24) ^ c) & 0xff];
        }
        crc = ~crc;
        if (crc != want_crc) return false;
        stream_crc = (stream_crc << 1 | stream_crc >> 31) ^ crc;
    }
}

// bsdiff 4 patch: "BSDIFF40", control/diff lengths, new size (sign-magnitude little-endian 64-bit), then three bzip2
// streams: control triples (add x, copy y, seek z), the bytes added to the old file, and the new bytes.
inline long long offtin(const u8* b) {
    long long y = b[7] & 0x7f;
    for (int i = 6; i >= 0; i--) y = y * 256 + b[i];
    return (b[7] & 0x80) ? -y : y;
}
inline bool bspatch(const u8* old, size_t oldsize, const u8* patch, size_t plen, std::vector<u8>* out, const char** why) {
    *why = "not a BSDIFF40 patch";
    if (plen < 32 || memcmp(patch, "BSDIFF40", 8)) return false;
    const long long clen = offtin(patch + 8), dlen = offtin(patch + 16), nsize = offtin(patch + 24);
    if (clen < 0 || dlen < 0 || nsize < 0 || (unsigned long long)clen > plen - 32 || (unsigned long long)dlen > plen - 32 - clen ||
        nsize > (1ll << 31))
        return false;
    std::vector<u8> ctrl, diff, extra;
    *why = "damaged bzip2 data in the patch";
    if (!decompress(patch + 32, (size_t)clen, ctrl, (size_t)nsize * 3 + 1024) ||
        !decompress(patch + 32 + clen, (size_t)dlen, diff, (size_t)nsize) ||
        !decompress(patch + 32 + clen + dlen, plen - 32 - (size_t)clen - (size_t)dlen, extra, (size_t)nsize))
        return false;
    *why = "the patch does not fit the file it patches";
    out->assign((size_t)nsize, 0);
    u8* nw = out->data();
    long long newpos = 0, oldpos = 0;
    size_t cp = 0, dp = 0, ep = 0;
    while (newpos < nsize) {
        if (cp + 24 > ctrl.size()) return false;
        const long long x = offtin(&ctrl[cp]), y = offtin(&ctrl[cp + 8]), z = offtin(&ctrl[cp + 16]);
        cp += 24;
        if (x < 0 || y < 0 || newpos + x > nsize || (size_t)x > diff.size() - dp) return false;
        for (long long i = 0; i < x; i++) {
            const long long o = oldpos + i;
            nw[newpos + i] = diff[dp + i] + ((o >= 0 && (unsigned long long)o < oldsize) ? old[o] : 0);
        }
        dp += (size_t)x, newpos += x, oldpos += x;
        if (newpos + y > nsize || (size_t)y > extra.size() - ep) return false;
        memcpy(nw + newpos, &extra[ep], (size_t)y);
        ep += (size_t)y, newpos += y, oldpos += z;
    }
    *why = "";
    return true;
}

}  // namespace bz
