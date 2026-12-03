// Does what GT6 does on its first boot after updates ("Installing... please wait"), so Play goes straight into the game:
// merges the update folders USRDIR\TPPS-01.07 .. TPPS-01.22 into USRDIR\PDIPFS, on several threads.
//
// What the game does, found in its own code (generated\ppu: the PDIPFSPatchInstaller around f_00ab5ed0) and in a log of
// every file it touched while installing:
//  - each TPPS folder's PDIPFS\UPDATENODEINFO lists the files of that update, one line each:
//      <node> <plain size> <kind> <base node> <md5> <compressed> <stored size> [<stored size>]
//    kind 0: a whole new file, moved as it is into PDIPFS. kind 2: a bsdiff patch (BSDIFF40, bzip2 blocks) against the
//    base node's contents; the result is deflated again when <compressed> is 1, then encrypted for the new node.
//  - PDIPFS files are named after their node number (node_path, from f_00ac53d4) and encrypted with a keystream seeded
//    by that number (crypt, from f_00ac5198). Compressed files start with C5 EE F7 FF, the negated plain size
//    (both little-endian), then raw deflate.
//  - a base node that is not in PDIPFS is read from the disc's GT.VOL (see Volume).
//  - the folders are done oldest first, then the game moves the new K/4D and table in and empties the TPPS folders.
// The md5 in UPDATENODEINFO is of the plain contents (kind 2) or of the stored file (kind 0), so every result is checked.
//
// The keystream's material is found in the player's own decrypted game program (the launcher's game_files) by trial:
// no key is in this source. Needs gt6_deflate.inc and self_decrypt.inc (inflate), <windows.h>, <bcrypt.h>.

namespace tpps {

using std::string;
using std::vector;
using std::wstring;
typedef unsigned char u8;
typedef unsigned u32;
typedef unsigned long long u64;
typedef vector<u8> Bytes;

inline u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
inline u32 le32(const u8* p) { return (u32)p[3] << 24 | (u32)p[2] << 16 | (u32)p[1] << 8 | p[0]; }

// ---- node numbers to file names (f_00ac53d4, f_00ac4cc4, f_00ac52e0) ----------------------------------------------
inline u32 path_mix(u32 x, int rounds, u32 v) {
    const u32 bit = rounds >= 32 ? 0 : 1u << rounds;
    for (int i = 0; i < rounds; i++) {
        v <<= 1;
        if (v & bit) v ^= x;
    }
    return v;
}
// "K/4D", "5T/QN", "9/DL/BF"... relative to PDIPFS, with / separators
inline string node_path(u32 n) {
    static const char cs[] = "K59W4S6H7DOVJPERUQMT8BAIC2YLG30Z1FNX";
    char lead;
    u32 v;
    int digits;
    if (n < 0x400) lead = 'K', v = path_mix(0x499, 10, n), digits = 2;
    else if (n - 0x400 < 0x8000) lead = '5', v = path_mix(0x8891, 15, n - 0x400), digits = 3;
    else if (n - 0x8400 < 0x100000) lead = '9', v = path_mix(0x111889, 20, n - 0x8400), digits = 4;
    else if (n - 0x108400 < 0x2000000) lead = 'W', v = path_mix(0x2242211, 25, n - 0x108400), digits = 5;
    else if ((int)(n - 0x2108400) >= 0) lead = '4', v = path_mix(0x88891111, 31, n - 0x2108400), digits = 6;
    else return "";
    char d[8];
    for (int i = 0; i < digits; i++) d[i] = cs[v % 36], v /= 36;
    string s(1, lead);
    int i = digits;
    if (digits & 1) s += d[--i];
    while (i > 0) s += '/', s += d[i - 1], s += d[i - 2], i -= 2;
    return s;
}

// ---- the keystream (f_00ac5198 with f_00ac5144, f_00ac511c, f_00ae58e0, f_00ae5954) ---------------------------------
struct Key {
    u32 magic_crc = 0, words[4] = {};
    bool ok = false;
};
inline u32 key_step(u32 v, u32 k) {
    for (int i = 0; i < 32; i++) {
        const bool top = v & 0x80000000u;
        v <<= 1;
        if (top) v ^= k;
    }
    return v;
}
// XORs the keystream for `seed` over d[0..n), the stream starting at byte `pos` of the file
inline void crypt(const Key& k, u32 seed, u8* d, size_t n, u64 pos = 0) {
    u32 a = ~key_step(k.magic_crc ^ seed, k.words[0]), b = ~key_step(a, k.words[1]), c = ~key_step(b, k.words[2]),
        e = ~key_step(c, k.words[3]);
    a &= 0x1ffff, b &= 0x7ffff, c &= 0x7fffff, e &= 0x1fffffff;
    // each register turns right by 8 bits per byte, so a start part way in is a rotation by 8 * pos
    auto rot = [](u32 x, unsigned width, u64 bytes) {
        const unsigned r = (unsigned)((bytes * 8) % width);
        return r ? ((x >> r) | (x << (width - r))) & ((1u << width) - 1) : x;
    };
    if (pos) a = rot(a, 17, pos), b = rot(b, 19, pos), c = rot(c, 23, pos), e = rot(e, 29, pos);
    for (size_t i = 0; i < n; i++) {
        d[i] ^= (u8)(a ^ b ^ c ^ e);
        a = (a >> 8) | ((a << 9) & 0x1fe00);
        b = (b >> 8) | ((b << 11) & 0x7f800);
        c = (c >> 8) | ((c << 15) & 0x7f8000);
        e = (e >> 8) | ((e << 21) & 0x1fe00000);
    }
}

// The game keeps a pair of words {magic string, four key words} in its data. Every such pair in the ELF is tried on a
// header (K/4D or GT.VOL's first 160 bytes, seed 1) until one gives the volume magic 0x5B745162 (checked by f_00ac46ac).
inline Key find_key(const Bytes& elf, const u8* header4) {
    Key k;
    if (elf.size() < 64 || memcmp(elf.data(), "\x7f" "ELF", 4) || elf[4] != 2) return k;
    struct Seg { u32 va, off, sz; };
    vector<Seg> segs;
    const u64 phoff = (u64)be32(&elf[0x20]) << 32 | be32(&elf[0x24]);
    const unsigned phnum = elf[0x38] << 8 | elf[0x39];
    for (unsigned i = 0; i < phnum; i++) {
        if (phoff + (u64)(i + 1) * 56 > elf.size()) return k;
        const u8* ph = &elf[(size_t)(phoff + i * 56)];
        const u32 off = be32(ph + 12), va = be32(ph + 20), sz = be32(ph + 36);
        if (be32(ph) == 1 && off <= elf.size() && sz <= elf.size() - off) segs.push_back({va, off, sz});
    }
    auto at = [&](u32 va, u32 n) -> const u8* {
        for (auto& s : segs)
            if (va >= s.va && va - s.va <= s.sz && n <= s.sz - (va - s.va)) return &elf[s.off + (va - s.va)];
        return nullptr;
    };
    u32 tab[256];  // the CRC table the game uses (MSB first, polynomial 04C11DB7)
    for (u32 i = 0; i < 256; i++) {
        u32 c = i << 24;
        for (int j = 0; j < 8; j++) c = c & 0x80000000u ? (c << 1) ^ 0x04c11db7u : c << 1;
        tab[i] = c;
    }
    for (auto& s : segs)
        for (u32 o = 0; o + 8 <= s.sz; o += 4) {
            const u8* m = at(be32(&elf[s.off + o]), 1);
            const u8* kw = at(be32(&elf[s.off + o + 4]), 16);
            if (!m || !kw) continue;
            size_t len = 0;
            while (len < 64 && at(be32(&elf[s.off + o]) + (u32)len, 1) && m[len] >= 0x20 && m[len] < 0x7f) len++;
            if (len < 4 || len >= 64 || !at(be32(&elf[s.off + o]) + (u32)len, 1) || m[len]) continue;
            Key t;
            u32 crc = 0;
            for (size_t i = 0; i < len; i++) crc = (crc << 8) ^ tab[(m[i] ^ (crc >> 24)) & 0xff];
            t.magic_crc = ~crc;
            for (int i = 0; i < 4; i++) t.words[i] = be32(kw + i * 4);
            u8 h[4];
            memcpy(h, header4, 4);
            crypt(t, 1, h, 4);
            if (be32(h) == 0x5B745162) {
                t.ok = true;
                return t;
            }
        }
    return k;
}

// ---- stored files: compressed or not ---------------------------------------------------------------------------------
const u32 kZipMagic = 0xFFF7EEC5;  // as a little-endian word: C5 EE F7 FF
// Stored (already decrypted) bytes to plain contents. False if a compressed file does not unpack to its size.
inline bool unpack(const Bytes& stored, Bytes* plain, size_t max_plain = (size_t)1 << 31) {
    plain->clear();
    if (stored.size() >= 8 && le32(stored.data()) == kZipMagic) {
        const u32 size = 0u - le32(stored.data() + 4);
        if (size > max_plain) return false;
        return self::Inflater::raw(stored.data() + 8, stored.size() - 8, plain, size) && plain->size() == size;
    }
    *plain = stored;
    return true;
}
// Plain contents to the game's compressed form (before encryption)
inline void pack(const u8* plain, size_t n, Bytes* out) {
    out->clear();
    out->reserve(n / 2 + 64);
    const u32 neg = 0u - (u32)n;
    const u8 head[8] = {0xC5, 0xEE, 0xF7, 0xFF, (u8)neg, (u8)(neg >> 8), (u8)(neg >> 16), (u8)(neg >> 24)};
    out->insert(out->end(), head, head + 8);
    gtz::Deflater::compress(plain, n, *out);
}

inline string md5_hex(const u8* d, size_t n) {
    static BCRYPT_ALG_HANDLE alg = [] {
        BCRYPT_ALG_HANDLE a = nullptr;
        BCryptOpenAlgorithmProvider(&a, BCRYPT_MD5_ALGORITHM, nullptr, 0);
        return a;
    }();
    BCRYPT_HASH_HANDLE h = nullptr;
    u8 o[16] = {};
    if (alg && BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) == 0) {
        while (n) {
            const ULONG k = (ULONG)std::min<size_t>(n, 1u << 30);
            BCryptHashData(h, (PUCHAR)d, k, 0);
            d += k, n -= k;
        }
        BCryptFinishHash(h, o, 16, 0);
        BCryptDestroyHash(h);
    }
    char s[33];
    for (int i = 0; i < 16; i++) snprintf(s + i * 2, 3, "%02x", o[i]);
    return s;
}

// ---- files ----------------------------------------------------------------------------------------------------------
inline wstring wpath(const string& rel) {  // "9/DL/BF" -> L"9\\DL\\BF"
    wstring w(rel.begin(), rel.end());
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    return w;
}
inline bool read_all(const wstring& path, Bytes* out) {
    out->clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(h, &sz) && sz.QuadPart < (1ll << 31);
    if (ok) {
        out->resize((size_t)sz.QuadPart);
        size_t done = 0;
        while (ok && done < out->size()) {
            DWORD got = 0;
            ok = ReadFile(h, out->data() + done, (DWORD)std::min<size_t>(out->size() - done, 1u << 26), &got, nullptr) && got;
            done += got;
        }
    }
    CloseHandle(h);
    return ok;
}
inline bool write_all(const wstring& path, const u8* d, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    while (ok && n) {
        DWORD put = 0;
        ok = WriteFile(h, d, (DWORD)std::min<size_t>(n, 1u << 26), &put, nullptr) && put;
        d += put, n -= put;
    }
    ok = CloseHandle(h) && ok;
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}
inline bool exists(const wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
inline void make_parent_dirs(const wstring& file) {
    const size_t s = file.find_last_of(L'\\');
    if (s == wstring::npos) return;
    const wstring dir = file.substr(0, s);
    if (exists(dir)) return;
    make_parent_dirs(dir);
    CreateDirectoryW(dir.c_str(), nullptr);
}
// The game's own step: delete the old file, then rename the new one onto its name (same drive, so nothing is copied)
inline bool replace_with(const wstring& from, const wstring& to) {
    make_parent_dirs(to);
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}
// Removes empty folders under `dir`, then `dir` itself if it ends up empty. Only ever removes empty folders.
inline void remove_empty_dirs(const wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            remove_empty_dirs(dir + L"\\" + fd.cFileName);
        } while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryW(dir.c_str());
}

// ---- the disc's GT.VOL ----------------------------------------------------------------------------------------------
// Read from the disc image (ISO 9660; a file this big is stored as several extents) or an extracted disc folder.
class Disc {
public:
    ~Disc() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    // `disc`: the .iso, the extracted folder, or that folder's PS3_DISC.SFB
    bool open(wstring disc) {
        const DWORD a = GetFileAttributesW(disc.c_str());
        if (a == INVALID_FILE_ATTRIBUTES) return false;
        if (!(a & FILE_ATTRIBUTE_DIRECTORY) && disc.size() > 12 && !_wcsicmp(disc.c_str() + disc.size() - 12, L"PS3_DISC.SFB"))
            disc = disc.substr(0, disc.size() - 13);
        if (GetFileAttributesW(disc.c_str()) & FILE_ATTRIBUTE_DIRECTORY) {
            h_ = CreateFileW((disc + L"\\PS3_GAME\\USRDIR\\GT.VOL").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER sz{};
            if (h_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(h_, &sz)) return false;
            ext_.push_back({0, (u64)sz.QuadPart});
            return true;
        }
        h_ = CreateFileW(disc.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) return false;
        u8 pvd[2048];
        if (!raw(16 * 2048, pvd, 2048) || memcmp(pvd + 1, "CD001", 5)) return false;
        u32 lba = le32(pvd + 156 + 2), size = le32(pvd + 156 + 10);
        for (const char* part : {"PS3_GAME", "USRDIR", "GT.VOL"})
            if (!find(&lba, &size, part, !strcmp(part, "GT.VOL"))) return false;
        return !ext_.empty();
    }
    u64 size() const {
        u64 s = 0;
        for (auto& e : ext_) s += e.second;
        return s;
    }
    bool read(u64 off, u8* buf, size_t n) const {
        u64 base = 0;
        for (auto& e : ext_) {
            if (!n) break;
            if (off < base + e.second) {
                const u64 k = std::min<u64>(n, base + e.second - off);
                if (!raw(e.first + (off - base), buf, (size_t)k)) return false;
                buf += k, off += k, n -= (size_t)k;
            }
            base += e.second;
        }
        return n == 0;
    }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    vector<std::pair<u64, u64>> ext_;  // (byte offset in the image, length)
    bool raw(u64 off, u8* buf, size_t n) const {
        while (n) {
            OVERLAPPED ov{};
            ov.Offset = (DWORD)off, ov.OffsetHigh = (DWORD)(off >> 32);
            DWORD got = 0;
            if (!ReadFile(h_, buf, (DWORD)std::min<size_t>(n, 1u << 26), &got, &ov) || !got) return false;
            buf += got, off += got, n -= got;
        }
        return true;
    }
    // Looks `name` up in the directory at lba/size. For the file, collects every extent (flag 0x80: more follow).
    bool find(u32* lba, u32* size, const char* name, bool file) {
        Bytes d(*size);
        if (!raw((u64)*lba * 2048, d.data(), d.size())) return false;
        bool found = false;
        for (size_t i = 0; i + 33 < d.size();) {
            const u8 len = d[i];
            if (!len) {
                i = (i / 2048 + 1) * 2048;
                continue;
            }
            if (i + len > d.size()) break;
            const u8 flags = d[i + 25], nl = d[i + 32];
            string n((const char*)&d[i + 33], std::min<size_t>(nl, len - 33));
            const size_t semi = n.find(';');
            if (semi != string::npos) n.resize(semi);
            if (!_stricmp(n.c_str(), name)) {
                const u32 l = le32(&d[i + 2]), s = le32(&d[i + 10]);
                if (!file) {
                    *lba = l, *size = s;
                    return (flags & 2) != 0;
                }
                ext_.push_back({(u64)l * 2048, s});
                found = true;
                if (!(flags & 0x80)) return true;
            } else if (found) {
                return true;
            }
            i += len;
        }
        return found;
    }
};

// The volume: header (160 bytes, seed 1; words after the first are each XORed with a CRC of the word before, as
// f_00ac5a70 / f_00ac59a0 / f_00ae5908 undo it), then its table of contents as node <header word 1> at byte 0x800, then
// the nodes, each at a sector (0x800 bytes) counted from the first sector after the table (checked by every read: a
// compressed node must start with the zip header and its plain size). The table's node list is read as f_00ac49ac /
// f_00ac5f60 read it: at the table's word 3, a page count, then pages of entries {flags, node, stored size, plain size
// (present when flags & 1), sector}, each value in the game's variable-length form (f_00ac4cfc), the entries' places in a
// page given as 12-bit numbers (f_00ac4d68).
class Volume {
public:
    struct Node { u32 stored = 0, plain = 0, sector = 0; bool zipped = false; };
    bool open(const wstring& disc, const Key& key, string* err) {
        if (!disc_.open(disc)) return *err = "the disc's GT.VOL can't be read", false;
        u8 h[0xa0];
        if (!disc_.read(0, h, sizeof h)) return *err = "GT.VOL can't be read", false;
        crypt(key, 1, h, sizeof h);
        u32 w[40];
        for (int i = 0; i < 40; i++) w[i] = be32(h + i * 4);
        if (w[0] != 0x5B745162) return *err = "GT.VOL isn't the volume this game reads", false;
        u32 prev = w[0];
        for (int i = 1; i < 40; i++) {
            const u32 old = w[i];
            w[i] ^= crc4(prev);
            prev = old;
        }
        const u32 toc_node = w[1], toc_stored = w[2], toc_plain = w[3];
        Bytes st(toc_stored), toc;
        if (toc_stored > (64u << 20) || !disc_.read(0x800, st.data(), st.size())) return *err = "GT.VOL's table can't be read", false;
        crypt(key, toc_node, st.data(), st.size());
        if (!unpack(st, &toc, (size_t)toc_plain) || toc.size() < 16 || be32(toc.data()) != 0x5B74516E)
            return *err = "GT.VOL's table doesn't unpack", false;
        data_ = 0x800 + ((u64)toc_stored + 0x7ff) / 0x800 * 0x800;
        key_ = key;
        return parse(toc) || (*err = "GT.VOL's table isn't laid out as expected", false);
    }
    bool has(u32 node) const { return nodes_.count(node) != 0; }
    // the node's plain contents
    bool read(u32 node, Bytes* plain, string* err) const {
        auto it = nodes_.find(node);
        if (it == nodes_.end()) return *err = "node " + std::to_string(node) + " isn't on the disc", false;
        const Node& n = it->second;
        Bytes st(n.stored);
        if (!disc_.read(data_ + (u64)n.sector * 0x800, st.data(), st.size())) return *err = "GT.VOL can't be read", false;
        crypt(key_, node, st.data(), st.size());
        if (!unpack(st, plain, n.plain) || plain->size() != n.plain)
            return *err = "node " + std::to_string(node) + " on the disc doesn't unpack", false;
        return true;
    }
    size_t count() const { return nodes_.size(); }

private:
    Disc disc_;
    Key key_;
    u64 data_ = 0;
    std::unordered_map<u32, Node> nodes_;
    static u32 crc4(u32 x) {  // f_00ae5908: CRC (MSB first, 04C11DB7) of the word's 4 bytes, inverted
        u32 c = 0;
        for (int i = 0; i < 4; i++, x <<= 8) {
            c ^= x & 0xff000000u;
            for (int j = 0; j < 8; j++) c = c & 0x80000000u ? (c << 1) ^ 0x04c11db7u : c << 1;
        }
        return ~c;
    }
    bool parse(const Bytes& t) {
        const size_t tree = be32(&t[12]);
        if (tree + 6 > t.size()) return false;
        const u8* end = t.data() + t.size();
        auto varint = [&](const u8*& p, u32* v) {  // f_00ac4cfc
            if (p >= end) return false;
            *v = *p++;
            if (*v & 0x80) {
                u32 mask = 0x80;
                do {
                    if (p >= end || mask > 0x10000000u) return false;  // at most 5 bytes
                    *v = ((*v - mask) << 8) + *p++;
                    mask <<= 7;
                } while (*v & mask);
            }
            return true;
        };
        auto idx = [&](const u8* page, u32 i, u32* v) {  // f_00ac4d68
            const u8* q = page + ((i * 12) >> 3);
            if (q + 2 > end) return false;
            *v = (u32)(q[0] << 8 | q[1]);
            if (!(i & 1)) *v >>= 4;
            *v &= 0xfff;
            return true;
        };
        const unsigned pages = t[tree + 4] << 8 | t[tree + 5];
        const u8* page = t.data() + tree + 6;
        for (unsigned pg = 0; pg < pages; pg++) {
            u32 n, next;
            if (!idx(page, 0, &n)) return false;
            n &= 0x7ff;
            for (u32 i = 1; i <= n; i++) {
                u32 at, flags, node;
                Node e;
                if (!idx(page, i, &at) || page + at >= end) return false;
                const u8* p = page + at;
                flags = *p++;
                if (!varint(p, &node) || !varint(p, &e.stored)) return false;
                e.plain = e.stored;
                if ((flags & 1) && !varint(p, &e.plain)) return false;
                if (!varint(p, &e.sector)) return false;
                e.zipped = flags & 1;
                nodes_[node] = e;
            }
            if (!idx(page, n + 1, &next) || !next) return false;
            page += next;
        }
        return !nodes_.empty();
    }
};

// The decrypted game program straight from the update's EMAIN.SELF (TPPS-01.22's, or the one the game moved up), the
// way the launcher's Setup makes it: EBOOT.BIN opens with the standard key and holds the licence key that opens it.
inline bool program_from_self(const wstring& usrdir, const wstring& keys_path, size_t self_size, Bytes* elf) {
    self::Keys keys(keys_path);
    std::set<string> missing;
    string err;
    self::Bytes in, loader, loader_elf;
    bool have = false;
    for (const wchar_t* rel : {L"\\TPPS-01.22\\EMAIN.SELF", L"\\EMAIN.SELF"})
        if (!have && self::read_file(usrdir + rel, &in, 1ull << 30) && in.size() == self_size) have = true;
    if (!have || !self::read_file(usrdir + L"\\EBOOT.BIN", &loader, 1ull << 28)) return false;
    u8 klic[16] = {};
    return self::self_to_elf(loader, keys, &missing, &loader_elf, &err) && self::find_klic(loader_elf, in, keys, &missing, klic) &&
           self::self_to_elf(in, keys, &missing, elf, &err, klic);
}

// The keystream material, from the game program (decrypted ELF) and the disc's GT.VOL header
inline Key key_for(const Bytes& elf, const wstring& disc) {
    Disc d;
    u8 h[4];
    if (!d.open(disc) || !d.read(0, h, 4)) return Key();
    return find_key(elf, h);
}

// ---- the install ----------------------------------------------------------------------------------------------------
struct Entry {
    u32 node = 0, plain = 0, kind = 0, base = 0, zipped = 0, stored = 0;
    string md5;
};
struct Update {
    wstring dir;  // ...\USRDIR\TPPS-01.07
    int version = 0;
    vector<Entry> entries;
};
// The update folders waiting to go in, oldest first (each has PDIPFS\UPDATENODEINFO)
// Whether a folder holds any file, in it or below (an older runtime left TPPS-x\PDIPFS\K folders empty: nothing to do).
inline bool holds_files(const wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return false;
    bool any = false;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        any = !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && holds_files(dir + L"\\" + fd.cFileName));
    } while (!any && FindNextFileW(f, &fd));
    FindClose(f);
    return any;
}
inline vector<Update> pending(const wstring& usrdir) {
    vector<Update> out;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((usrdir + L"\\TPPS-*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        int a = 0, b = 0;
        if (swscanf(fd.cFileName, L"TPPS-%d.%d", &a, &b) != 2) continue;
        if (!holds_files(usrdir + L"\\" + fd.cFileName) && !exists(usrdir + L"\\UPDATING")) continue;  // (UPDATING: stopped in the last phase)
        Update u;
        u.dir = usrdir + L"\\" + fd.cFileName;
        u.version = a * 100 + b;
        out.push_back(u);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    std::sort(out.begin(), out.end(), [](const Update& x, const Update& y) { return x.version < y.version; });
    return out;
}
inline bool read_entries(Update* u, string* err) {
    Bytes t;
    if (!read_all(u->dir + L"\\PDIPFS\\UPDATENODEINFO", &t)) return true;  // already cleared out
    t.push_back(0);
    const char* p = (const char*)t.data();
    while (*p) {
        const char* e = strchr(p, '\n');
        string line(p, e ? e - p : strlen(p));
        p = e ? e + 1 : p + line.size();
        Entry x;
        char md5[64];
        if (line.find_first_not_of(" \t\r") == string::npos) continue;
        if (sscanf(line.c_str(), "%u %u %u %u %63s %u %u", &x.node, &x.plain, &x.kind, &x.base, md5, &x.zipped, &x.stored) != 7 ||
            (x.kind != 0 && x.kind != 2))
            return *err = "an UPDATENODEINFO line isn't understood: " + line, false;
        x.md5 = md5;
        u->entries.push_back(x);
    }
    return true;
}

struct Stats {
    std::atomic<u64> bytes{0};          // plain bytes made
    std::atomic<int> moved{0}, patched{0}, from_disc{0}, skipped{0};
};

// Merges every TPPS folder in <usrdir> into PDIPFS the way the game does, then clears the folders out. `threads` workers
// make the patched files; `progress` (if set) gets done/total in plain bytes of patched files. Safe to stop and run
// again: an entry whose file is gone from the update folder is already in.
inline bool install(const wstring& usrdir, const wstring& disc, const Key& key, int threads, std::atomic<u64>* done,
                    std::atomic<u64>* total, const std::atomic<bool>* cancel, Stats* st, string* err) {
    vector<Update> ups = pending(usrdir);
    if (ups.empty()) return true;
    u64 all = 0;
    for (auto& u : ups) {
        if (!read_entries(&u, err)) return false;
        for (auto& e : u.entries)
            if (e.kind == 2 && exists(u.dir + L"\\PDIPFS\\" + wpath(node_path(e.node)))) all += e.plain;
    }
    if (total) *total = all;
    const wstring pdipfs = usrdir + L"\\PDIPFS\\";
    Volume vol;
    bool vol_tried = false, vol_ok = false;
    std::mutex vol_mu, err_mu;
    string first_err;
    auto fail = [&](const string& e) {
        std::lock_guard<std::mutex> g(err_mu);
        if (first_err.empty()) first_err = e;
    };
    auto failed = [&] {
        std::lock_guard<std::mutex> g(err_mu);
        return !first_err.empty();
    };
    auto stopped = [&] { return (cancel && *cancel) || failed(); };
    if (threads < 1) threads = 1;

    for (Update& u : ups) {
        const wstring src = u.dir + L"\\PDIPFS\\";
        // whole files first (the game interleaves them with the patches; none of an update's patches use a file the
        // same update brings, so the order inside an update doesn't change the result)
        vector<const Entry*> work;
        for (const Entry& e : u.entries) {
            const wstring rel = wpath(node_path(e.node));
            if (!exists(src + rel)) {
                st->skipped++;
                continue;
            }
            if (e.kind == 0) {
                if (!replace_with(src + rel, pdipfs + rel)) return *err = "can't move " + node_path(e.node) + " into PDIPFS", false;
                st->moved++;
            } else {
                work.push_back(&e);
            }
        }
        std::sort(work.begin(), work.end(), [](const Entry* a, const Entry* b) { return a->plain > b->plain; });
        std::atomic<size_t> next{0};
        auto worker = [&] {
            Bytes patch, base, out, packed;
            for (size_t i; !stopped() && (i = next++) < work.size();) {
                const Entry& e = *work[i];
                const string rel = node_path(e.node), brel = node_path(e.base);
                const wstring wrel = wpath(rel), target = pdipfs + wrel;
                if (!read_all(src + wrel, &patch)) return fail("can't read " + rel + " in the update folder");
                // the file it patches: PDIPFS's copy if there is one, else the disc's
                string why;
                if (read_all(pdipfs + wpath(brel), &base)) {
                    crypt(key, e.base, base.data(), base.size());
                    Bytes plain;
                    if (!unpack(base, &plain)) return fail(brel + " in PDIPFS doesn't unpack");
                    base.swap(plain);
                } else {
                    {
                        std::lock_guard<std::mutex> g(vol_mu);
                        if (!vol_tried) {
                            vol_tried = true;
                            vol_ok = vol.open(disc, key, &why);
                            if (!vol_ok) return fail(why);
                        }
                    }
                    if (!vol_ok) return fail("GT.VOL isn't open");
                    if (!vol.read(e.base, &base, &why)) return fail(why);
                    st->from_disc++;
                }
                const char* bwhy = "";
                if (!bz::bspatch(base.data(), base.size(), patch.data(), patch.size(), &out, &bwhy))
                    return fail(rel + ": " + bwhy);
                if (out.size() != e.plain || md5_hex(out.data(), out.size()) != e.md5)
                    return fail(rel + " doesn't come out as the update says it should (size or MD5)");
                const Bytes* fin = &out;
                if (e.zipped) {
                    pack(out.data(), out.size(), &packed);
                    fin = &packed;
                }
                if (fin->size() != e.stored) return fail(rel + " packs to a different size than the update says");
                Bytes& w = const_cast<Bytes&>(*fin);
                crypt(key, e.node, w.data(), w.size());
                const wstring tmp = target + L".node";
                make_parent_dirs(tmp);
                if (!write_all(tmp, w.data(), w.size())) return fail("can't write " + rel + " (disk full?)");
                if (!replace_with(tmp, target)) return fail("can't put " + rel + " in place");
                DeleteFileW((src + wrel).c_str());
                st->patched++;
                st->bytes += e.plain;
                if (done) *done += e.plain;
            }
        };
        vector<std::thread> pool;
        const int n = (int)std::min<size_t>(threads, work.size());
        for (int t = 0; t < n; t++) pool.emplace_back(worker);
        for (auto& t : pool) t.join();
        if (failed()) return *err = first_err, false;
        if (cancel && *cancel) return *err = "cancelled", false;
    }

    // Then, as the game does with USRDIR\UPDATING present: each update's K/4D (the file list) and EMAIN.SELF move in,
    // oldest first, and its folder is cleared out; then USRDIR\update.txt goes, and UPDATING.
    const wstring updating = usrdir + L"\\UPDATING";
    write_all(updating, nullptr, 0);
    for (Update& u : ups) {
        const wstring k4d = u.dir + L"\\PDIPFS\\K\\4D", self = u.dir + L"\\EMAIN.SELF";
        if (exists(k4d) && !replace_with(k4d, pdipfs + L"K\\4D")) return *err = "can't move the new K/4D into PDIPFS", false;
        if (exists(self) && !replace_with(self, usrdir + L"\\EMAIN.SELF")) return *err = "can't move the new EMAIN.SELF into place", false;
        DeleteFileW((u.dir + L"\\PDIPFS\\PATCHSEQUENCE").c_str());
        DeleteFileW((u.dir + L"\\PDIPFS\\UPDATENODEINFO").c_str());
        DeleteFileW((u.dir + L"\\update.txt").c_str());
        remove_empty_dirs(u.dir);
    }
    DeleteFileW((usrdir + L"\\update.txt").c_str());
    DeleteFileW(updating.c_str());
    return true;
}

}  // namespace tpps
