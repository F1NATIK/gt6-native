// Makes the player's ps3_keys.txt from RPCS3, so they don't have to find the keys themselves: the rpcs3.exe already on their
// PC, or (on their press, for players without it) RPCS3's official download, used and deleted. No key is in this source or
// the launcher: only a fingerprint of each (SHA-256 of "gt6-keyfind:" + the key), so the
// launcher can tell the right bytes when it sees them in the player's own rpcs3.exe. RPCS3 keeps most keys as raw bytes
// in its .rdata section, and the SELF keys as hex text; both are looked for. Results never leave the player's PC.
//
// rpcs3.exe is untrusted input: only its section table is parsed, every offset is checked.
// Uses Win32 (WinHTTP, BCrypt) and the standard library. Included by gt6_launcher.cpp before one_click.inc.

namespace keyfind {

using std::string;
using std::vector;
using std::wstring;
typedef unsigned char u8;

// ---- SHA-256 (one short message at a time; the scan hashes millions of 16- and 32-byte windows) ----------------
struct Sha256 {
    static uint32_t ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    static void block(uint32_t h[8], const u8* p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
            0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
            0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
            0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
            0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
            0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
        for (int i = 16; i < 64; i++) {
            const uint32_t s0 = ror(w[i - 15], 7) ^ ror(w[i - 15], 18) ^ (w[i - 15] >> 3), s1 = ror(w[i - 2], 17) ^ ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            const uint32_t t1 = hh + (ror(e, 6) ^ ror(e, 11) ^ ror(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (ror(a, 2) ^ ror(a, 13) ^ ror(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e, h[5] += f, h[6] += g, h[7] += hh;
    }
    // SHA-256 of any short message (up to 55 bytes, one block), as 32 bytes.
    static void one_block(const u8* m, size_t n, u8 out[32]) {
        u8 p[64] = {};
        memcpy(p, m, n);
        p[n] = 0x80;
        const uint64_t bits = (uint64_t)n * 8;
        for (int i = 0; i < 8; i++) p[63 - i] = (u8)(bits >> (i * 8));
        uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        block(h, p);
        for (int i = 0; i < 8; i++) out[i * 4] = (u8)(h[i] >> 24), out[i * 4 + 1] = (u8)(h[i] >> 16), out[i * 4 + 2] = (u8)(h[i] >> 8), out[i * 4 + 3] = (u8)h[i];
    }
};

const char kSalt[] = "gt6-keyfind:";  // 12 bytes; salt + a 32-byte key still fits one block
inline void fingerprint(const u8* key, size_t n, u8 out[32]) {
    u8 m[48];
    memcpy(m, kSalt, 12);
    memcpy(m + 12, key, n);
    Sha256::one_block(m, 12 + n, out);
}
inline string hex(const u8* p, size_t n) {
    static const char d[] = "0123456789ABCDEF";
    string s;
    for (size_t i = 0; i < n; i++) s += d[p[i] >> 4], s += d[p[i] & 15];
    return s;
}

// ---- what to look for --------------------------------------------------------------------------------------------
struct Want {
    const char* name;
    unsigned len;
    const char* fp;  // fingerprint, 64 hex digits
};
// The keys the Install tab needs (one_click.inc kKeysGame and kKeysDlc). Fingerprints only.
const Want kWant[] = {
    {"PKG_KEY", 16, "0AD297FC0E0E6CB24AF2CD5532DD7DCABE960EB2218124727C3B9C8CA7372250"},
    {"SCEPKG_ERK", 32, "71784BAE0EA2F5F2EA4BB8983971989C2541F59474EE59A10A881C63CA23500B"},
    {"SCEPKG_RIV", 16, "F2C0FB075C7A9F43A64A31620297FED50CCC6ACFB2E962DBFC7B84735A0410F0"},
    {"SELF_APP_ERK_1C", 32, "4F27012DA442E57409607777C26103A5DF9B5D4A5565F46C5A8DC95C2A165B99"},
    {"SELF_APP_RIV_1C", 16, "8AEABBE98C0D816539C6ED98007BB77418B476483AC6C2B0B0D1D696882B0F31"},
    {"SELF_NPDRM_ERK_1C", 32, "3DE84752F5B88AB23C6B806A5AC0A0791DCA5807969008403705AF73030A2684"},
    {"SELF_NPDRM_RIV_1C", 16, "05F4EAFE6A6319F871F94C41C4DA7EF8A47CE53FB3B7FC06925BBFBBB6DDE7A4"},
    {"NP_KLIC_KEY", 16, "A60E7DF4063E71334BE4D86BF161A91BC5CA4104C483DE5E5DDB63A7F7825D03"},
    {"NP_KLIC_FREE", 16, "3A90AD0AC39D1391ED3AC990E3DC42374F9A91DD3709542D287FB2E0420AFF05"},
    {"EDAT_KEY_1", 16, "A0C1C9D569D5D071AF60D679FE8B6148AAC747808F199D91440207985B1A2010"},
    {"RAP_KEY", 16, "6261C73738C2E358CB10C01E807FCEB65FE674CB3447677832080DD65E709003"},
    {"RAP_PBOX", 16, "24B1C1B495D142BDBA48C2A3356547BAB382A24C9044B756A8A012BD6C187EE4"},
    {"RAP_E1", 16, "E500D931513AE58E324674DB1F3496E700C86177A286C6F86C9529D2032E050A"},
    {"RAP_E2", 16, "6F9367F586DC87B9E0B7F185C5833992E2192583E7B27637B7536EF6A1421D51"},
};
const size_t kNumWant = sizeof(kWant) / sizeof(kWant[0]);

struct Found {
    std::map<string, vector<u8>> keys;  // name -> value, only fingerprint matches
    wstring from;                      // the rpcs3.exe they came from
    string error;
};

inline bool read_all(const wstring& path, vector<u8>& d, size_t limit) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    bool ok = GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && (unsigned long long)sz.QuadPart <= limit;
    if (ok) {
        d.resize((size_t)sz.QuadPart);
        size_t got = 0;
        while (ok && got < d.size()) {
            DWORD n = 0;
            ok = ReadFile(f, d.data() + got, (DWORD)std::min<size_t>(d.size() - got, 1u << 24), &n, nullptr) && n > 0;
            got += n;
        }
    }
    CloseHandle(f);
    return ok;
}

// The file range of the .rdata section; the whole file when it isn't a PE image or has none.
inline void rdata_range(const vector<u8>& b, size_t& lo, size_t& hi) {
    lo = 0, hi = b.size();
    auto u16 = [&](size_t o) { return o + 2 <= b.size() ? (unsigned)(b[o] | b[o + 1] << 8) : 0u; };
    auto u32 = [&](size_t o) { return o + 4 <= b.size() ? (uint32_t)(b[o] | b[o + 1] << 8 | b[o + 2] << 16 | (uint32_t)b[o + 3] << 24) : 0u; };
    if (b.size() < 0x40 || b[0] != 'M' || b[1] != 'Z') return;
    const size_t pe = u32(0x3c);
    if (pe + 24 > b.size() || memcmp(&b[pe], "PE\0\0", 4)) return;
    const unsigned n = u16(pe + 6), opt = u16(pe + 20);
    const size_t s0 = pe + 24 + opt;
    for (unsigned i = 0; i < n && i < 96; i++) {
        const size_t o = s0 + 40 * (size_t)i;
        if (o + 40 > b.size()) return;
        if (memcmp(&b[o], ".rdata\0", 7)) continue;
        const size_t raw = u32(o + 20), size = u32(o + 16);
        if (raw < b.size() && size > 0) lo = raw, hi = std::min(b.size(), raw + size);
        return;
    }
}

// Every wanted key whose fingerprint matches bytes in this rpcs3.exe.
inline Found from_exe(const wstring& exe) {
    Found r;
    r.from = exe;
    vector<u8> b;
    if (!read_all(exe, b, 400ull << 20)) {
        r.error = "can't read it";
        return r;
    }
    size_t lo, hi;
    rdata_range(b, lo, hi);
    // fingerprint -> wanted index, per key length
    std::map<string, size_t> by_fp;
    bool want16 = false, want32 = false;
    for (size_t i = 0; i < kNumWant; i++) {
        by_fp[kWant[i].fp] = i;
        (kWant[i].len == 16 ? want16 : want32) = true;
    }
    auto test = [&](const u8* p, unsigned len) {
        u8 h[32];
        fingerprint(p, len, h);
        const auto it = by_fp.find(hex(h, 32));
        if (it == by_fp.end() || kWant[it->second].len != len || r.keys.count(kWant[it->second].name)) return;
        r.keys[kWant[it->second].name].assign(p, p + len);
    };
    // raw bytes: keys sit at 8-byte offsets in every RPCS3 build seen; 4 leaves room. Skip windows that can't be random.
    auto random_enough = [](const u8* p) {
        unsigned seen[8] = {}, distinct = 0;
        for (int i = 0; i < 16; i++)
            if (!(seen[p[i] >> 5] & (1u << (p[i] & 31)))) seen[p[i] >> 5] |= 1u << (p[i] & 31), distinct++;
        return distinct >= 10;
    };
    for (size_t o = (lo + 3) & ~(size_t)3; o + 16 <= hi && r.keys.size() < kNumWant; o += 4) {
        if (!random_enough(&b[o])) continue;
        if (want16) test(&b[o], 16);
        if (want32 && o + 32 <= hi) test(&b[o], 32);
    }
    // hex text: runs of exactly 32 or 64 hex digits
    auto is_hex = [](u8 c) { return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f'); };
    auto nib = [](u8 c) { return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10; };
    for (size_t o = lo; o < hi && r.keys.size() < kNumWant;) {
        if (!is_hex(b[o])) {
            o++;
            continue;
        }
        size_t e = o;
        while (e < hi && is_hex(b[e])) e++;
        const size_t n = e - o;
        if (n == 32 || n == 64) {
            u8 v[32];
            for (size_t i = 0; i < n / 2; i++) v[i] = (u8)(nib(b[o + 2 * i]) << 4 | nib(b[o + 2 * i + 1]));
            test(v, (unsigned)(n / 2));
        }
        o = e;
    }
    return r;
}

// ---- where RPCS3 is ----------------------------------------------------------------------------------------------
inline bool skip(const wchar_t* n) {
    static const wchar_t* const k[] = {L"Windows", L"$Recycle.Bin", L"System Volume Information", L"ProgramData", L"node_modules", L".git",
                                       L"WinSxS", L"$WINDOWS.~BT", L"Recovery", L"PerfLogs", L"dev_hdd0", L"dev_hdd1", L"dev_flash", L"shaderlog", L"cache"};
    if (n[0] == L'.') return true;
    for (const wchar_t* s : k)
        if (!_wcsicmp(n, s)) return true;
    return false;
}
inline void walk(const wstring& dir, int depth, vector<wstring>& out, int& budget) {
    if (--budget < 0 || out.size() >= 8) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    vector<wstring> subs;
    do {
        const wchar_t* n = fd.cFileName;
        if (!wcscmp(n, L".") || !wcscmp(n, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !skip(n)) subs.push_back(dir + L"\\" + n);
        } else if (!_wcsicmp(n, L"rpcs3.exe")) {
            out.push_back(dir + L"\\" + n);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (const wstring& d : subs) walk(d, depth - 1, out, budget);
}
inline wstring env(const wchar_t* n) {
    wchar_t b[MAX_PATH * 2];
    const DWORD k = GetEnvironmentVariableW(n, b, MAX_PATH * 2);
    return k && k < MAX_PATH * 2 ? wstring(b, k) : wstring();
}
// rpcs3.exe files on this PC, likeliest first: the ones given, then beside the RPCS3 game data folder, then the usual
// places and a shallow look over each fixed drive. Stops at 8.
inline vector<wstring> find_rpcs3(const vector<wstring>& first, const wstring& rpcs3_hdd0) {
    if (GetEnvironmentVariableW(L"GT6_KEYFIND_NO_LOCAL", nullptr, 0)) return {};  // testing: act as a PC without RPCS3
    vector<wstring> out;
    auto add = [&](const wstring& p) {
        if (p.empty() || GetFileAttributesW(p.c_str()) & FILE_ATTRIBUTE_DIRECTORY || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        for (const wstring& o : out)
            if (!_wcsicmp(o.c_str(), p.c_str())) return;
        out.push_back(p);
    };
    for (const wstring& p : first) add(p);
    if (!rpcs3_hdd0.empty() && rpcs3_hdd0 != L"none") {  // <rpcs3>\dev_hdd0, maybe given with a sub-folder
        wstring d = rpcs3_hdd0;
        for (int up = 0; up < 3 && d.size() > 3; up++) {
            while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
            const size_t cut = d.find_last_of(L"\\/");
            if (cut == wstring::npos) break;
            d.resize(cut);
            add(d + L"\\rpcs3.exe");
        }
    }
    vector<wstring> found;
    const wstring home = env(L"USERPROFILE");
    const struct {
        wstring dir;
        int depth;
    } places[] = {{env(L"ProgramFiles") + L"\\RPCS3", 0}, {env(L"LOCALAPPDATA") + L"\\RPCS3", 0}, {home + L"\\Desktop", 2},
                  {home + L"\\Downloads", 2}, {home + L"\\Documents", 2}, {home + L"\\RPCS3", 0}, {home, 1}};
    for (const auto& pl : places)
        if (pl.dir.size() > 3) {
            int budget = 600;
            walk(pl.dir, pl.depth, found, budget);
        }
    const DWORD drives = GetLogicalDrives();
    for (int i = 0; i < 26; i++) {
        if (!(drives & (1u << i))) continue;
        const wstring root = wstring(1, wchar_t(L'A' + i)) + L":";
        if (GetDriveTypeW((root + L"\\").c_str()) != DRIVE_FIXED) continue;
        int budget = 1500;
        walk(root, 3, found, budget);
    }
    for (const wstring& p : found) add(p);
    return out;
}

// The first rpcs3.exe that has every name in `need` (else the one with the most of them).
inline Found best(const vector<wstring>& exes, const std::set<string>& need) {
    Found top;
    size_t top_n = 0;
    for (const wstring& e : exes) {
        Found f = from_exe(e);
        size_t n = 0;
        for (const string& k : need) n += f.keys.count(k);
        if (n == need.size()) return f;
        if (n > top_n) top = std::move(f), top_n = n;
    }
    return top;
}

// "NAME" from a "NAME = value" line, "" for comments and other lines.
inline string line_name(const string& l, string* value = nullptr) {
    const size_t eq = l.find('=');
    if (eq == string::npos || l.empty() || l[0] == '#' || l[0] == ';') return "";
    string n = l.substr(0, eq);
    n.erase(0, n.find_first_not_of(" \t"));
    n.erase(n.find_last_not_of(" \t") + 1);
    if (value) *value = l.substr(eq + 1);
    return n;
}
inline vector<string> lines_of(const wstring& file) {
    vector<string> ls;
    vector<u8> d;
    if (file.empty() || !read_all(file, d, 1 << 20)) return ls;
    string cur;
    for (u8 c : d) {
        if (c == '\n') ls.push_back(cur), cur.clear();
        else if (c != '\r') cur += (char)c;
    }
    if (!cur.empty()) ls.push_back(cur);
    return ls;
}
// The wanted names the key file already has with a value of the right length.
inline std::set<string> usable(const wstring& keys_file) {
    std::set<string> have;
    for (const string& l : lines_of(keys_file)) {
        string v;
        const string n = line_name(l, &v);
        size_t digits = 0;
        bool clean = true;
        for (char c : v)
            if (isxdigit((unsigned char)c)) digits++;
            else if (c != ' ' && c != '\t') clean = false;
        for (const Want& w : kWant)
            if (n == w.name && clean && digits == w.len * 2) have.insert(n);
    }
    return have;
}

// Adds the found keys the file doesn't have usably, at its end. A line already there for one of those names (empty or
// the wrong length) is kept as a comment. Makes the file when it's missing. Returns the names written.
inline vector<string> write(const wstring& keys_file, const Found& f, string* err) {
    const std::set<string> have = usable(keys_file);
    vector<string> wrote;
    string add;
    for (const Want& w : kWant) {
        const auto it = f.keys.find(w.name);
        if (it == f.keys.end() || have.count(w.name)) continue;
        add += string(w.name) + " = " + hex(it->second.data(), it->second.size()) + "\r\n";
        wrote.push_back(w.name);
    }
    if (wrote.empty()) return wrote;
    const bool fresh = GetFileAttributesW(keys_file.c_str()) == INVALID_FILE_ATTRIBUTES;
    string text;
    if (fresh) text = "# PS3 keys for GT6, one NAME = hex per line. Keep this file to yourself: it is not part of the game or the launcher.\r\n";
    for (const string& l : lines_of(keys_file)) {
        const string n = line_name(l);
        const bool replaced = !n.empty() && std::find(wrote.begin(), wrote.end(), n) != wrote.end();
        text += (replaced ? "# (replaced below) " : "") + l + "\r\n";
    }
    const int need = WideCharToMultiByte(CP_UTF8, 0, f.from.c_str(), (int)f.from.size(), nullptr, 0, nullptr, nullptr);
    string from(need, 0);
    WideCharToMultiByte(CP_UTF8, 0, f.from.c_str(), (int)f.from.size(), &from[0], need, nullptr, nullptr);
    text += "# Taken by GT6 Launcher from " + from + "\r\n" + add;
    // write beside, then swap in, so a failed write never loses the player's file
    const wstring tmp = keys_file + L".new";
    FILE* o = _wfopen(tmp.c_str(), L"wb");
    const bool ok = o && fwrite(text.data(), 1, text.size(), o) == text.size();
    if (o) fclose(o);
    if (!ok || !MoveFileExW(tmp.c_str(), keys_file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp.c_str());
        if (err) *err = "can't write the key file";
        wrote.clear();
    }
    return wrote;
}

// The rpcs3.exe a key file says its keys came from ("" when the launcher didn't make it).
inline wstring taken_from(const wstring& keys_file) {
    vector<u8> d;
    if (keys_file.empty() || !read_all(keys_file, d, 1 << 20)) return L"";
    const string t(d.begin(), d.end()), mark = "# Taken by GT6 Launcher from ";
    const size_t at = t.rfind(mark);
    if (at == string::npos) return L"";
    const size_t from = at + mark.size(), end = t.find_first_of("\r\n", from);
    const string p = t.substr(from, end == string::npos ? string::npos : end - from);
    const int n = MultiByteToWideChar(CP_UTF8, 0, p.data(), (int)p.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, p.data(), (int)p.size(), &w[0], n);
    return w;
}

// ---- for players without RPCS3: the official build, downloaded on their press, used, then deleted ---------------
// RPCS3's own Windows builds (github.com/RPCS3/rpcs3-binaries-win, what rpcs3.net links to). The archive is checked
// against the .sha256 RPCS3 publishes beside it, and only rpcs3.exe is unpacked, with Windows' own tar.
struct Download {
    std::atomic<unsigned long long> done{0}, total{0};
    std::atomic<bool> cancel{false};
};
inline bool http_get(const wstring& url, vector<u8>& out, Download* p, string* err) {
    URL_COMPONENTS u{};
    u.dwStructSize = sizeof(u);
    wchar_t host[256], path[2048];
    u.lpszHostName = host, u.dwHostNameLength = 256, u.lpszUrlPath = path, u.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &u) || u.nScheme != INTERNET_SCHEME_HTTPS) return *err = "bad address", false;
    bool ok = false;
    HINTERNET ses = WinHttpOpen(L"GT6Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET con = ses ? WinHttpConnect(ses, host, u.nPort, 0) : nullptr;
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);
        if (status != 200) *err = "the server answered " + std::to_string(status);
        else {
            if (p) {
                DWORD len = 0;
                sz = sizeof(len);
                if (WinHttpQueryHeaders(req, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &len, &sz, WINHTTP_NO_HEADER_INDEX)) p->total = len;
            }
            ok = true;
            for (;;) {
                if (p && p->cancel) {
                    *err = "cancelled", ok = false;
                    break;
                }
                DWORD avail = 0, got = 0;
                if (!WinHttpQueryDataAvailable(req, &avail)) {
                    *err = "the download stopped", ok = false;
                    break;
                }
                if (!avail) break;
                if (out.size() + avail > (200u << 20)) {
                    *err = "the download is too big", ok = false;
                    break;
                }
                const size_t at = out.size();
                out.resize(at + avail);
                if (!WinHttpReadData(req, out.data() + at, avail, &got)) {
                    *err = "the download stopped", ok = false;
                    break;
                }
                out.resize(at + got);
                if (p) p->done = out.size();
            }
        }
    } else if (err->empty()) {
        *err = "can't reach " + string(host, host + wcslen(host)) + " (no internet?)";
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    if (ses) WinHttpCloseHandle(ses);
    return ok;
}
inline string sha256_of(const vector<u8>& d) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    u8 out[32] = {};
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return "";
    const bool ok = BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0) >= 0 && BCryptHashData(h, (PUCHAR)d.data(), (ULONG)d.size(), 0) >= 0 &&
                    BCryptFinishHash(h, out, 32, 0) >= 0;
    if (h) BCryptDestroyHash(h);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok ? hex(out, 32) : "";
}
inline wstring widen(const string& s) { return wstring(s.begin(), s.end()); }  // ASCII only (URLs, hex)

// RPCS3 builds from November 2026 on no longer hold the three .rap keys as plain bytes, so the download is a fixed build
// that has all of them (0.0.43-20545, 31 Oct 2026), checked against its known SHA-256. If GitHub no longer has it, the
// newest build is used, checked against the .sha256 published beside it (that one gives every key but the .rap ones).
const wchar_t kPinUrl[] =
    L"https://github.com/RPCS3/rpcs3-binaries-win/releases/download/build-fb70ed4c1ddb6a78be31f747006874dc8949da12/"
    L"rpcs3-v0.0.43-20545-fb70ed4c_win64_msvc.7z";
const char kPinSha[] = "27297377D6F1195B0D7BEFAB7EE369D70B01323B30EE44B453DB859FE51C938F";
inline bool newest_build(wstring& url7z, string& want, string* err) {
    vector<u8> api;
    if (!http_get(L"https://api.github.com/repos/RPCS3/rpcs3-binaries-win/releases/latest", api, nullptr, err)) return false;
    const string j(api.begin(), api.end()), mark = "\"browser_download_url\"";
    string u7z, usha;
    for (size_t at = j.find(mark); at != string::npos; at = j.find(mark, at + 1)) {
        const size_t q1 = j.find('"', j.find(':', at + mark.size()) + 1), q2 = q1 == string::npos ? q1 : j.find('"', q1 + 1);
        if (q2 == string::npos) break;
        const string u = j.substr(q1 + 1, q2 - q1 - 1);
        auto ends = [&](const char* e) { return u.size() > strlen(e) && !u.compare(u.size() - strlen(e), strlen(e), e); };
        if (u.rfind("https://github.com/RPCS3/", 0) != 0) continue;
        if (ends("_win64_msvc.7z") && u7z.empty()) u7z = u;
        if (ends("_win64_msvc.7z.sha256") && usha.empty()) usha = u;
    }
    vector<u8> sha;
    if (u7z.empty() || usha.empty()) return *err = "GitHub didn't list an RPCS3 Windows build", false;
    if (!http_get(widen(usha), sha, nullptr, err)) return false;
    want.assign(sha.begin(), sha.end());
    want = want.substr(0, std::min<size_t>(64, want.find_first_of(" \t\r\n*")));
    for (char& c : want) c = (char)toupper((unsigned char)c);
    url7z = widen(u7z);
    return true;
}

// Downloads RPCS3, takes the keys from its rpcs3.exe, deletes the download. f.from names the RPCS3 build.
inline Found from_download(Download* p) {
    Found f;
    wstring url7z = kPinUrl;
    string want = kPinSha;
    vector<u8> arc;
    if (!http_get(url7z, arc, p, &f.error)) {
        if (p && p->cancel) return f;
        arc.clear();
        f.error.clear();
        if (!newest_build(url7z, want, &f.error) || !http_get(url7z, arc, p, &f.error)) {
            f.error = "the RPCS3 download failed: " + f.error;
            return f;
        }
    }
    if (want.size() != 64 || sha256_of(arc) != want) {
        f.error = "the RPCS3 download didn't match its checksum";
        return f;
    }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const wstring dir = wstring(tmp) + L"gt6-keyfind-" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    const wstring a = dir + L"\\rpcs3.7z", exe = dir + L"\\rpcs3.exe";
    auto cleanup = [&] {
        DeleteFileW(exe.c_str());
        DeleteFileW(a.c_str());
        RemoveDirectoryW(dir.c_str());
    };
    if (FILE* o = _wfopen(a.c_str(), L"wb")) {
        const bool ok = fwrite(arc.data(), 1, arc.size(), o) == arc.size();
        fclose(o);
        if (!ok) DeleteFileW(a.c_str());
    }
    vector<u8>().swap(arc);
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    wstring cmd = L"\"" + wstring(sys) + L"\\tar.exe\" -xf \"" + a + L"\" -C \"" + dir + L"\" rpcs3.exe";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 120000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        cleanup();
        f.error = "Windows couldn't unpack the RPCS3 download (it needs Windows 10 or 11)";
        return f;
    }
    f = from_exe(exe);
    cleanup();
    const size_t slash = url7z.find_last_of('/');
    f.from = L"RPCS3 download " + url7z.substr(slash + 1);
    if (f.keys.empty() && f.error.empty()) f.error = "this RPCS3 build has none of the keys";
    return f;
}

}  // namespace keyfind
