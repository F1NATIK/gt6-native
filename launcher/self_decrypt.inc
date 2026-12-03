// Makes the files GT6.exe loads from the player's own PS3 files: the game program from the update's EMAIN.SELF, and the
// firmware modules from Sony's PS3UPDAT.PUP. All keys come from the player's ps3_keys.txt; none are in this source.
// Results are only used when they match the SHA-256 the build expects (kFingerprints in game_setup.inc).
//
// SELF and PUP files are untrusted input: every offset and size is checked before use.
// Uses only Win32 and the standard library. Needs pkg_install.inc.

namespace self {

using pkg::be32;
using pkg::be64;
using pkg::u64;
using pkg::u8;
using std::string;
using std::vector;
using std::wstring;
typedef vector<u8> Bytes;

inline unsigned be16(const u8* p) { return (unsigned)p[0] << 8 | p[1]; }

// ---- keys ----------------------------------------------------------------------------------------
class Keys {
public:
    explicit Keys(const wstring& file) {
        FILE* f = _wfopen(file.c_str(), L"rb");
        if (!f) return;
        char line[1024];
        while (fgets(line, sizeof(line), f)) {
            string l = line;
            size_t eq = l.find('=');
            if (eq == string::npos || l[0] == '#' || l[0] == ';') continue;
            string n = l.substr(0, eq);
            n.erase(0, n.find_first_not_of(" \t"));
            n.erase(n.find_last_not_of(" \t") + 1);
            Bytes v;
            string hex;
            for (char c : l.substr(eq + 1))
                if (isxdigit((unsigned char)c)) hex += c;
            for (size_t i = 0; i + 1 < hex.size(); i += 2) v.push_back((u8)strtoul(hex.substr(i, 2).c_str(), nullptr, 16));
            keys_[n] = v;
        }
        fclose(f);
    }
    // The key if it's the right length, else null with the name added to `missing`.
    const u8* get(const char* name, size_t len, std::set<string>* missing) const {
        auto it = keys_.find(name);
        if (it != keys_.end() && it->second.size() == len) return it->second.data();
        if (missing) missing->insert(name);
        return nullptr;
    }

private:
    std::map<string, Bytes> keys_;
};

// ---- AES -----------------------------------------------------------------------------------------
class Aes {
public:
    Aes(const u8* key, unsigned bytes) {
        ok_ = BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) >= 0 &&
              BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0) >= 0 &&
              BCryptGenerateSymmetricKey(alg_, &key_, nullptr, 0, (PUCHAR)key, bytes, 0) >= 0;
    }
    ~Aes() {
        if (key_) BCryptDestroyKey(key_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }
    bool ecb_decrypt(u8* d, size_t n) {
        ULONG got = 0;
        return ok_ && BCryptDecrypt(key_, d, (ULONG)n, nullptr, nullptr, 0, d, (ULONG)n, &got, 0) >= 0;
    }
    bool cbc_decrypt(u8* d, size_t n, const u8* iv) {  // whole blocks only
        Bytes prev(iv, iv + 16), cur(16);
        for (size_t i = 0; i + 16 <= n; i += 16) {
            memcpy(cur.data(), d + i, 16);
            if (!ecb_decrypt(d + i, 16)) return false;
            for (int j = 0; j < 16; j++) d[i + j] ^= prev[j];
            prev = cur;
        }
        return true;
    }
    bool ctr(u8* d, size_t n, const u8* iv) {
        if (!ok_) return false;
        const size_t kBatch = 1u << 20;
        Bytes stream(kBatch);
        u64 hi = be64(iv), lo = be64(iv + 8);
        for (size_t pos = 0; pos < n; pos += kBatch) {
            const size_t part = std::min(kBatch, n - pos), blocks = (part + 15) / 16;
            for (size_t b = 0; b < blocks; b++) {
                u8* o = &stream[b * 16];
                for (int i = 0; i < 8; i++) o[i] = (u8)(hi >> (56 - i * 8)), o[8 + i] = (u8)(lo >> (56 - i * 8));
                if (++lo == 0) hi++;
            }
            ULONG got = 0;
            if (BCryptEncrypt(key_, stream.data(), (ULONG)(blocks * 16), nullptr, nullptr, 0, stream.data(), (ULONG)(blocks * 16), &got, 0) < 0) return false;
            for (size_t i = 0; i < part; i++) d[pos + i] ^= stream[i];
        }
        return true;
    }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
    bool ok_ = false;
};

inline string sha256_hex(const Bytes& d) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    u8 out[32] = {};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return "";
    bool ok = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0;
    const size_t kPart = 1u << 30;
    for (size_t pos = 0; ok && pos < d.size(); pos += kPart)
        ok = BCryptHashData(h, (PUCHAR)d.data() + pos, (ULONG)std::min(kPart, d.size() - pos), 0) >= 0;
    ok = ok && BCryptFinishHash(h, out, 32, 0) >= 0;
    if (h) BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    if (!ok) return "";
    string s;
    char b[3];
    for (u8 c : out) {
        snprintf(b, 3, "%02x", c);
        s += b;
    }
    return s;
}

// ---- zlib (the SELF and firmware sections are zlib streams) ---------------------------------------
class Inflater {
public:
    // Appends to `out`; false if the stream is bad or would pass `limit`.
    static bool zlib(const u8* d, size_t n, Bytes* out, size_t limit) {
        if (n < 2 || (d[0] & 15) != 8 || ((d[0] << 8 | d[1]) % 31)) return false;
        Inflater z(d + 2, n - 2, out, limit);
        return z.run();
    }
    // The same without zlib's two byte header and checksum (GT6's save files).
    static bool raw(const u8* d, size_t n, Bytes* out, size_t limit) {
        Inflater z(d, n, out, limit);
        return z.run();
    }

private:
    Inflater(const u8* d, size_t n, Bytes* out, size_t limit) : d_(d), n_(n), out_(out), limit_(limit), start_(out->size()) {}
    struct Table {
        unsigned short count[16], symbol[288];
    };
    int bits(int want) {
        unsigned v = hold_;
        while (have_ < want) {
            if (pos_ >= n_) return -1;
            v |= (unsigned)d_[pos_++] << have_;
            have_ += 8;
        }
        hold_ = want == 32 ? 0 : v >> want;
        have_ -= want;
        return (int)(v & ((1u << want) - 1));
    }
    static void build(Table* t, const u8* lens, int count) {
        memset(t->count, 0, sizeof(t->count));
        for (int i = 0; i < count; i++) t->count[lens[i]]++;
        t->count[0] = 0;
        unsigned short off[16];
        off[1] = 0;
        for (int i = 1; i < 15; i++) off[i + 1] = off[i] + t->count[i];
        for (int i = 0; i < count; i++)
            if (lens[i]) t->symbol[off[lens[i]]++] = (unsigned short)i;
    }
    int decode(const Table& t) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; len++) {
            int b = bits(1);
            if (b < 0) return -1;
            code |= b;
            const int count = t.count[len];
            if (code - count < first) return t.symbol[index + (code - first)];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        return -1;
    }
    bool codes(const Table& lit, const Table& dist) {
        static const unsigned short lbase[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static const unsigned char lext[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static const unsigned short dbase[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        static const unsigned char dext[] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (;;) {
            int s = decode(lit);
            if (s < 0 || s > 285) return false;
            if (s < 256) {
                if (out_->size() >= limit_) return false;
                out_->push_back((u8)s);
            } else if (s == 256) {
                return true;
            } else {
                s -= 257;
                int e = bits(lext[s]);
                if (e < 0) return false;
                const size_t len = lbase[s] + (size_t)e;
                int ds = decode(dist);
                if (ds < 0 || ds > 29) return false;
                e = bits(dext[ds]);
                if (e < 0) return false;
                const size_t back = dbase[ds] + (size_t)e;
                if (back > out_->size() - start_ || out_->size() + len > limit_) return false;
                size_t from = out_->size() - back;
                for (size_t i = 0; i < len; i++) out_->push_back((*out_)[from + i]);
            }
        }
    }
    bool run() {
        for (;;) {
            const int last = bits(1), type = bits(2);
            if (last < 0 || type < 0) return false;
            if (type == 0) {
                hold_ = 0;
                have_ = 0;
                if (pos_ + 4 > n_) return false;
                const size_t len = d_[pos_] | d_[pos_ + 1] << 8;
                pos_ += 4;
                if (len > n_ - pos_ || out_->size() + len > limit_) return false;
                out_->insert(out_->end(), d_ + pos_, d_ + pos_ + len);
                pos_ += len;
            } else if (type == 1) {
                u8 l[320];
                int i = 0;
                for (; i < 144; i++) l[i] = 8;
                for (; i < 256; i++) l[i] = 9;
                for (; i < 280; i++) l[i] = 7;
                for (; i < 288; i++) l[i] = 8;
                Table lit, dist;
                build(&lit, l, 288);
                for (i = 0; i < 30; i++) l[i] = 5;
                build(&dist, l, 30);
                if (!codes(lit, dist)) return false;
            } else if (type == 2) {
                const int nlen = bits(5), ndist = bits(5), ncode = bits(4);
                if (nlen < 0 || ndist < 0 || ncode < 0) return false;
                static const u8 order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
                u8 l[320] = {};
                for (int i = 0; i < ncode + 4; i++) {
                    const int v = bits(3);
                    if (v < 0) return false;
                    l[order[i]] = (u8)v;
                }
                Table cl, lit, dist;
                build(&cl, l, 19);
                const int total = nlen + 257 + ndist + 1;
                if (total > 320) return false;
                memset(l, 0, sizeof(l));
                for (int i = 0; i < total;) {
                    int s = decode(cl);
                    if (s < 0) return false;
                    if (s < 16) {
                        l[i++] = (u8)s;
                    } else {
                        int prev = 0, rep;
                        if (s == 16) {
                            if (!i) return false;
                            prev = l[i - 1];
                            rep = bits(2) + 3;
                        } else if (s == 17) {
                            rep = bits(3) + 3;
                        } else {
                            rep = bits(7) + 11;
                        }
                        if (rep < 3 || i + rep > total) return false;
                        while (rep--) l[i++] = (u8)prev;
                    }
                }
                build(&lit, l, nlen + 257);
                build(&dist, l + nlen + 257, ndist + 1);
                if (!codes(lit, dist)) return false;
            } else {
                return false;
            }
            if (last) return true;
        }
    }
    const u8* d_;
    size_t n_, pos_ = 0;
    Bytes* out_;
    size_t limit_, start_;
    unsigned hold_ = 0;
    int have_ = 0;
};

// ---- the SCE container ---------------------------------------------------------------------------
const u64 kMaxOutput = 1ull << 31;

struct Section {
    u64 offset = 0, size = 0;
    unsigned type = 0, program = 0, encrypted = 0, key_idx = 0, iv_idx = 0, compressed = 0;
};
struct Sce {
    const Bytes* file = nullptr;
    vector<Section> sections;
    Bytes keys;
};

// Unwraps the metadata. `npdrm_key` (16 bytes) is for program type 8, null otherwise.
inline bool sce_metadata(const Bytes& f, const u8* erk, const u8* riv, const u8* npdrm_key, Sce* out, string* err) {
    auto fail = [&](const char* why) {
        *err = why;
        return false;
    };
    if (f.size() < 0x20 || memcmp(f.data(), "SCE\0", 4)) return fail("isn't an SCE file");
    const unsigned flags = be16(&f[8]);
    const u64 meta_off = be32(&f[0x0C]), hdr_len = be64(&f[0x10]);
    const u64 info = meta_off + 0x20;
    if (hdr_len > f.size() || info + 0x40 > hdr_len) return fail("is damaged (bad header)");
    Bytes head(f.begin() + (size_t)info, f.begin() + (size_t)hdr_len);
    if (flags & 0x8000) return fail("is a debug file, which this doesn't read");
    if (npdrm_key) {
        Aes a(npdrm_key, 16);
        const u8 zero[16] = {};
        if (!a.cbc_decrypt(head.data(), 0x40, zero)) return fail("couldn't decrypt the NPDRM layer");
    }
    {
        Aes a(erk, 32);
        if (!a.cbc_decrypt(head.data(), 0x40, riv)) return fail("couldn't decrypt its header");
    }
    // the padding after the key and IV is zero when the keys are right
    if (head[0x10] || head[0x30]) return fail("can't be read: the keys in ps3_keys.txt look wrong for it");
    {
        Aes a(head.data(), 16);
        if (!a.ctr(head.data() + 0x40, head.size() - 0x40, head.data() + 0x20)) return fail("couldn't decrypt its section list");
    }
    const u8* m = head.data() + 0x40;
    const size_t mn = head.size() - 0x40;
    if (mn < 0x20) return fail("is damaged (short header)");
    const unsigned count = be32(m + 0x0C), key_count = be32(m + 0x10);
    if (count > 4096 || key_count > 4096 || 0x20 + (u64)count * 0x30 + (u64)key_count * 16 > mn) return fail("can't be read: the keys in ps3_keys.txt look wrong for it");
    for (unsigned i = 0; i < count; i++) {
        const u8* s = m + 0x20 + (size_t)i * 0x30;
        Section x;
        x.offset = be64(s);
        x.size = be64(s + 8);
        x.type = be32(s + 0x10);
        x.program = be32(s + 0x14);
        x.encrypted = be32(s + 0x20);
        x.key_idx = be32(s + 0x24);
        x.iv_idx = be32(s + 0x28);
        x.compressed = be32(s + 0x2C);
        if (x.offset > f.size() || x.size > f.size() - x.offset) return fail("is damaged (a section lies outside the file)");
        if (x.encrypted == 3 && (x.key_idx >= key_count || x.iv_idx >= key_count)) return fail("is damaged (bad section keys)");
        out->sections.push_back(x);
    }
    const u8* k = m + 0x20 + (size_t)count * 0x30;
    out->keys.assign(k, k + (size_t)key_count * 16);
    out->file = &f;
    return true;
}

// The plain bytes of one section.
inline bool sce_section(const Sce& s, size_t i, Bytes* out, string* err) {
    const Section& x = s.sections[i];
    Bytes d(s.file->begin() + (size_t)x.offset, s.file->begin() + (size_t)(x.offset + x.size));
    if (x.encrypted == 3) {
        Aes a(&s.keys[(size_t)x.key_idx * 16], 16);
        if (!a.ctr(d.data(), d.size(), &s.keys[(size_t)x.iv_idx * 16])) {
            *err = "couldn't decrypt a section";
            return false;
        }
    }
    if (x.compressed == 2) {
        out->clear();
        if (!Inflater::zlib(d.data(), d.size(), out, (size_t)kMaxOutput)) {
            *err = "is damaged (a section won't unpack)";
            return false;
        }
    } else {
        *out = std::move(d);
    }
    return true;
}

// ---- SELF to ELF ---------------------------------------------------------------------------------
// Finds the game's licence key (klicensee), which the decrypted loader holds as text and hands to sceNpDrmIsAvailable.
// Its value isn't known here: a candidate is right when it opens `target`'s header and the padding comes out as zeros.
inline bool find_klic(const Bytes& loader_elf, const Bytes& target, const Keys& keys, std::set<string>* missing, u8* klic) {
    if (target.size() < 0x20) return false;
    const u64 info = (u64)be32(&target[0x0C]) + 0x20;
    if (info + 0x40 > target.size()) return false;
    const unsigned revision = be16(&target[8]);
    char erk_name[32], riv_name[32];
    snprintf(erk_name, sizeof(erk_name), "SELF_NPDRM_ERK_%02X", revision);
    snprintf(riv_name, sizeof(riv_name), "SELF_NPDRM_RIV_%02X", revision);
    const u8* erk = keys.get(erk_name, 32, missing);
    const u8* riv = keys.get(riv_name, 16, missing);
    const u8* klic_key = keys.get("NP_KLIC_KEY", 16, missing);
    if (!erk || !riv || !klic_key) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0) return false;
    BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
    Aes unwrap(klic_key, 16), outer(erk, 32);
    const u8* c = &target[(size_t)info];
    bool found = false;
    for (size_t o = 0; o + 32 <= loader_elf.size() && !found; o++) {
        // the loader holds it as text: 32 hex digits
        size_t digits = 0;
        while (digits < 32 && isxdigit(loader_elf[o + digits])) digits++;
        if (digits < 32) continue;
        u8 raw[16], k[16], b[32];
        for (int i = 0; i < 16; i++) {
            const char pair[3] = {(char)loader_elf[o + i * 2], (char)loader_elf[o + i * 2 + 1], 0};
            raw[i] = (u8)strtoul(pair, nullptr, 16);
        }
        memcpy(k, raw, 16);
        if (!unwrap.ecb_decrypt(k, 16)) break;
        // Only the first two blocks of the header are needed: the second holds the padding checked in sce_metadata.
        BCRYPT_KEY_HANDLE h = nullptr;
        if (BCryptGenerateSymmetricKey(alg, &h, nullptr, 0, k, 16, 0) < 0) break;
        ULONG got = 0;
        memcpy(b, c, 32);
        const bool ok = BCryptDecrypt(h, b, 32, nullptr, nullptr, 0, b, 32, &got, 0) >= 0;
        BCryptDestroyKey(h);
        if (!ok) break;
        for (int i = 0; i < 16; i++) b[16 + i] ^= c[i];  // the NPDRM layer's IV is zero, so block 0 needs no XOR
        u8 p[32];
        memcpy(p, b, 32);
        if (!outer.ecb_decrypt(p, 32)) break;
        bool zero = true;
        for (int i = 0; i < 16 && zero; i++) zero = (p[16 + i] ^ b[i]) == 0;
        if (zero) {
            memcpy(klic, raw, 16);
            found = true;
        }
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    return found;
}

// Rebuilds the ELF in the layout its own headers describe. `klic`, if given, is the game's licence key;
// without it only free-licence programs using the standard key open.
inline bool self_to_elf(const Bytes& f, const Keys& keys, std::set<string>* missing, Bytes* elf, string* err, const u8* klic = nullptr) {
    if (f.size() < 0x90 || memcmp(f.data(), "SCE\0", 4) || be16(&f[0x0A]) != 1) {
        *err = "isn't a SELF file";
        return false;
    }
    const u64 app = be64(&f[0x28]), elf_off = be64(&f[0x30]), ph_off = be64(&f[0x38]), sh_off = be64(&f[0x40]);
    if (app + 32 > f.size() || elf_off + 0x40 > f.size()) {
        *err = "is damaged (bad header)";
        return false;
    }
    const unsigned program_type = be32(&f[(size_t)app + 12]);
    const unsigned revision = be16(&f[8]);
    u8 npdrm_key[16];
    const u8* erk = nullptr;
    const u8* riv = nullptr;
    char erk_name[32], riv_name[32];
    const char* set = program_type == 8 ? "NPDRM" : program_type == 4 ? "APP" : nullptr;
    if (!set) {
        *err = "is a kind of program this doesn't read";
        return false;
    }
    snprintf(erk_name, sizeof(erk_name), "SELF_%s_ERK_%02X", set, revision);
    snprintf(riv_name, sizeof(riv_name), "SELF_%s_RIV_%02X", set, revision);
    erk = keys.get(erk_name, 32, missing);
    riv = keys.get(riv_name, 16, missing);
    if (program_type == 8) {
        const u8* klic_key = keys.get("NP_KLIC_KEY", 16, missing);
        const u8* klic_free = klic ? klic : keys.get("NP_KLIC_FREE", 16, missing);
        if (klic_key && klic_free) {
            // only free-licence programs can be read without a .rap: control info type 3, NPD licence 3
            const u64 ctrl = be64(&f[0x58]), ctrl_size = be64(&f[0x60]);
            bool is_free = false;
            for (u64 o = ctrl; ctrl + ctrl_size <= f.size() && o + 16 <= ctrl + ctrl_size;) {
                const unsigned t = be32(&f[(size_t)o]), size = be32(&f[(size_t)o + 4]);
                if (size < 16 || size > ctrl + ctrl_size - o) break;
                if (t == 3 && size >= 16 + 12 && be32(&f[(size_t)o + 16 + 8]) == 3) is_free = true;
                if (!be64(&f[(size_t)o + 8])) break;
                o += size;
            }
            if (!is_free && !klic) {
                *err = "needs a licence file, which this doesn't read";
                return false;
            }
            memcpy(npdrm_key, klic_free, 16);
            Aes a(klic_key, 16);
            if (!a.ecb_decrypt(npdrm_key, 16)) {
                *err = "couldn't decrypt the licence";
                return false;
            }
        }
    }
    if (missing && !missing->empty()) {
        *err = "needs more keys in ps3_keys.txt";
        return false;
    }
    Sce s;
    if (!sce_metadata(f, erk, riv, program_type == 8 ? npdrm_key : nullptr, &s, err)) return false;
    const u8* eh = &f[(size_t)elf_off];
    if (memcmp(eh, "\x7f""ELF", 4) || eh[4] != 2) {
        *err = "isn't a 64-bit program";
        return false;
    }
    const unsigned phnum = be16(eh + 0x38), shnum = be16(eh + 0x3C), phsize = be16(eh + 0x36), shsize = be16(eh + 0x3A);
    const u64 e_phoff = be64(eh + 0x20), e_shoff = be64(eh + 0x28);
    if (phsize != 56 || ph_off + (u64)phnum * 56 > f.size() || (shnum && sh_off && (shsize != 64 || sh_off + (u64)shnum * 64 > f.size()))) {
        *err = "is damaged (bad program headers)";
        return false;
    }
    u64 end = std::max<u64>(0x40, e_phoff + (u64)phnum * 56);
    if (sh_off && shnum) end = std::max(end, e_shoff + (u64)shnum * 64);
    for (unsigned i = 0; i < phnum; i++) {
        const u8* p = &f[(size_t)ph_off + (size_t)i * 56];
        const u64 off = be64(p + 8), filesz = be64(p + 32);
        if (off > kMaxOutput || filesz > kMaxOutput) {
            *err = "is damaged (bad program headers)";
            return false;
        }
        end = std::max(end, off + filesz);
    }
    if (end > kMaxOutput) {
        *err = "is too large to be this program";
        return false;
    }
    elf->assign((size_t)end, 0);
    memcpy(elf->data(), eh, 0x40);
    memcpy(elf->data() + (size_t)e_phoff, &f[(size_t)ph_off], (size_t)phnum * 56);
    if (sh_off && shnum) memcpy(elf->data() + (size_t)e_shoff, &f[(size_t)sh_off], (size_t)shnum * 64);
    for (size_t i = 0; i < s.sections.size(); i++) {
        const Section& x = s.sections[i];
        if (x.type != 2) continue;
        if (x.program >= phnum) {
            *err = "is damaged (bad section)";
            return false;
        }
        const u8* p = &f[(size_t)ph_off + (size_t)x.program * 56];
        const u64 off = be64(p + 8), filesz = be64(p + 32);
        Bytes d;
        if (!sce_section(s, i, &d, err)) return false;
        if (d.size() != filesz) {
            *err = "is damaged (a section is the wrong size)";
            return false;
        }
        if (!d.empty()) memcpy(elf->data() + (size_t)off, d.data(), d.size());
    }
    return true;
}

// ---- reading the PUP -----------------------------------------------------------------------------
inline bool read_file(const wstring& path, Bytes* out, u64 limit) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER len{};
    bool ok = GetFileSizeEx(h, &len) && (u64)len.QuadPart <= limit;
    if (ok) {
        out->resize((size_t)len.QuadPart);
        size_t pos = 0;
        while (pos < out->size()) {
            DWORD got = 0;
            if (!ReadFile(h, out->data() + pos, (DWORD)std::min<size_t>(out->size() - pos, 1u << 24), &got, nullptr) || !got) {
                ok = false;
                break;
            }
            pos += got;
        }
    }
    CloseHandle(h);
    return ok;
}
// Calls `fn(name, data, size)` for each regular file in a tar held in memory, until it returns false.
inline void tar_files(const u8* d, size_t n, const std::function<bool(const string&, const u8*, size_t)>& fn) {
    for (size_t o = 0; o + 512 <= n;) {
        const u8* h = d + o;
        if (!h[0]) break;
        string name((const char*)h, strnlen((const char*)h, 100));
        if (!memcmp(h + 257, "ustar", 5) && h[345]) name = string((const char*)h + 345, strnlen((const char*)h + 345, 155)) + "/" + name;
        u64 size = 0;
        for (int i = 0; i < 12 && h[124 + i] >= '0' && h[124 + i] <= '7'; i++) size = size * 8 + (h[124 + i] - '0');
        const char type = (char)h[156];
        if (size > n - o - 512) break;
        if ((type == '0' || !type) && !fn(name, h + 512, (size_t)size)) return;
        o += 512 + (size_t)((size + 511) & ~511ull);
    }
}
// Finds files by the end of their path inside the firmware's dev_flash packages. `wanted` maps a path ending to its bytes.
inline bool pup_extract(const wstring& pup_path, const Keys& keys, std::set<string>* missing, std::map<string, Bytes>* wanted, string* version, string* err) {
    Bytes pup;
    if (!read_file(pup_path, &pup, 1ull << 31)) {
        *err = "can't be opened";
        return false;
    }
    if (pup.size() < 0x30 || memcmp(pup.data(), "SCEUF\0\0\0", 8)) {
        *err = "isn't a PS3 firmware file";
        return false;
    }
    const u64 count = be64(&pup[0x18]);
    const u8* update = nullptr;
    size_t update_size = 0;
    for (u64 i = 0; i < count && 0x30 + (i + 1) * 0x20 <= pup.size(); i++) {
        const u8* e = &pup[0x30 + (size_t)i * 0x20];
        const u64 id = be64(e), off = be64(e + 8), len = be64(e + 16);
        if (off > pup.size() || len > pup.size() - off) {
            *err = "is damaged (an entry lies outside the file)";
            return false;
        }
        if (id == 0x300) update = &pup[(size_t)off], update_size = (size_t)len;
        if (id == 0x100 && version) *version = string((const char*)&pup[(size_t)off], (size_t)std::min<u64>(len, 16)).c_str();
    }
    if (!update) {
        *err = "has no update files in it";
        return false;
    }
    const u8* erk = keys.get("SCEPKG_ERK", 32, missing);
    const u8* riv = keys.get("SCEPKG_RIV", 16, missing);
    if (!erk || !riv) {
        *err = "needs more keys in ps3_keys.txt";
        return false;
    }
    size_t found = 0;
    string failure;
    tar_files(update, update_size, [&](const string& name, const u8* d, size_t n) {
        if (name.find("dev_flash_") == string::npos) return true;
        Bytes pkgfile(d, d + n);
        Sce s;
        string e;
        if (!sce_metadata(pkgfile, erk, riv, nullptr, &s, &e)) {
            failure = e;
            return false;
        }
        for (size_t i = 0; i < s.sections.size(); i++) {
            Bytes part;
            if (!sce_section(s, i, &part, &e)) {
                failure = e;
                return false;
            }
            if (part.size() < 512 || memcmp(part.data() + 257, "ustar", 5)) continue;
            tar_files(part.data(), part.size(), [&](const string& inner, const u8* id, size_t in) {
                for (auto& w : *wanted)
                    if (w.second.empty() && inner.size() >= w.first.size() && !inner.compare(inner.size() - w.first.size(), w.first.size(), w.first)) {
                        w.second.assign(id, id + in);
                        found++;
                    }
                return found < wanted->size();
            });
        }
        return found < wanted->size();
    });
    if (!failure.empty()) {
        *err = failure;
        return false;
    }
    if (found < wanted->size()) {
        *err = "doesn't hold the modules this build needs";
        return false;
    }
    return true;
}

// ---- firmware module to the build's image (recomp/prx.py, without its .json) ----------------------
inline bool prx_to_image(const Bytes& d, unsigned base, Bytes* img, string* err) {
    auto bad = [&](const char* why) {
        *err = why;
        return false;
    };
    if (d.size() < 0x40 || memcmp(d.data(), "\x7f""ELF", 4) || d[4] != 2 || d[5] != 2) return bad("isn't a 64-bit program");
    const u64 phoff = be64(&d[0x20]);
    const unsigned phnum = be16(&d[0x38]);
    if (phoff + (u64)phnum * 56 > d.size()) return bad("is damaged (bad program headers)");
    struct Ph {
        unsigned type;
        u64 off, va, filesz, memsz;
    };
    vector<Ph> phs, loads;
    u64 end = 0;
    for (unsigned i = 0; i < phnum; i++) {
        const u8* p = &d[(size_t)phoff + (size_t)i * 56];
        Ph x{be32(p), be64(p + 8), be64(p + 16), be64(p + 32), be64(p + 40)};
        if (x.off > d.size() || x.filesz > d.size() - x.off) return bad("is damaged (a segment lies outside the file)");
        phs.push_back(x);
        if (x.type == 1) {
            if (x.va > (1u << 28) || x.memsz > (1u << 28) || x.filesz > x.memsz) return bad("is damaged (bad segment)");
            loads.push_back(x);
            end = std::max(end, x.va + x.memsz);
        }
    }
    const size_t size = (size_t)((end + 0xFFFF) & ~0xFFFFull);
    img->assign(size, 0);
    for (const Ph& p : loads)
        if (p.filesz) memcpy(img->data() + (size_t)p.va, &d[(size_t)p.off], (size_t)p.filesz);
    auto put16 = [&](u64 a, unsigned v) { (*img)[(size_t)a] = (u8)(v >> 8), (*img)[(size_t)a + 1] = (u8)v; };
    auto put32 = [&](u64 a, unsigned v) { put16(a, v >> 16), put16(a + 2, v & 0xFFFF); };
    auto get32 = [&](u64 a) { return be32(&(*img)[(size_t)a]); };
    for (const Ph& p : phs) {
        if (p.type != 0x700000A4) continue;
        for (u64 o = p.off; o + 24 <= p.off + p.filesz; o += 24) {
            const u8* r = &d[(size_t)o];
            const u64 off = be64(r), ptr = be64(r + 16);
            const unsigned iv = r[10], ia = r[11], type = be32(r + 12);
            if (ia >= loads.size() || (iv != 0xFF && iv >= loads.size())) return bad("is damaged (bad relocation)");
            const u64 at = loads[ia].va + off;  // inside the image
            const u64 addr = base + at;
            const u64 data = iv != 0xFF ? base + loads[iv].va + ptr : ptr;
            if (at + 8 > size) return bad("is damaged (bad relocation)");
            switch (type) {
            case 0: break;
            case 1: put32(at, (unsigned)data); break;                                                  // ADDR32
            case 4: put16(at, (unsigned)data & 0xFFFF); break;                                         // ADDR16_LO
            case 5: put16(at, (unsigned)(data >> 16) & 0xFFFF); break;                                 // ADDR16_HI
            case 6: put16(at, (unsigned)((data >> 16) + ((data & 0x8000) ? 1 : 0)) & 0xFFFF); break;   // ADDR16_HA
            case 57: put16(at, (be16(&(*img)[(size_t)at]) & 3) | ((unsigned)data & 0xFFFC)); break;    // ADDR16_LO_DS
            case 10: put32(at, (get32(at) & 0xFC000003) | ((unsigned)(data - addr) & 0x03FFFFFC)); break;  // REL24
            case 11: put32(at, (get32(at) & 0xFFFF0003) | ((unsigned)(data - addr) & 0xFFFC)); break;      // REL14
            case 26: put32(at, (unsigned)(data - addr)); break;                                        // REL32
            case 38:                                                                                   // ADDR64
            case 44: {                                                                                 // REL64
                const u64 v = type == 38 ? data : data - addr;
                put32(at, (unsigned)(v >> 32));
                put32(at + 4, (unsigned)v);
                break;
            }
            default: return bad("has a relocation this doesn't know");
            }
        }
    }
    return true;
}

}  // namespace self
