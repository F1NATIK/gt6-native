// Reads and writes GT6's real save files, for the Garage page. No UI here, so tools\garagetool.cpp can test it alone.
// How the files work is written up in SAVE-FORMAT.md. Needs self_decrypt.inc (for its inflate).
//
// GT6_1.x are the game's own "DeflateEncrypt" output: raw deflate with an 8 byte header, then the cipher below.
// Written from the game's code: f_00ae5e60 / f_00ae60e0 (cipher), f_00a004f4 / f_00a007fc (the worker that wraps it).

namespace garage {

typedef unsigned char u8;
typedef std::vector<u8> Bytes;

inline unsigned be32(const u8* p) { return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
inline void put_be32(u8* p, unsigned v) {
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)v;
}
inline unsigned le32(const u8* p) { return (unsigned)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0]; }

// ---- the save cipher ------------------------------------------------------------------------------
const unsigned kKey1 = 0x4339334b, kKey2 = 0xc0e2be6e, kSeed = 0x3039;
const unsigned kPackMagic = 0xfff7eec5;  // little endian, then the negated unpacked size

unsigned crc32(const u8* d, size_t n) {
    static unsigned table[256];
    if (!table[1])
        for (unsigned i = 0; i < 256; i++) {
            unsigned c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    unsigned c = ~0u;
    for (size_t i = 0; i < n; i++) c = table[(c ^ d[i]) & 255] ^ (c >> 8);
    return ~c;
}
// Mersenne Twister, as f_00ad82a8 / f_00ad8428 have it
class Twister {
public:
    explicit Twister(unsigned seed) {
        x_[0] = seed;
        for (unsigned i = 1; i < 624; i++) x_[i] = 0x6c078965 * (x_[i - 1] ^ (x_[i - 1] >> 30)) + i;
    }
    unsigned next() {
        if (i_ >= 624) {
            for (int k = 0; k < 624; k++) {
                unsigned y = (x_[k] & 0x80000000) | (x_[(k + 1) % 624] & 0x7fffffff);
                x_[k] = x_[(k + 397) % 624] ^ (y >> 1) ^ (y & 1 ? 0x9908b0df : 0);
            }
            i_ = 0;
        }
        unsigned y = x_[i_++];
        y ^= y >> 11;
        y ^= (y << 7) & 0x9d2c5680;
        y ^= (y << 15) & 0xefc60000;
        return y ^ (y >> 18);
    }

private:
    unsigned x_[624];
    int i_ = 624;
};
// The second generator (f_00b16668). Its table at 0x011cb7b0 is each byte with its bits reversed.
class Mixer {
public:
    explicit Mixer(unsigned v) : v_(v) {}
    unsigned next() {
        v_ = v_ * 17 + 0x11;
        unsigned o = v_;
        o = (o & 0x0f0f0f0f) << 4 | (o >> 4 & 0x0f0f0f0f);
        o = (o & 0x33333333) << 2 | (o >> 2 & 0x33333333);
        o = (o & 0x55555555) << 1 | (o >> 1 & 0x55555555);
        unsigned r = (o << 8) + o + 0x101;
        return o ^ (r << 16 | r >> 16);
    }

private:
    unsigned v_;
};
// Swaps 4 bytes at `p` with 4 bytes chosen by the key (f_00ae5d5c)
void shuffle(u8* p, size_t n, unsigned key) {
    size_t at = (size_t)(((unsigned long long)(n - 4) * key) >> 32);
    for (int i = 0; i < 4; i++) std::swap(p[i], p[at + i]);
}
// `b` is a whole GT6_1.x file. On success it's left as just the payload.
bool decrypt(Bytes* b) {
    if (b->size() < 12) return false;
    u8* d = b->data();
    const size_t n = b->size();
    shuffle(d, n, kKey2);
    shuffle(d + 4, n - 4, kKey1);
    const unsigned a = be32(d), c = be32(d + 4);
    Twister tw(a + c);
    Mixer mx(a ^ c);
    size_t p = 8;
    for (; n - p >= 4; p += 4) put_be32(d + p, tw.next() ^ (mx.next() + be32(d + p)));
    for (; p < n; p++) {
        const unsigned t = tw.next(), m = mx.next();
        d[p] = (u8)((m + d[p]) ^ t);
    }
    if (crc32(d + 8, n - 8) != (c ^ kSeed)) return false;
    b->erase(b->begin(), b->begin() + 8);
    return true;
}
// `salt` is the random word the game takes from its clock: anything will do.
Bytes encrypt(const Bytes& payload, unsigned salt) {
    Bytes out(payload.size() + 8);
    u8* d = out.data();
    const size_t n = out.size();
    memcpy(d + 8, payload.data(), payload.size());
    const unsigned c = crc32(d + 8, n - 8) ^ kSeed;
    put_be32(d, salt);
    put_be32(d + 4, c);
    Twister tw(salt + c);
    Mixer mx(salt ^ c);
    size_t p = 8;
    for (; n - p >= 4; p += 4) put_be32(d + p, (be32(d + p) ^ tw.next()) - mx.next());
    for (; p < n; p++) {
        const unsigned t = tw.next(), m = mx.next();
        d[p] = (u8)((d[p] ^ t) - m);
    }
    shuffle(d + 4, n - 4, kKey1);
    shuffle(d, n, kKey2);
    return out;
}

// ---- the digests in GT6_1.0 -------------------------------------------------------------------------
// Tiger as the game does it on a big endian machine (f_00ae2aa4, f_00ae44f8): its table is built from a private key
// (f_008b82c0, the 16 bytes at 0x010c99e8), and each block's words go in last first.
class Tiger {
public:
    Tiger() {
        static const u8 key[16] = {0xdc, 0x05, 0x28, 0x5c, 0x0c, 0x1d, 0x49, 0xcc, 0x98, 0x42, 0xfc, 0x85, 0xa0, 0xc3, 0xd9, 0xab};
        u8 block[64] = {};
        memcpy(block, key, 16);
        U x[8];
        for (int i = 0; i < 8; i++) x[i] = le64(block + i * 8);
        for (int j = 0; j < 4; j++)
            for (int i = 0; i < 256; i++) t_[j][i] = 0x0101010101010101ULL * (U)i;
        U st[3] = {0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL, 0xF096A5B4C3B2E187ULL};
        int abc = 2;
        for (int pass = 0; pass < 5; pass++)
            for (int i = 0; i < 256; i++)
                for (int j = 0; j < 4; j++) {
                    if (++abc == 3) {
                        abc = 0;
                        compress(x, st);
                    }
                    for (int col = 0; col < 8; col++) {  // column 0 is the top byte
                        const int sh = 56 - col * 8, o = (int)(st[abc] >> sh) & 255;
                        const U m = (U)255 << sh, a = t_[j][i] & m, b = t_[j][o] & m;
                        t_[j][i] = (t_[j][i] & ~m) | b;
                        t_[j][o] = (t_[j][o] & ~m) | a;
                    }
                }
    }
    void hash(const u8* d, size_t n, u8 out[24]) const {
        U st[3] = {0x0123456789ABCDEFULL, 0xFEDCBA9876543210ULL, 0xF096A5B4C3B2E187ULL};
        auto block = [&](const u8* b) {
            U x[8];
            for (int i = 0; i < 8; i++) x[i] = le64(b + (7 - i) * 8);
            compress(x, st);
        };
        size_t p = 0;
        for (; n - p >= 64; p += 64) block(d + p);
        u8 tail[128] = {};
        size_t left = n - p;
        memcpy(tail, d + p, left);
        tail[left] = 1;
        size_t end = left < 56 ? 64 : 128;
        const U bits = (U)n * 8;
        for (int i = 0; i < 8; i++) tail[end - 8 + i] = (u8)(bits >> (i * 8));
        block(tail);
        if (end == 128) block(tail + 64);
        for (int i = 0; i < 3; i++)
            for (int k = 0; k < 8; k++) out[i * 8 + k] = (u8)(st[i] >> (k * 8));
    }

private:
    typedef unsigned long long U;
    static U le64(const u8* p) {
        U v = 0;
        for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
        return v;
    }
    void compress(const U* in, U* st) const {
        U x[8];
        memcpy(x, in, sizeof(x));
        U a = st[0], b = st[1], c = st[2];
        const U aa = a, bb = b, cc = c;
        auto pass = [&](U mul) {
            for (int i = 0; i < 8; i++) {
                c ^= x[i];
                a -= t_[0][c & 255] ^ t_[1][(c >> 16) & 255] ^ t_[2][(c >> 32) & 255] ^ t_[3][(c >> 48) & 255];
                b += t_[3][(c >> 8) & 255] ^ t_[2][(c >> 24) & 255] ^ t_[1][(c >> 40) & 255] ^ t_[0][c >> 56];
                b *= mul;
                const U k = a;
                a = b;
                b = c;
                c = k;
            }
        };
        auto schedule = [&] {
            x[0] -= x[7] ^ 0xA5A5A5A5A5A5A5A5ULL;
            x[1] ^= x[0];
            x[2] += x[1];
            x[3] -= x[2] ^ (~x[1] << 19);
            x[4] ^= x[3];
            x[5] += x[4];
            x[6] -= x[5] ^ (~x[4] >> 23);
            x[7] ^= x[6];
            x[0] += x[7];
            x[1] -= x[0] ^ (~x[7] << 19);
            x[2] ^= x[1];
            x[3] += x[2];
            x[4] -= x[3] ^ (~x[2] >> 23);
            x[5] ^= x[4];
            x[6] += x[5];
            x[7] -= x[6] ^ 0x0123456789ABCDEFULL;
        };
        pass(5);
        schedule();
        pass(7);
        schedule();
        pass(9);
        st[0] = a ^ aa;
        st[1] = b - bb;
        st[2] = c + cc;
    }
    U t_[4][256];
};

// ---- deflate --------------------------------------------------------------------------------------
class BitOut {
public:
    explicit BitOut(Bytes* o) : o_(o) {}
    void put(unsigned v, int n) {
        hold_ |= (unsigned long long)v << have_;
        have_ += n;
        while (have_ >= 8) {
            o_->push_back((u8)hold_);
            hold_ >>= 8;
            have_ -= 8;
        }
    }
    // Huffman codes go in from the top bit down
    void code(unsigned v, int n) {
        unsigned r = 0;
        for (int i = 0; i < n; i++) r |= ((v >> i) & 1) << (n - 1 - i);
        put(r, n);
    }
    void flush() {
        if (have_) put(0, 8 - have_);
    }

private:
    Bytes* o_;
    unsigned long long hold_ = 0;
    int have_ = 0;
};
// One block with the fixed Huffman table. The result only has to inflate; the game's own save is about 10% smaller.
void deflate_raw(const Bytes& in, Bytes* out) {
    static const unsigned short lbase[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const u8 lext[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const unsigned short dbase[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const u8 dext[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    BitOut bo(out);
    bo.put(1, 1);
    bo.put(1, 2);
    auto lit = [&](unsigned s) {
        if (s < 144) bo.code(0x30 + s, 8);
        else if (s < 256) bo.code(0x190 + s - 144, 9);
        else if (s < 280) bo.code(s - 256, 7);
        else bo.code(0xc0 + s - 280, 8);
    };
    const size_t n = in.size();
    const u8* d = in.data();
    const int kHash = 1 << 16, kChain = 32;
    std::vector<int> head(kHash, -1), prev(n ? n : 1, -1);
    auto hash = [&](size_t i) { return ((d[i] << 8) ^ (d[i + 1] << 4) ^ d[i + 2] ^ (d[i] >> 3) << 12) & (kHash - 1); };
    auto add = [&](size_t i) {
        if (i + 2 < n) {
            int h = hash(i);
            prev[i] = head[h];
            head[h] = (int)i;
        }
    };
    size_t i = 0;
    while (i < n) {
        size_t best = 0, dist = 0;
        if (i + 2 < n) {
            int c = head[hash(i)];
            for (int k = 0; k < kChain && c >= 0 && i - (size_t)c <= 32768; k++, c = prev[c]) {
                size_t l = 0, lim = std::min<size_t>(258, n - i);
                while (l < lim && d[c + l] == d[i + l]) l++;
                if (l > best) {
                    best = l;
                    dist = i - (size_t)c;
                    if (l == lim) break;
                }
            }
        }
        if (best >= 3) {
            int ls = 28;
            while (lbase[ls] > best) ls--;
            lit(257 + ls);
            if (lext[ls]) bo.put((unsigned)(best - lbase[ls]), lext[ls]);
            int ds = 29;
            while (dbase[ds] > dist) ds--;
            bo.code(ds, 5);
            if (dext[ds]) bo.put((unsigned)(dist - dbase[ds]), dext[ds]);
            for (size_t k = 0; k < best; k++) add(i + k);
            i += best;
        } else {
            lit(d[i]);
            add(i);
            i++;
        }
    }
    lit(256);
    bo.flush();
}

// ---- whole files ----------------------------------------------------------------------------------
const size_t kMaxPlain = 64u << 20;

// A GT6_1.x file to its plain bytes. `packed` says if it was deflated (GT6_1.0 and .4/.5 aren't all).
bool open_file(Bytes raw, Bytes* out, bool* packed) {
    if (!decrypt(&raw)) return false;
    *packed = raw.size() >= 8 && le32(raw.data()) == kPackMagic;
    if (!*packed) {
        *out = std::move(raw);
        return true;
    }
    const size_t size = (size_t)(0u - le32(raw.data() + 4));
    if (size > kMaxPlain) return false;
    out->clear();
    out->reserve(size);
    return self::Inflater::raw(raw.data() + 8, raw.size() - 8, out, size) && out->size() == size;
}
Bytes seal_file(const Bytes& plain, bool packed, unsigned salt) {
    if (!packed) return encrypt(plain, salt);
    Bytes p(8);
    const unsigned neg = 0u - (unsigned)plain.size();
    for (int i = 0; i < 4; i++) {
        p[i] = (u8)(kPackMagic >> (i * 8));
        p[4 + i] = (u8)(neg >> (i * 8));
    }
    deflate_raw(plain, &p);
    return encrypt(p, salt);
}

// ---- the tagged tree in the profile (and in bank_book_blob) -----------------------------------------
// [u32 tag 0x0e: where the name table starts] [value] [name table]. Keys and strings are ids into the table.
struct Node {
    u8 tag = 0;
    size_t pos = 0, data = 0, size = 0;  // the tag byte, its payload, the payload's length
    long long num = 0;
    double real = 0;
    std::string text;                                 // tag 7
    std::vector<std::pair<std::string, int>> fields;  // tag 9
    std::vector<int> items;                           // tag 8
    int inner = -1;                                   // tag 0xa: wraps the next value
};
class Tree {
public:
    // `at`: where the 0x0e tag is. False if anything isn't as expected, so nothing gets edited on a guess.
    bool parse(const Bytes& b, size_t at) {
        b_ = &b;
        nodes_.clear();
        names_.clear();
        if (at + 5 > b.size() || b[at] != 0x0e) return false;
        table_ = (size_t)be32(&b[at + 1]) + at;
        base_ = at;
        if (table_ + 2 > b.size()) return false;
        if (!read_table()) return false;
        size_t p = at + 5;
        root_ = value(&p, 0);
        return root_ >= 0 && p == table_;
    }
    const Node& at(int i) const { return nodes_[i]; }
    int root() const { return root_; }
    size_t last_pos() const { return nodes_.empty() ? 0 : nodes_.back().pos; }
    size_t table() const { return table_; }
    size_t table_end() const { return table_end_; }
    const std::vector<std::string>& names() const { return names_; }
    // a.b.c through dicts, looking through wrappers. -1 if not there.
    int find(std::initializer_list<const char*> path, int from = -1) const {
        int n = from < 0 ? root_ : from;
        for (const char* key : path) {
            n = strip(n);
            if (n < 0 || nodes_[n].tag != 9) return -1;
            int next = -1;
            for (auto& f : nodes_[n].fields)
                if (f.first == key) {
                    next = f.second;
                    break;
                }
            n = next;
        }
        return strip(n);
    }
    int strip(int n) const {
        while (n >= 0 && nodes_[n].tag == 0xa) n = nodes_[n].inner;
        return n;
    }

private:
    bool read_id(size_t* p, size_t end, int* id) const {
        const Bytes& s = *b_;
        if (*p >= end) return false;
        int v = s[*p];
        if (v < 0x80) {
            (*p)++;
            *id = v;
            return true;
        }
        if (*p + 1 >= end) return false;
        *id = (v << 8 | s[*p + 1]) & 0x7fff;
        *p += 2;
        return true;
    }
    bool read_table() {
        const Bytes& s = *b_;
        size_t p = table_;
        int count;
        if (!read_id(&p, s.size(), &count)) return false;
        for (int i = 0; i < count; i++) {
            if (p >= s.size()) return false;
            size_t n = s[p++];
            if (p + n > s.size()) return false;
            names_.emplace_back((const char*)&s[p], n);
            p += n;
        }
        table_end_ = p;
        return true;
    }
    int value(size_t* pp, int depth) {
        const Bytes& s = *b_;
        size_t p = *pp;
        if (p >= table_ || depth > 64) return -1;
        Node n;
        n.pos = p;
        n.tag = s[p++];
        n.data = p;
        int self = (int)nodes_.size();
        auto need = [&](size_t c) { return p + c <= table_; };
        switch (n.tag) {
        case 0: case 0xb: break;
        case 1: case 0x10:
            if (!need(1)) return -1;
            n.num = n.tag == 1 ? (signed char)s[p] : s[p];
            n.size = 1;
            break;
        case 2: case 0x11:
            if (!need(2)) return -1;
            n.num = (s[p] << 8 | s[p + 1]);
            if (n.tag == 2) n.num = (short)n.num;
            n.size = 2;
            break;
        case 3: case 0xc: case 0xe:
            if (!need(4)) return -1;
            n.num = n.tag == 3 ? (long long)(int)be32(&s[p]) : (long long)be32(&s[p]);
            n.size = 4;
            break;
        case 5: {
            if (!need(4)) return -1;
            unsigned u = be32(&s[p]);
            float f;
            memcpy(&f, &u, 4);
            n.real = f;
            n.size = 4;
            break;
        }
        case 4: case 0xd: case 0xf:
            if (!need(8)) return -1;
            n.num = (long long)((unsigned long long)be32(&s[p]) << 32 | be32(&s[p + 4]));
            n.size = 8;
            break;
        case 6:
            if (!need(4)) return -1;
            n.size = be32(&s[p]);
            p += 4;
            if (n.size > table_ - p) return -1;
            n.data = p;
            break;
        case 7: {
            int id;
            if (!read_id(&p, table_, &id) || id >= (int)names_.size()) return -1;
            n.text = names_[id];
            n.num = id;
            n.size = p - n.data;
            p = n.data;
            break;
        }
        case 8: case 9: {
            if (!need(4)) return -1;
            n.num = be32(&s[p]);
            p += 4;
            nodes_.push_back(n);
            for (long long i = 0; i < nodes_[self].num; i++) {
                if (nodes_[self].tag == 9) {
                    // keys are usually names; a few maps use numbers
                    int k = value(&p, depth + 1);
                    if (k < 0) return -1;
                    std::string key = nodes_[k].tag == 7 ? nodes_[k].text : std::to_string(nodes_[k].num);
                    int v = value(&p, depth + 1);
                    if (v < 0) return -1;
                    nodes_[self].fields.emplace_back(std::move(key), v);
                } else {
                    int v = value(&p, depth + 1);
                    if (v < 0) return -1;
                    nodes_[self].items.push_back(v);
                }
            }
            *pp = p;
            return self;
        }
        case 0xa: {
            nodes_.push_back(n);
            int v = value(&p, depth + 1);
            if (v < 0) return -1;
            nodes_[self].inner = v;
            *pp = p;
            return self;
        }
        default: return -1;
        }
        p += n.size;
        nodes_.push_back(n);
        *pp = p;
        return self;
    }
    const Bytes* b_ = nullptr;
    size_t table_ = 0, table_end_ = 0, base_ = 0;
    int root_ = -1;
    std::vector<Node> nodes_;
    std::vector<std::string> names_;
};

// ---- the save --------------------------------------------------------------------------------------
const long long kMaxCredits = 999999999;
const int kGarageHeader = 32;
const size_t kIndexEntry = 0x168, kIndexDigests = 0xe10, kIndexSize = 6000;
const int kIndexEntries = 5;
const int kListBase = 629, kListEntry = 40, kListCount = 0x260, kListFlags = 6, kListSeq = 28, kListId = 32, kListCode = 36;
const u8 kListInGarage = 0x40;
const int kDrivenCopy = 0x1e0;  // the profile keeps the first 480 bytes of the driven car's record
const int kRecOdometer = 0x08, kRecEngine = 0x0c, kRecOil = 0x10, kRecBody = 0x14, kRecDirt = 0x18;
const int kRecChassisPart = 0x80, kRecEnginePart = 0x84, kRecDrivePart = 0x88, kRecNaTunePart = 0xac, kRecTurboPart = 0xb0;
// garage4: the record's part words (tyre grades and ids, brake, brake controller, chassis, engine, drivetrain, gearbox,
// suspension, LSD, racing modify, NA tune, turbo, clutch, muffler, ASCC, TCSC). Matched against game-bought cars'
// records and the DEFAULT_PARTS table; garage_parts.inc lists each model's stock ids in this order.
const int kStockPartOffsets[] = {0x68, 0x6c, 0x70, 0x74, 0x78, 0x7c, 0x80, 0x84, 0x88, 0x8c, 0x90, 0x94, 0xa0, 0xac, 0xb0, 0xb8, 0xc0, 0xc8, 0xcc};
const int kStockPartCount = sizeof(kStockPartOffsets) / sizeof(kStockPartOffsets[0]);
const int kNewEngine = -300000;  // engine_life on a new car; a new car's oil and body values are 0
const unsigned kListFree = 0xffff8000;

inline Bytes read_bytes(const std::wstring& path) {
    Bytes out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    if (size.QuadPart > 0 && size.QuadPart < (1 << 28)) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr)) got = 0;
        out.resize(got);
    }
    CloseHandle(f);
    return out;
}
// Written beside the target and moved over it, so a failure can't leave half a file.
inline bool write_bytes(const std::wstring& path, const Bytes& data) {
    const std::wstring tmp = path + L".tmp";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    BOOL ok = WriteFile(f, data.data(), (DWORD)data.size(), &put, nullptr) && put == data.size();
    ok = FlushFileBuffers(f) && ok;
    CloseHandle(f);
    if (!ok || !MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp.c_str());
        return false;
    }
    return true;
}

struct Car {
    int slot = 0;  // which car in the garage file (each takes kSheets records)
    unsigned code = 0, id = 0;
    long long odometer = 0;  // metres
    bool current = false;
    // Condition, in the order the game's own accessors have them (odometer, engine_life, oil_life, body_life, dirtiness)
    int engine_m = 0;     // metres since new or overhaul: the value in the save counts up from -300000
    float oil_m = 0;      // metres since the last oil change
    int body_m = 0;       // metres on the body rigidity
    int dirt = 0, grime = 0;  // two bytes the game's Wash Car clears
    // From the game's list entry, so they include upgrades. 0 until the game has filled them in.
    int pp_now = 0, bhp_now = 0, weight_now = 0;
    // Part ids in the record
    unsigned engine_part = 0, drive_part = 0, chassis_part = 0, natune_part = 0xffffffff, turbo_part = 0xffffffff;
};

class Save {
public:
    Save() = default;
    // Everything has to decode and parse, or the save is treated as read only.
    bool load(const std::wstring& dir, std::wstring* err) {
        dir_ = dir;
        Bytes index_raw = read_bytes(dir + L"\\GT6_1.0");
        Bytes profile_raw = read_bytes(dir + L"\\GT6_1.1");
        Bytes garage_raw = read_bytes(dir + L"\\GT6_1.3");
        bool p1, p2, p3;
        if (index_raw.empty() || profile_raw.empty() || garage_raw.empty()) return fail(err, L"This save is missing some of its files.");
        if (!open_file(std::move(index_raw), &index_, &p1) || !open_file(std::move(profile_raw), &profile_, &p2) || !open_file(std::move(garage_raw), &garage_, &p3))
            return fail(err, L"This save didn't pass its own checksum, so it's left alone.");
        if (!p1 || !p2 || !p3 || index_.size() != kIndexSize) return fail(err, L"This save isn't laid out as expected, so it's left alone.");
        for (int i = 0; i < kIndexEntries; i++)
            if (index_[i * kIndexEntry + 0x104] != i + 1) return fail(err, L"This save isn't laid out as expected, so it's left alone.");
        if (!reparse()) return fail(err, L"This save's profile isn't laid out as expected, so it's left alone.");
        if (!read_garage()) return fail(err, L"This save's garage isn't laid out as expected, so it's left alone.");
        return true;
    }
    long long cash() const { return value({"user_profile", "cash"}); }
    long long days() const { return value({"user_profile", "gameday"}); }
    std::string licence() const { return text({"user_profile", "career_mode_license"}); }
    std::string first_name() const { return text({"user_profile", "residence", "player_firstname"}); }
    std::string last_name() const { return text({"user_profile", "residence", "player_lastname"}); }
    const std::vector<Car>& cars() const { return cars_; }
    int capacity() const { return capacity_; }
    // How far you've driven yourself (A-spec), in km: the lifetime total the game's Status page shows. -1 if not there.
    double driven_km() const {
        const int n = tree_.find({"user_profile", "total_aspec_running_km"});
        return n >= 0 && tree_.at(n).tag == 5 ? tree_.at(n).real : -1;
    }
    // (tests only: the Daily Spin's km checks use a copy of a save with this changed)
    bool set_driven_km(double km, std::wstring* err) {
        const int n = tree_.find({"user_profile", "total_aspec_running_km"});
        if (n < 0 || tree_.at(n).tag != 5 || tree_.at(n).size != 4) return fail(err, L"The distance isn't laid out as expected.");
        const float f = (float)km;
        unsigned u;
        memcpy(&u, &f, 4);
        u8* p = &profile_[tree_.at(n).data];
        p[0] = (u8)(u >> 24), p[1] = (u8)(u >> 16), p[2] = (u8)(u >> 8), p[3] = (u8)u;
        if (!reparse()) return fail(err, L"The distance isn't laid out as expected.");
        return touch_profile(err);
    }

    bool set_cash(long long v, std::wstring* err) {
        if (v < 0 || v > kMaxCredits) return fail(err, L"Credits have to be between 0 and 999,999,999.");
        const long long old = cash();
        if (old == v) return true;
        if (!book(&profile_, tree_, tree_.find({"user_profile", "bank_book"}), old, v)) return fail(err, L"The bank book isn't laid out as expected, so credits weren't changed.");
        int blob = tree_.find({"user_profile", "bank_book_blob"});
        if (blob < 0 || tree_.at(blob).tag != 6) return fail(err, L"The bank book isn't laid out as expected, so credits weren't changed.");
        // The game checks payments against this encrypted copy too (UserProfile.ad, writeBankBook)
        const size_t at = tree_.at(blob).data, size = tree_.at(blob).size;
        Bytes inner(profile_.begin() + at, profile_.begin() + at + size);
        Tree t;
        if (!decrypt(&inner) || !t.parse(inner, 0) || !book(&inner, t, t.root(), old, v)) return fail(err, L"The bank book isn't laid out as expected, so credits weren't changed.");
        Bytes sealed = encrypt(inner, salt());
        if (sealed.size() != size) return fail(err, L"The bank book isn't laid out as expected, so credits weren't changed.");
        memcpy(&profile_[at], sealed.data(), size);
        put_long(&profile_, tree_, tree_.find({"user_profile", "cash"}), v);
        return touch_profile(err);
    }
    bool set_name(const std::string& first, const std::string& last, std::wstring* err) {
        if (first.empty() || last.empty() || first.size() > 16 || last.size() > 16) return fail(err, L"Names have to be 1 to 16 characters.");
        for (const std::string* s : {&first, &last})
            for (unsigned char c : *s)
                if (c < 32 || c > 126) return fail(err, L"Names can only use plain letters, numbers and punctuation.");
        if (!put_name({"user_profile", "residence", "player_firstname"}, first, err)) return false;
        if (!put_name({"user_profile", "residence", "player_lastname"}, last, err)) return false;
        // What the game shows is "F. Lastname" in the players blobs: 0xfd, then the text
        const std::string shown = first.substr(0, 1) + ". " + last;
        int players = tree_.find({"user_profile", "residence", "players"});
        if (players >= 0 && tree_.at(players).tag == 8)
            for (int it : tree_.at(players).items) {
                int data = tree_.find({"data"}, it);
                if (data < 0 || tree_.at(data).tag != 6 || tree_.at(data).size < 0x40) continue;
                u8* d = &profile_[tree_.at(data).data];
                if (d[9] != 0xfd) continue;
                memset(d + 10, 0, 0x21);
                memcpy(d + 10, shown.data(), std::min<size_t>(shown.size(), 0x20));
            }
        return touch_profile(err);
    }
    // A copy keeps the original's parts, colour and settings, with a new garage id. *made is the new car's slot.
    bool duplicate_car(int slot, std::wstring* err, int* made = nullptr) {
        if (!car_at(slot)) return fail(err, L"That car wasn't found.");
        return place_copy(rec(slot, 0), list_entry(slot), err, made);
    }
    // The same, from another save (a backup, say). Records from a different layout are refused by load().
    bool add_car_from(Save& other, int slot, std::wstring* err, int* made = nullptr) {
        if (!other.car_at(slot) || !other.list_ok()) return fail(err, L"That car couldn't be read from the other save.");
        return place_copy(other.rec(slot, 0), other.list_entry(slot), err, made);
    }
    // A new car of any model, for the launcher's Daily Spin. If the garage already has one of that model, it's a copy of
    // that with new-car wear (exact). Otherwise another car's records are the template, with the model's code and its
    // chassis, engine and drivetrain rows from the game's database, tuning parts taken off and new-car wear. The list
    // entry's stats are the template's until the game fills them in. *made is the new car's slot.
    // garage4: `stock` (kStockPartCount words, in kStockPartOffsets order) puts the model's own stock parts in every
    // part word, so tyres, brakes, gearbox, suspension, LSD and the rest aren't the template car's. Chassis, engine
    // and drivetrain still come from the arguments.
    bool add_model(unsigned code, unsigned chassis, unsigned engine, unsigned drive, std::wstring* err, int* made = nullptr, const unsigned* stock = nullptr) {
        if (cars_.empty()) return fail(err, L"The garage has no car to start from.");
        const Car* from = nullptr;
        for (auto& c : cars_)
            if (c.code == code && !from) from = &c;
        const bool same = from != nullptr;
        if (!from) from = &cars_.front();
        if (!list_ok()) return fail(err, L"The car list isn't laid out as expected, so nothing was changed.");
        const int src = from->slot;
        Bytes recs(rec(src, 0), rec(src, 0) + (size_t)sheets_ * rec_size_);
        Bytes entry(list_entry(src), list_entry(src) + kListEntry);
        for (int i = 0; i < sheets_; i++) {
            u8* r = &recs[(size_t)i * rec_size_];
            put_be32(r + kRecOdometer, 0);
            put_be32(r + kRecEngine, (unsigned)kNewEngine);
            put_be32(r + kRecOil, 0);
            put_be32(r + kRecBody, 0);
            r[kRecDirt] = 0;
            r[kRecDirt + 1] = 10;
            if (!same) {
                put_be32(r + 0x60, code);
                put_be32(r + kRecChassisPart, chassis);
                put_be32(r + kRecEnginePart, engine);
                put_be32(r + kRecDrivePart, drive);
                put_be32(r + kRecNaTunePart, 0xffffffff);
                put_be32(r + kRecTurboPart, 0xffffffff);
                put_be32(r + 0x1c4, 0);  // owned-parts bits
            }
            if (stock) {  // garage4
                for (int k = 0; k < kStockPartCount; k++) {
                    const int off = kStockPartOffsets[k];
                    if (off != kRecChassisPart && off != kRecEnginePart && off != kRecDrivePart) put_be32(r + off, stock[k]);
                }
                put_be32(r + 0x1c4, 0);  // a new car owns no extra parts, also when it's a second one of a model
            }
        }
        if (!same) put_be32(&entry[kListCode], code << 15 | (be32(&entry[kListCode]) & 0x7fff));
        return place_copy(recs.data(), entry.data(), err, made);
    }
    // garage4: the Car List's packed PP, power (PS) and weight for a car, other bits kept (see read_garage).
    bool set_list_stats(int slot, int pp, int ps, int kg, std::wstring* err) {
        u8* e = list_entry(slot);
        if (!e || !car_at(slot)) return fail(err, L"That car wasn't found.");
        auto put15 = [](u8* p, unsigned v, unsigned mask) {
            const unsigned w = ((unsigned)(p[0] << 8 | p[1]) & ~mask) | (v & mask);
            p[0] = (u8)(w >> 8);
            p[1] = (u8)w;
        };
        put15(e + 20, (unsigned)pp * 2, 0x7fff);
        put15(e + 22, (unsigned)ps * 2, 0x7fff);
        put15(e + 16, (unsigned)kg / 2, 0x3ff);
        return read_garage_or(err);
    }
    // spin: the rest of the Car List's columns for a car: maker (the TUNER id), country, drivetrain, year, aspiration,
    // racing-car and no-dirt flags, and length. Worked out from 29 cars the game wrote itself, all matching the car
    // database (GENERIC_CAR); other bits kept. Big-endian fields in the 40-byte entry:
    //   +6 word: country << 23 | drive << 20 (0 FR, 1 FF, 2 4WD, 3 MR, 4 RR) | (year - 1800, 0 for none) << 12
    //            | aspiration << 8 (0 NA, 1 turbo, 2 supercharger, 4 electric) | 0x10 racing car | 0x02 no dirt
    //   +12 word: tuner << 7 (9 bits)     +15 half: length in cm << 5 (10 bits)
    bool set_list_model(int slot, int tuner, int country, int drive, int year, int asp, bool racing, bool dirt, int length_mm, std::wstring* err) {
        u8* e = list_entry(slot);
        if (!e || !car_at(slot)) return fail(err, L"That car wasn't found.");
        const unsigned yr = year > 1800 && year < 1800 + 256 ? (unsigned)(year - 1800) : 0;
        const unsigned w = (unsigned)(country & 0x7f) << 23 | (unsigned)(drive & 7) << 20 | yr << 12 | (unsigned)(asp & 0xf) << 8 |
                           (racing ? 0x10u : 0u) | (dirt ? 0u : 0x02u);
        put_be32(e + 6, (be32(e + 6) & ~0x3fffff12u) | w);
        put_be32(e + 12, (be32(e + 12) & ~0xff80u) | ((unsigned)tuner & 0x1ff) << 7);
        const unsigned cm = (unsigned)std::clamp(length_mm / 10, 0, 0x3ff);
        const unsigned h = ((unsigned)(e[15] << 8 | e[16]) & ~0x7fe0u) | cm << 5;
        e[15] = (u8)(h >> 8);
        e[16] = (u8)h;
        return read_garage_or(err);
    }
    // A word in all of a car's records, and in the profile's copy if it's the car being driven.
    bool set_record_word(int slot, int off, unsigned v, std::wstring* err) {
        const Car* c = car_at(slot);
        if (!c || off < 0 || off + 4 > rec_size_) return fail(err, L"That car wasn't found.");
        for (int i = 0; i < sheets_; i++) put_be32(rec(slot, i) + off, v);
        if (c->current && off + 4 <= kDrivenCopy) put_be32(driven_copy() + off, v);
        return read_garage_or(err);
    }
    // Wear lives in the first record only; the other two keep new-car values.
    bool set_record_byte(int slot, int off, u8 v, std::wstring* err) {
        const Car* c = car_at(slot);
        if (!c || off < 0 || off >= rec_size_) return fail(err, L"That car wasn't found.");
        rec(slot, 0)[off] = v;
        if (c->current && off < kDrivenCopy) driven_copy()[off] = v;
        return read_garage_or(err);
    }
    bool set_condition_word(int slot, int off, unsigned v, std::wstring* err) {
        const Car* c = car_at(slot);
        if (!c || off < 0 || off + 4 > rec_size_) return fail(err, L"That car wasn't found.");
        put_be32(rec(slot, 0) + off, v);
        if (c->current && off + 4 <= kDrivenCopy) put_be32(driven_copy() + off, v);
        return read_garage_or(err);
    }
    // Puts a car's wear back to new-car values. The odometer stays.
    enum { SERVICE_WASH = 1, SERVICE_OIL = 2, SERVICE_ENGINE = 4, SERVICE_BODY = 8 };
    bool service_car(int slot, int what, std::wstring* err) {
        if ((what & SERVICE_ENGINE) && !set_condition_word(slot, kRecEngine, (unsigned)kNewEngine, err)) return false;
        if ((what & SERVICE_OIL) && !set_condition_word(slot, kRecOil, 0, err)) return false;
        if ((what & SERVICE_BODY) && !set_condition_word(slot, kRecBody, 0, err)) return false;
        if ((what & SERVICE_WASH) && (!set_record_byte(slot, kRecDirt, 0, err) || !set_record_byte(slot, kRecDirt + 1, 0, err))) return false;
        return true;
    }
    bool remove_car(int slot, std::wstring* err) {
        const Car* c = car_at(slot);
        if (!c) return fail(err, L"That car wasn't found.");
        if (c->current) return fail(err, L"This is the car being driven. Change car in the game first.");
        if (cars_.size() <= 1) return fail(err, L"The garage has to keep at least one car.");
        if (!list_ok()) return fail(err, L"The car list isn't laid out as expected, so nothing was changed.");
        // as the game's own Sell does: the record goes, the list keeps the entry with its in-garage bit cleared
        for (int i = 0; i < sheets_; i++) memset(rec(slot, i), 0, rec_size_);
        list_entry(slot)[kListFlags] &= ~kListInGarage;
        return read_garage_or(err);
    }
    // Writes GT6_1.0, .1, .3 and PARAM.SFO, then reads them back through load() before saying it worked.
    bool write(std::wstring* err) {
        const unsigned s = salt();
        Bytes profile_sealed = seal_file(profile_, true, s ^ 0x5a5a5a5a), garage_sealed = seal_file(garage_, true, s ^ 0xa5a5a5a5);
        // GT6_1.0 lists each file's unpacked size, and has a digest of each sealed file
        static const Tiger tiger;
        for (int i = 0; i < kIndexEntries; i++) {
            const size_t e = (size_t)i * kIndexEntry;
            const Bytes* sealed = index_[e + 0x104] == 1 ? &profile_sealed : index_[e + 0x104] == 3 ? &garage_sealed : nullptr;
            if (!sealed) continue;
            if (sealed == &profile_sealed) put_be32(&index_[e + 0x100], (unsigned)profile_.size());
            tiger.hash(sealed->data(), sealed->size(), &index_[kIndexDigests + (size_t)index_[e + 0x104] * 24]);
        }
        Bytes index_sealed = seal_file(index_, true, s);
        // check the packing before anything is written
        Bytes check;
        bool packed = false;
        if (!open_file(profile_sealed, &check, &packed) || check != profile_ || !open_file(garage_sealed, &check, &packed) || check != garage_ || !open_file(index_sealed, &check, &packed) || check != index_)
            return fail(err, L"The new save didn't check out, so nothing was written.");
        Bytes sfo = read_bytes(dir_ + L"\\PARAM.SFO");
        update_summary(&sfo);
        if (!write_bytes(dir_ + L"\\GT6_1.3", garage_sealed) || !write_bytes(dir_ + L"\\GT6_1.1", profile_sealed) || !write_bytes(dir_ + L"\\GT6_1.0", index_sealed) || (!sfo.empty() && !write_bytes(dir_ + L"\\PARAM.SFO", sfo)))
            return fail(err, L"Writing the save failed partway. Use Undo last change to put it back.");
        Save again;
        std::wstring why;
        if (!again.load(dir_, &why) || again.profile_ != profile_ || again.garage_ != garage_) return fail(err, L"The save didn't read back the same. Use Undo last change to put it back.");
        return true;
    }

private:
    static bool fail(std::wstring* err, const wchar_t* why) {
        if (err) *err = why;
        return false;
    }
    static unsigned salt() {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return (unsigned)t.QuadPart * 2654435761u;
    }
    long long value(std::initializer_list<const char*> path) const {
        int n = tree_.find(path);
        return n < 0 ? 0 : tree_.at(n).num;
    }
    std::string text(std::initializer_list<const char*> path) const {
        int n = tree_.find(path);
        return n >= 0 && tree_.at(n).tag == 7 ? tree_.at(n).text : std::string();
    }
    bool reparse() { return tree_.parse(profile_, 0x10); }
    static bool put_long(Bytes* b, const Tree& t, int n, long long v) {
        if (n < 0 || t.at(n).size != 8) return false;
        u8* p = b->data() + t.at(n).data;
        put_be32(p, (unsigned)((unsigned long long)v >> 32));
        put_be32(p + 4, (unsigned)v);
        return true;
    }
    static bool put_int(Bytes* b, const Tree& t, int n, int v) {
        if (n < 0 || t.at(n).size != 4) return false;
        put_be32(b->data() + t.at(n).data, (unsigned)v);
        return true;
    }
    // One ledger entry, as writeBankBook does it
    static bool book(Bytes* b, const Tree& t, int root, long long old, long long v) {
        int prev = t.find({"prev"}, root), cur = t.find({"current"}, root), diff = t.find({"diff"}, root), index = t.find({"history_index"}, root), loops = t.find({"history_loop_count"}, root), when = t.find({"datetime_sec"}, root),
            hp = t.find({"history_prev"}, root), hd = t.find({"history_diff"}, root), hc = t.find({"history_current"}, root), ht = t.find({"history_datetime_sec"}, root);
        if (prev < 0 || cur < 0 || diff < 0 || index < 0 || loops < 0 || when < 0 || hp < 0 || hd < 0 || hc < 0 || ht < 0) return false;
        if (t.at(cur).num != old) return false;
        const int i = (int)t.at(index).num, size = (int)t.at(hp).items.size();
        if (i < 0 || i >= size || (int)t.at(hd).items.size() != size || (int)t.at(hc).items.size() != size || (int)t.at(ht).items.size() != size) return false;
        const long long stamp = t.at(when).num;
        bool ok = put_long(b, t, prev, old) && put_long(b, t, diff, v - old) && put_long(b, t, cur, v);
        ok = ok && put_long(b, t, t.at(hp).items[i], old) && put_long(b, t, t.at(hd).items[i], v - old) && put_long(b, t, t.at(hc).items[i], v) && put_long(b, t, t.at(ht).items[i], stamp);
        ok = ok && put_int(b, t, index, i + 1 == size ? 0 : i + 1);
        if (i + 1 == size) ok = ok && put_int(b, t, loops, (int)t.at(loops).num + 1);
        return ok;
    }
    bool touch_profile(std::wstring* err) {
        if (!reparse()) return fail(err, L"That change didn't parse afterwards, so it wasn't kept.");
        return true;
    }
    // Names are ids into the name table, which only ever grows here.
    bool put_name(std::initializer_list<const char*> path, const std::string& name, std::wstring* err) {
        int n = tree_.find(path);
        if (n < 0 || tree_.at(n).tag != 7) return fail(err, L"The name isn't laid out as expected, so it wasn't changed.");
        const std::vector<std::string>& names = tree_.names();
        int id = -1;
        for (size_t i = 0; i < names.size(); i++)
            if (names[i] == name) id = (int)i;
        if (id < 0) {
            // add it: a length byte and the text at the end, one more in the count, and the header's size
            size_t p = tree_.table();
            int count = (int)names.size();
            if (count == 0x7f || count >= 0x7fff) return fail(err, L"The name table is full, so the name wasn't changed.");
            id = count;
            count++;
            if (profile_[p] & 0x80) {
                profile_[p] = (u8)(0x80 | count >> 8);
                profile_[p + 1] = (u8)count;
            } else {
                profile_[p] = (u8)count;
            }
            profile_.insert(profile_.end(), (u8)name.size());
            profile_.insert(profile_.end(), name.begin(), name.end());
        }
        // the id in place: an id above 0x7f takes two bytes
        const size_t at = tree_.at(n).data, had = tree_.at(n).size, want = id < 0x80 ? 1 : 2;
        if (want != had) {
            if (want > had) profile_.insert(profile_.begin() + at, (u8)0);
            else profile_.erase(profile_.begin() + at);
            const unsigned table = be32(&profile_[0x11]) + (unsigned)want - (unsigned)had;
            put_be32(&profile_[0x11], table);
        }
        if (want == 1) profile_[at] = (u8)id;
        else {
            profile_[at] = (u8)(0x80 | id >> 8);
            profile_[at + 1] = (u8)id;
        }
        put_be32(&profile_[0xc], (unsigned)profile_.size() - 0x10);
        return touch_profile(err);
    }
    // `recs` is a car's run of records, `entry` its list entry. It goes past every entry in the list, including
    // sold cars', which the game keeps.
    bool place_copy(const u8* recs, const u8* entry, std::wstring* err, int* made) {
        int to = 0;
        while (to < capacity_ && list_entry(to) && be32(list_entry(to) + kListId) != kListFree) to++;
        if (to >= capacity_) return fail(err, L"The garage is full.");
        if (!list_ok() || !list_entry(to) || !entry) return fail(err, L"The car list isn't laid out as expected, so nothing was changed.");
        for (int i = 0; i < sheets_; i++) {
            u8* dst = rec(to, i);
            memcpy(dst, recs + (size_t)i * rec_size_, rec_size_);
            dst[4] &= 0x7f;  // only the car being driven has this bit
            put_be32(dst + 0x64, (unsigned)to);
        }
        u8* e = list_entry(to);
        memcpy(e, entry, kListEntry);
        put_seq(e, next_seq());
        put_be32(e + kListId, (unsigned)to << 15);
        bump_seq();
        add_to_count(1);
        if (made) *made = to;
        return read_garage_or(err);
    }
    // The profile's garage blob ends in one packed 40 byte entry per garage slot, which the Car List reads:
    // stats (28 bytes), a fill number (from bit 15 of 4 bytes), the slot (from bit 15 of 4 bytes), the car code (from bit 15).
    // A free entry has all ones where the slot goes.
    u8* list_entry(int slot) {
        int blob = tree_.find({"user_profile", "garage"});
        if (blob < 0 || tree_.at(blob).tag != 6 || slot < 0 || slot >= capacity_) return nullptr;
        const size_t off = (size_t)kListBase + (size_t)slot * kListEntry;
        if (off + kListEntry > tree_.at(blob).size) return nullptr;
        return &profile_[tree_.at(blob).data + off];
    }
    static void put_seq(u8* e, unsigned seq) { put_be32(e + kListSeq, seq << 15); }
    // Every car has to have its entry in the list before cars are added or taken away.
    bool list_ok() {
        for (auto& c : cars_) {
            const u8* e = list_entry(c.slot);
            if (!e || be32(e + kListId) != (unsigned)c.slot << 15 || be32(e + kListCode) >> 15 != c.code) return false;
        }
        return true;
    }
    u8* driven_copy() {
        int blob = tree_.find({"user_profile", "garage"});
        return &profile_[tree_.at(blob).data + 8];
    }
    // Words at +0x260 in the blob, each from bit 7 up: how many cars, then the next stats fill number
    // (a real purchase moved them 27 to 28 and 15 to 16).
    u8* count_word(int i) {
        int blob = tree_.find({"user_profile", "garage"});
        return &profile_[tree_.at(blob).data + kListCount + (size_t)i * 4];
    }
    void add_to_count(int by) { put_be32(count_word(0), be32(count_word(0)) + (unsigned)(by * 0x80)); }
    unsigned next_seq() { return be32(count_word(1)) >> 7; }
    void bump_seq() { put_be32(count_word(1), be32(count_word(1)) + 0x80); }
    u8* rec(int slot, int sheet) { return &garage_[kGarageHeader + ((size_t)slot * sheets_ + sheet) * rec_size_]; }
    const u8* rec(int slot, int sheet) const { return &garage_[kGarageHeader + ((size_t)slot * sheets_ + sheet) * rec_size_]; }
    const Car* car_at(int slot) const {
        for (auto& c : cars_)
            if (c.slot == slot) return &c;
        return nullptr;
    }
    bool read_garage_or(std::wstring* err) {
        if (!read_garage()) return fail(err, L"The garage didn't parse afterwards, so the change wasn't kept.");
        return true;
    }
    bool read_garage() {
        cars_.clear();
        if (garage_.size() < kGarageHeader || memcmp(garage_.data(), "GARG", 4)) return false;
        rec_size_ = (int)be32(&garage_[8]);
        sheets_ = (int)be32(&garage_[12]);
        capacity_ = (int)be32(&garage_[16]);
        if (rec_size_ != 640 || sheets_ != 3 || capacity_ <= 0 || capacity_ > 4096) return false;
        if (garage_.size() != kGarageHeader + (size_t)capacity_ * sheets_ * rec_size_) return false;
        // The car being driven is also in the profile: 8 bytes, then a copy of its record.
        unsigned driving = 0xffffffff;
        int blob = tree_.find({"user_profile", "garage"});
        if (blob >= 0 && tree_.at(blob).tag == 6 && tree_.at(blob).size >= 8 + 0x68) driving = be32(&profile_[tree_.at(blob).data + 8 + 0x64]);
        for (int s = 0; s < capacity_; s++) {
            const u8* r = rec(s, 0);
            if (std::all_of(r, r + rec_size_, [](u8 c) { return c == 0; })) continue;
            Car c;
            c.slot = s;
            c.code = be32(r + 0x60);
            c.id = be32(r + 0x64);
            c.odometer = be32(r + kRecOdometer);
            c.current = c.id == driving;
            c.engine_m = (int)be32(r + kRecEngine) - kNewEngine;
            unsigned oil = be32(r + kRecOil);
            memcpy(&c.oil_m, &oil, 4);
            c.body_m = (int)be32(r + kRecBody);
            c.dirt = r[kRecDirt];
            c.grime = r[kRecDirt + 1];
            c.engine_part = be32(r + kRecEnginePart);
            c.drive_part = be32(r + kRecDrivePart);
            c.chassis_part = be32(r + kRecChassisPart);
            c.natune_part = be32(r + kRecNaTunePart);
            c.turbo_part = be32(r + kRecTurboPart);
            if (const u8* e = list_entry(s)) {
                // packed: PP * 2 and power in PS * 2 in the low bits of two words; weight / 2 in the low 10 bits of another
                const unsigned pp = (e[20] << 8 | e[21]) & 0x7fff, ps = (e[22] << 8 | e[23]) & 0x7fff, kg = (e[16] << 8 | e[17]) & 0x3ff;
                c.pp_now = pp / 2;
                c.bhp_now = (int)(ps / 2 * 0.9863 + 0.5);
                c.weight_now = kg * 2;
            }
            cars_.push_back(c);
        }
        return true;
    }
    // PARAM.SFO's DETAIL: "label: days\nlabel: credits\nlabel: car". Only the credits number changes.
    void update_summary(Bytes* b) const {
        Bytes& s = *b;
        if (s.size() < 20 || memcmp(s.data(), "\0PSF", 4)) return;
        unsigned keys = le32(&s[8]), vals = le32(&s[12]), count = le32(&s[16]);
        for (unsigned i = 0; i < count && 20 + (size_t)i * 16 + 16 <= s.size(); i++) {
            u8* e = &s[20 + i * 16];
            size_t k = (size_t)keys + (e[0] | e[1] << 8);
            size_t len = le32(e + 4), max = le32(e + 8), v = (size_t)vals + le32(e + 12);
            if (k >= s.size() || v + max > s.size() || len > max) continue;
            if (strncmp((const char*)&s[k], "DETAIL", s.size() - k)) continue;
            std::string text((const char*)&s[v], strnlen((const char*)&s[v], len));
            size_t a = text.find('\n');
            if (a == std::string::npos) return;
            size_t b2 = text.find('\n', a + 1);
            size_t c = text.find(": ", a + 1);
            if (b2 == std::string::npos || c == std::string::npos || c > b2) return;
            std::string num = std::to_string(cash());
            for (int p = (int)num.size() - 3; p > 0; p -= 3) num.insert(p, ",");
            text = text.substr(0, c + 2) + num + text.substr(b2);
            if (text.size() + 1 > max) return;
            memset(&s[v], 0, max);
            memcpy(&s[v], text.data(), text.size());
            unsigned used = (unsigned)text.size() + 1;
            for (int q = 0; q < 4; q++) e[4 + q] = (u8)(used >> (q * 8));
            return;
        }
    }
    std::wstring dir_;
    Bytes index_, profile_, garage_;
    Tree tree_;
    std::vector<Car> cars_;
    int rec_size_ = 0, sheets_ = 0, capacity_ = 0;
};

}  // namespace garage
