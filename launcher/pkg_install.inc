// Installs PS3 pkg files (game updates, DLC) into the build's own /dev_hdd0 tree, without RPCS3.
//
// The player supplies the pkgs and the key: retail pkgs need PKG_KEY in ps3_keys.txt (next to GT6.exe, the same
// file as the DLC keys). No key is in this source. Debug pkgs carry their own keystream and need no key.
// Pkgs are untrusted input: every size and name is checked before use, and nothing is written outside the game's folder.
//
// Uses only Win32 and the standard library, and knows nothing about the launcher's window, so it can be tested alone.
// Needs <windows.h>, <bcrypt.h>, <atomic>, <string>, <vector>, <functional>.

namespace pkg {

using std::string;
using std::wstring;
typedef unsigned char u8;
typedef unsigned long long u64;

const wchar_t* const kGameDir = L"\\game\\BCES01893";  // relative to dev_hdd0
const char* const kTitleId = "BCES01893";
const int kItemSize = 32;
const unsigned kMaxItems = 2000000;
const unsigned kMaxName = 1024;

enum : unsigned {
    TYPE_MASK = 0xff,
    TYPE_FOLDER = 4,
    FLAG_OVERWRITE = 0x80000000,
    FLAG_PSP = 0x10000000,
};

inline unsigned be32(const u8* p) { return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3]; }
inline u64 be64(const u8* p) { return (u64)be32(p) << 32 | be32(p + 4); }

// ---- keys ----------------------------------------------------------------------------------------
// Fills key[16] from "PKG_KEY = <32 hex digits>". 0: no file, 1: file without that name, -1: value isn't 16 bytes, 2: found.
inline int read_key(const wstring& keys_file, u8* key) {
    FILE* f = _wfopen(keys_file.c_str(), L"rb");
    if (!f) return 0;
    int result = 1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        string l = line;
        size_t eq = l.find('=');
        if (eq == string::npos || l[0] == '#' || l[0] == ';') continue;
        string n = l.substr(0, eq), v = l.substr(eq + 1);
        n.erase(0, n.find_first_not_of(" \t"));
        n.erase(n.find_last_not_of(" \t") + 1);
        if (n != "PKG_KEY") continue;
        string hex;
        for (char c : v)
            if (isxdigit((unsigned char)c)) hex += c;
            else if (c != ' ' && c != '\t' && c != '\r' && c != '\n') hex = "!";
        result = -1;
        if (hex.size() == 32) {
            for (int i = 0; i < 16; i++) key[i] = (u8)strtoul(hex.substr(i * 2, 2).c_str(), nullptr, 16);
            result = 2;
        }
        break;
    }
    fclose(f);
    return result;
}

// ---- reading -------------------------------------------------------------------------------------
class Cipher {
public:
    ~Cipher() { close(); }
    bool open_retail(const u8* key, const u8* riv) {
        close();
        memcpy(riv_, riv, 16);
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_AES_ALGORITHM, nullptr, 0) < 0) return false;
        if (BCryptSetProperty(alg_, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0) < 0) return false;
        return BCryptGenerateSymmetricKey(alg_, &key_, nullptr, 0, (PUCHAR)key, 16, 0) >= 0;
    }
    bool open_debug(const u8* digest) {
        close();
        debug_ = true;
        memcpy(dbg_, digest, 8);
        memcpy(dbg_ + 8, digest, 8);
        memcpy(dbg_ + 16, digest + 8, 8);
        memcpy(dbg_ + 24, digest + 8, 8);
        memset(dbg_ + 32, 0, 32);
        return BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA1_ALGORITHM, nullptr, 0) >= 0;
    }
    // Decrypts in place; `pos` is the data's offset inside the pkg's data area.
    bool apply(u8* d, size_t n, u64 pos) {
        const size_t skip = (size_t)(pos & 15);
        const u64 first = pos / 16;
        const size_t blocks = (skip + n + 15) / 16;
        if (stream_.size() < blocks * 16) stream_.resize(blocks * 16);
        if (debug_) {
            for (size_t b = 0; b < blocks; b++) {
                const u64 c = first + b;
                for (int i = 0; i < 8; i++) dbg_[56 + i] = (u8)(c >> (56 - i * 8));
                u8 out[20];
                BCRYPT_HASH_HANDLE sha = nullptr;
                if (BCryptCreateHash(alg_, &sha, nullptr, 0, nullptr, 0, 0) < 0) return false;
                const bool hashed = BCryptHashData(sha, dbg_, sizeof(dbg_), 0) >= 0 && BCryptFinishHash(sha, out, sizeof(out), 0) >= 0;
                BCryptDestroyHash(sha);
                if (!hashed) return false;
                memcpy(&stream_[b * 16], out, 16);
            }
        } else {
            // the counter is the pkg's 128-bit big-endian IV plus the block number
            u64 hi = be64(riv_), lo = be64(riv_ + 8);
            lo += first;
            if (lo < first) hi++;
            for (size_t b = 0; b < blocks; b++) {
                u8* o = &stream_[b * 16];
                for (int i = 0; i < 8; i++) o[i] = (u8)(hi >> (56 - i * 8)), o[8 + i] = (u8)(lo >> (56 - i * 8));
                if (++lo == 0) hi++;
            }
            ULONG got = 0;
            if (BCryptEncrypt(key_, stream_.data(), (ULONG)(blocks * 16), nullptr, nullptr, 0, stream_.data(), (ULONG)(blocks * 16), &got, 0) < 0) return false;
        }
        for (size_t i = 0; i < n; i++) d[i] ^= stream_[skip + i];
        return true;
    }

private:
    void close() {
        if (key_) BCryptDestroyKey(key_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
        key_ = nullptr;
        alg_ = nullptr;
        debug_ = false;
    }
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_KEY_HANDLE key_ = nullptr;
    bool debug_ = false;
    u8 riv_[16]{}, dbg_[64]{};
    std::vector<u8> stream_;
};

struct Item {
    string name;  // with / separators, relative to the game's folder
    u64 offset = 0, size = 0;
    unsigned type = 0;
};

// One pkg, opened: header checked and its file list decrypted.
class File {
public:
    ~File() { close(); }
    void close() {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    // key may be null if the player has none. Fails with `err` set to something a player can act on.
    bool open(const wstring& path, const u8* key, wstring* err) {
        close();
        h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) return fail(err, L"can't be opened");
        LARGE_INTEGER len{};
        GetFileSizeEx(h_, &len);
        u8 hd[0xC0];
        if (!read_at(0, hd, sizeof(hd)) || memcmp(hd, "\x7FPKG", 4)) return fail(err, L"isn't a PS3 pkg file");
        const unsigned revision = hd[4] << 8 | hd[5], type = hd[6] << 8 | hd[7];
        const unsigned count = be32(hd + 0x14);
        const u64 total = be64(hd + 0x18);
        data_offset_ = be64(hd + 0x20);
        data_size_ = be64(hd + 0x28);
        char cid[0x31] = {};
        memcpy(cid, hd + 0x30, 0x30);
        content_id = cid;
        if (type != 1) return fail(err, L"isn't a PS3 game pkg");
        if (total != (u64)len.QuadPart) return fail(err, L"is incomplete: the download looks cut short");
        if (data_offset_ > total || data_size_ > total - data_offset_) return fail(err, L"is damaged (bad header)");
        if (count > kMaxItems || (u64)count * kItemSize > data_size_) return fail(err, L"is damaged (bad file count)");
        retail = revision == 0x8000;
        if (retail) {
            if (!key) return fail(err, L"needs PKG_KEY in ps3_keys.txt");
            if (!cipher_.open_retail(key, hd + 0x70)) return fail(err, L"couldn't set up decryption");
        } else if (revision == 0) {
            if (!cipher_.open_debug(hd + 0x60)) return fail(err, L"couldn't set up decryption");
        } else {
            return fail(err, L"is a kind of pkg this launcher doesn't know");
        }
        std::vector<u8> table((size_t)count * kItemSize);
        if (count && !read_data(0, table.data(), table.size())) return fail(err, L"is damaged (can't read the file list)");
        items.clear();
        items.reserve(count);
        u64 names_end = 0;
        for (unsigned i = 0; i < count; i++) {
            const u8* e = &table[(size_t)i * kItemSize];
            const unsigned name_off = be32(e), name_size = be32(e + 4);
            Item it;
            it.offset = be64(e + 8);
            it.size = be64(e + 16);
            it.type = be32(e + 24);
            // a wrong key gives random values here, so this is also the check of the key
            if (name_size == 0 || name_size > kMaxName || (u64)name_off + name_size > data_size_ || name_off < (u64)count * kItemSize)
                return fail(err, retail ? L"can't be read: PKG_KEY looks wrong, or the file is damaged" : L"is damaged (bad file list)");
            if (it.offset > data_size_ || it.size > data_size_ - it.offset) return fail(err, L"is damaged (a file lies outside the pkg)");
            string name(name_size, 0);
            if (!read_data(name_off, (u8*)&name[0], name_size)) return fail(err, L"is damaged (can't read a file name)");
            if (!name_ok(name)) return fail(err, L"holds a file name that isn't allowed, so it wasn't used");
            it.name = std::move(name);
            items.push_back(std::move(it));
            names_end = std::max(names_end, (u64)name_off + name_size);
        }
        return true;
    }
    bool read_data(u64 pos, u8* d, size_t n) { return pos + n <= data_size_ && read_at(data_offset_ + pos, d, n) && cipher_.apply(d, n, pos); }
    // A plain relative path below the game's folder, using only ordinary characters.
    static bool name_ok(const string& n) {
        if (n.empty() || n[0] == '/' || n.back() == '/') return false;
        size_t i = 0;
        while (i <= n.size()) {
            size_t j = n.find('/', i);
            if (j == string::npos) j = n.size();
            const string part = n.substr(i, j - i);
            if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ') return false;
            i = j + 1;
        }
        for (unsigned char c : n)
            if (c < 0x20 || c >= 0x7f || strchr("\\:*?\"<>|", c)) return false;
        return true;
    }
    string content_id;
    bool retail = false;
    std::vector<Item> items;

private:
    static bool fail(wstring* err, const wchar_t* why) {
        if (err) *err = why;
        return false;
    }
    bool read_at(u64 pos, u8* d, size_t n) {
        LARGE_INTEGER o;
        o.QuadPart = (LONGLONG)pos;
        if (!SetFilePointerEx(h_, o, nullptr, FILE_BEGIN)) return false;
        while (n) {
            DWORD part = n > (1u << 24) ? (1u << 24) : (DWORD)n, got = 0;
            if (!ReadFile(h_, d, part, &got, nullptr) || !got) return false;
            d += got;
            n -= got;
        }
        return true;
    }
    HANDLE h_ = INVALID_HANDLE_VALUE;
    Cipher cipher_;
    u64 data_offset_ = 0, data_size_ = 0;
};

// ---- PARAM.SFO -----------------------------------------------------------------------------------
inline string sfo_value(const std::vector<u8>& d, const char* wanted) {
    if (d.size() < 20 || memcmp(d.data(), "\0PSF", 4)) return "";
    auto le = [&](size_t o) { return o + 4 <= d.size() ? (unsigned)d[o] | d[o + 1] << 8 | d[o + 2] << 16 | (unsigned)d[o + 3] << 24 : 0u; };
    auto le16 = [&](size_t o) { return o + 2 <= d.size() ? (unsigned)d[o] | d[o + 1] << 8 : 0u; };
    const size_t keys = le(8), vals = le(12), n = le(16);
    for (size_t i = 0; i < n && 20 + i * 16 + 16 <= d.size(); i++) {
        const size_t e = 20 + i * 16;
        const size_t key = keys + le16(e);
        if (key >= d.size()) continue;
        const char* k = (const char*)&d[key];
        const size_t room = d.size() - key;
        if (strnlen(k, room) == room || strcmp(k, wanted)) continue;
        const size_t val = vals + le(e + 12), len = le(e + 4);
        if (val >= d.size() || len > d.size() - val) return "";
        return string((const char*)&d[val], strnlen((const char*)&d[val], len));
    }
    return "";
}
inline std::vector<u8> read_small_file(const wstring& path) {
    std::vector<u8> d;
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        d.resize(65536);
        d.resize(fread(d.data(), 1, d.size(), f));
        fclose(f);
    }
    return d;
}
// "01.15" as 115, or -1
inline int version_number(const string& v) {
    int a = 0, b = 0;
    if (sscanf(v.c_str(), "%d.%d", &a, &b) != 2) return -1;
    return a * 100 + b;
}
inline wstring show_version(int v) {
    wchar_t b[32];
    swprintf(b, 32, L"%d.%02d", v / 100, v % 100);
    return b;
}
// The version of the game data in a dev_hdd0 tree: -1 when there's none.
inline int installed_version(const wstring& hdd0) {
    if (hdd0.empty()) return -1;
    return version_number(sfo_value(read_small_file(hdd0 + kGameDir + L"\\PARAM.SFO"), "APP_VER"));
}

// ---- what a pkg is -------------------------------------------------------------------------------
struct Info {
    wstring path, name;
    u64 bytes = 0;
    wstring error;       // empty when it could be read
    string content_id;
    int version = -1;    // an update's APP_VER; -1 for anything else (DLC)
    int target = -1;     // TARGET_APP_VER: the version it applies to (the first update, 1.02, has none)
    unsigned files = 0;
    u64 unpacked = 0;
    // Updates carry the all-zero content label; a DLC's is its name. DLC can also have an APP_VER.
    bool is_update() const {
        const string zeros = "-0000000000000000";
        const bool plain_label = content_id.size() >= zeros.size() && !content_id.compare(content_id.size() - zeros.size(), zeros.size(), zeros);
        return error.empty() && version >= 0 && (target >= 0 || plain_label);
    }
};
inline Info inspect(const wstring& path, const u8* key) {
    Info in;
    in.path = path;
    size_t s = path.find_last_of(L"\\/");
    in.name = s == wstring::npos ? path : path.substr(s + 1);
    File f;
    if (!f.open(path, key, &in.error)) {
        in.content_id = f.content_id;
        return in;
    }
    in.content_id = f.content_id;
    {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a)) in.bytes = (u64)a.nFileSizeHigh << 32 | a.nFileSizeLow;
    }
    if (f.content_id.find(kTitleId) == string::npos) {
        in.error = L"is for another game";
        return in;
    }
    for (const Item& it : f.items) {
        if ((it.type & TYPE_MASK) == TYPE_FOLDER || (it.type & FLAG_PSP)) continue;
        in.files++;
        in.unpacked += it.size;
        if (it.name == "PARAM.SFO" && it.size <= 65536) {
            std::vector<u8> sfo((size_t)it.size);
            if (f.read_data(it.offset, sfo.data(), sfo.size())) {
                in.version = version_number(sfo_value(sfo, "APP_VER"));
                in.target = version_number(sfo_value(sfo, "TARGET_APP_VER"));
            }
        }
    }
    return in;
}

// ---- installing ----------------------------------------------------------------------------------
struct Progress {
    std::atomic<u64> done{0}, total{0};
    std::atomic<bool> cancel{false};
    std::atomic<int> current{0};  // 1-based, which pkg of the job
};
inline void make_dirs(const wstring& p) {
    for (size_t i = 3; i < p.size(); i++)
        if (p[i] == L'\\') CreateDirectoryW(p.substr(0, i).c_str(), nullptr);
    CreateDirectoryW(p.c_str(), nullptr);
}
inline wstring wide(const string& s) { return wstring(s.begin(), s.end()); }

// Writes one pkg into <hdd0>\game\BCES01893. Each file appears only when complete. An update's PARAM.SFO goes in last,
// so the installed version only moves once all of the pkg is there; stopped part way, the same pkg is simply run again.
// is_update false (DLC): the game's own PARAM.SFO and ICON are left alone, and existing files are kept.
inline bool install(const wstring& path, const u8* key, const wstring& hdd0, bool is_update, Progress& pr, wstring* err) {
    File f;
    if (!f.open(path, key, err)) return false;
    const wstring root = hdd0 + kGameDir;
    make_dirs(root);
    const size_t kChunk = 1u << 22;
    std::vector<u8> buf(kChunk);
    const Item* sfo = nullptr;
    auto write_item = [&](const Item& it) -> bool {
        wstring target = wide(it.name);
        for (auto& c : target)
            if (c == L'/') c = L'\\';
        target = root + L"\\" + target;
        const size_t slash = target.find_last_of(L'\\');
        make_dirs(target.substr(0, slash));
        const wstring tmp = target + L".pkgtmp";
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            *err = L"couldn't write " + target;
            return false;
        }
        bool ok = true;
        for (u64 pos = 0; pos < it.size && ok;) {
            if (pr.cancel) {
                *err = L"cancelled";
                ok = false;
                break;
            }
            const size_t n = (size_t)std::min<u64>(kChunk, it.size - pos);
            DWORD wrote = 0;
            if (!f.read_data(it.offset + pos, buf.data(), n)) {
                *err = L"couldn't read " + wide(it.name) + L" from the pkg";
                ok = false;
            } else if (!WriteFile(h, buf.data(), (DWORD)n, &wrote, nullptr) || wrote != n) {
                *err = L"couldn't write " + target + L": is the disk full?";
                ok = false;
            }
            pos += n;
            pr.done += n;
        }
        CloseHandle(h);
        if (ok && !MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            *err = L"couldn't replace " + target + L": is the game running?";
            ok = false;
        }
        if (!ok) DeleteFileW(tmp.c_str());
        return ok;
    };
    for (const Item& it : f.items) {
        const unsigned kind = it.type & TYPE_MASK;
        if (it.type & FLAG_PSP) continue;
        if (kind == TYPE_FOLDER) {
            wstring d = wide(it.name);
            for (auto& c : d)
                if (c == L'/') c = L'\\';
            make_dirs(root + L"\\" + d);
            continue;
        }
        if (it.name == "PARAM.SFO") {
            sfo = &it;
            continue;
        }
        if (!is_update) {
            if (it.name == "ICON0.PNG" || it.name == "PIC1.PNG" || it.name == "PS3LOGO.DAT") continue;
            wstring t = wide(it.name);
            for (auto& c : t)
                if (c == L'/') c = L'\\';
            if (GetFileAttributesW((root + L"\\" + t).c_str()) != INVALID_FILE_ATTRIBUTES) {
                pr.done += it.size;
                continue;
            }
        }
        if (!write_item(it)) return false;
    }
    if (sfo && is_update && !write_item(*sfo)) return false;
    return true;
}

}  // namespace pkg
