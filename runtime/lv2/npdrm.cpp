// NPDRM EDATA/SDATA support (see npdrm.h). Contains no keys: every key comes from the player's key file.
// File layout as documented by the PS3 homebrew tools and RPCS3 (Crypto/unedat.cpp); AES through AES-NI.
#include "lv2/npdrm.h"

#include <immintrin.h>

#include <array>
#include <cstring>
#include <map>
#include <mutex>

#include "core/settings.h"
#include "lv2/vfs.h"

namespace npdrm {
namespace {

enum : u32 {
    F_COMPRESSED = 0x01,
    F_PLAIN = 0x02,  // blocks not encrypted
    F_ENCRYPTED_KEY = 0x08,
    F_HASH_TWICE = 0x10,
    F_INLINE_META = 0x20,  // metadata sits before each block
    F_SDAT = 0x01000000,
    F_DEBUG = 0x80000000,
};

u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
u64 be64(const u8* p) { return (u64)be32(p) << 32 | be32(p + 4); }

// ---- AES-128 (AES-NI) ----
#define NPD_EXPAND(i, rcon) ek[i] = expand(ek[i - 1], _mm_aeskeygenassist_si128(ek[i - 1], rcon))
struct Aes {
    __m128i ek[11], dk[11];
    static __m128i expand(__m128i k, __m128i g) {
        g = _mm_shuffle_epi32(g, 0xff);
        k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
        k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
        k = _mm_xor_si128(k, _mm_slli_si128(k, 4));
        return _mm_xor_si128(k, g);
    }
    explicit Aes(const u8* key) {
        ek[0] = _mm_loadu_si128((const __m128i*)key);
        NPD_EXPAND(1, 0x01); NPD_EXPAND(2, 0x02); NPD_EXPAND(3, 0x04); NPD_EXPAND(4, 0x08); NPD_EXPAND(5, 0x10);
        NPD_EXPAND(6, 0x20); NPD_EXPAND(7, 0x40); NPD_EXPAND(8, 0x80); NPD_EXPAND(9, 0x1b); NPD_EXPAND(10, 0x36);
        dk[0] = ek[10];
        for (int i = 1; i < 10; i++) dk[i] = _mm_aesimc_si128(ek[10 - i]);
        dk[10] = ek[0];
    }
    void enc(const u8* in, u8* out) const {
        __m128i x = _mm_xor_si128(_mm_loadu_si128((const __m128i*)in), ek[0]);
        for (int i = 1; i < 10; i++) x = _mm_aesenc_si128(x, ek[i]);
        _mm_storeu_si128((__m128i*)out, _mm_aesenclast_si128(x, ek[10]));
    }
    void dec(const u8* in, u8* out) const {
        __m128i x = _mm_xor_si128(_mm_loadu_si128((const __m128i*)in), dk[0]);
        for (int i = 1; i < 10; i++) x = _mm_aesdec_si128(x, dk[i]);
        _mm_storeu_si128((__m128i*)out, _mm_aesdeclast_si128(x, dk[10]));
    }
    void cbc_dec(const u8* iv_in, const u8* in, u8* out, size_t n) const {
        u8 iv[16], blk[16];
        memcpy(iv, iv_in, 16);
        for (size_t o = 0; o + 16 <= n; o += 16) {
            memcpy(blk, in + o, 16);
            dec(blk, out + o);
            for (int j = 0; j < 16; j++) out[o + j] ^= iv[j];
            memcpy(iv, blk, 16);
        }
    }
};
#undef NPD_EXPAND

void cmac(const u8* key, const u8* msg, size_t n, u8 out[16]) {
    Aes a(key);
    u8 l[16] = {}, k1[16], k2[16];
    a.enc(l, l);
    auto dbl = [](const u8* in, u8* o) {
        u8 carry = in[0] >> 7;
        for (int i = 0; i < 15; i++) o[i] = (u8)(in[i] << 1 | in[i + 1] >> 7);
        o[15] = (u8)(in[15] << 1) ^ (carry ? 0x87 : 0);
    };
    dbl(l, k1);
    dbl(k1, k2);
    size_t blocks = n ? (n + 15) / 16 : 1;
    bool full = n && n % 16 == 0;
    u8 x[16] = {}, last[16] = {};
    for (size_t b = 0; b + 1 < blocks; b++) {
        for (int j = 0; j < 16; j++) x[j] ^= msg[b * 16 + j];
        a.enc(x, x);
    }
    size_t rem = n - (blocks - 1) * 16;
    memcpy(last, msg + (blocks - 1) * 16, rem);
    if (!full) last[rem] = 0x80;
    for (int j = 0; j < 16; j++) x[j] ^= last[j] ^ (full ? k1[j] : k2[j]);
    a.enc(x, out);
}

// ---- SHA-1 / HMAC-SHA1 (block hash check) ----
struct Sha1 {
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    u8 buf[64];
    size_t n = 0;
    u64 total = 0;
    static u32 rol(u32 v, int s) { return v << s | v >> (32 - s); }
    void block(const u8* p) {
        u32 w[80];
        for (int i = 0; i < 16; i++) w[i] = be32(p + i * 4);
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            u32 f, k;
            if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
            else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
            else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
            else f = b ^ c ^ d, k = 0xCA62C1D6;
            u32 t = rol(a, 5) + f + e + k + w[i];
            e = d, d = c, c = rol(b, 30), b = a, a = t;
        }
        h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
    }
    void update(const u8* p, size_t len) {
        total += len;
        while (len) {
            size_t take = std::min(len, 64 - n);
            memcpy(buf + n, p, take);
            n += take, p += take, len -= take;
            if (n == 64) block(buf), n = 0;
        }
    }
    void final(u8 out[20]) {
        u64 bits = total * 8;
        u8 pad = 0x80, zero = 0;
        update(&pad, 1);
        while (n != 56) update(&zero, 1);
        u8 lb[8];
        for (int i = 0; i < 8; i++) lb[i] = (u8)(bits >> (56 - 8 * i));
        update(lb, 8);
        for (int i = 0; i < 5; i++) out[i * 4] = (u8)(h[i] >> 24), out[i * 4 + 1] = (u8)(h[i] >> 16),
                                    out[i * 4 + 2] = (u8)(h[i] >> 8), out[i * 4 + 3] = (u8)h[i];
    }
};
void hmac_sha1(const u8* key, size_t klen, const u8* msg, size_t n, u8 out[20]) {
    u8 k[64] = {}, ipad[64], opad[64], inner[20];
    memcpy(k, key, klen);  // keys here are at most 20 bytes
    for (int i = 0; i < 64; i++) ipad[i] = k[i] ^ 0x36, opad[i] = k[i] ^ 0x5c;
    Sha1 a;
    a.update(ipad, 64), a.update(msg, n), a.final(inner);
    Sha1 b;
    b.update(opad, 64), b.update(inner, 20), b.final(out);
}

// ---- the player's key file ----
std::mutex g_mtx;
bool g_keys_loaded = false;
std::map<std::string, std::vector<u8>> g_keys;
std::vector<std::array<u8, 16>> g_klics;  // klicensees the game registered, oldest first

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

void load_keys_locked() {
    if (g_keys_loaded) return;
    g_keys_loaded = true;
    std::string path = keys_path();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        LOGI("NPDRM: no key file at %s (only plain, already decrypted DLC files can be used)", path.c_str());
        return;
    }
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string l = trim(line);
        if (l.empty() || l[0] == '#' || l[0] == ';') continue;
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string name = trim(l.substr(0, eq)), hex;
        for (char ch : l.substr(eq + 1))
            if (isxdigit((unsigned char)ch)) hex += ch;
        if (name.empty() || hex.size() % 2) continue;
        std::vector<u8> v(hex.size() / 2);
        for (size_t i = 0; i < v.size(); i++) v[i] = (u8)std::stoul(hex.substr(i * 2, 2), nullptr, 16);
        g_keys[name] = v;
    }
    fclose(f);
    LOGI("NPDRM: %zu key(s) read from %s", g_keys.size(), path.c_str());
}
const u8* key(const char* name, size_t len) {
    std::lock_guard<std::mutex> lk(g_mtx);
    load_keys_locked();
    auto it = g_keys.find(name);
    return it != g_keys.end() && it->second.size() == len ? it->second.data() : nullptr;
}

std::vector<const char*> needed_keys(const Info& i) {
    std::vector<const char*> k;
    if (!i.npd || (i.flags & F_DEBUG)) return k;
    if (i.flags & F_ENCRYPTED_KEY) k.push_back(i.version == 4 ? "EDAT_KEY_1" : "EDAT_KEY_0");
    if (i.flags & F_SDAT) k.push_back("SDAT_KEY");
    else if ((i.license & 3) == 3) k.push_back("NP_OMAC_KEY_2");
    else for (const char* n : {"RAP_KEY", "RAP_PBOX", "RAP_E1", "RAP_E2"}) k.push_back(n);
    return k;
}

bool read_whole(const std::string& path, std::vector<u8>& out) {
    u32 fd = 0;
    if (vfs::open(path, vfs::O_RDONLY, &fd)) return false;
    vfs::Stat st;
    vfs::fstat(fd, &st);
    out.resize(st.size);
    u64 got = 0;
    if (st.size) vfs::pread(fd, out.data(), st.size, 0, &got);
    vfs::close(fd);
    out.resize(got);
    return true;
}

std::string rap_path(const std::string& cid) { return "/dev_hdd0/home/00000001/exdata/" + cid + ".rap"; }

// The player's .rap licence to the key that decrypts the file (the "RIF key").
bool rif_key_from_rap(const std::string& cid, u8 out[16], std::string* err) {
    std::vector<u8> rap;
    if (!read_whole(rap_path(cid), rap) || rap.size() < 16) {
        if (err) *err = "licence " + cid + ".rap not found in dev_hdd0\\home\\00000001\\exdata";
        return false;
    }
    const u8 *rk = key("RAP_KEY", 16), *pbox = key("RAP_PBOX", 16), *e1 = key("RAP_E1", 16), *e2 = key("RAP_E2", 16);
    if (!rk || !pbox || !e1 || !e2) {
        if (err) *err = "the key file is missing RAP_KEY, RAP_PBOX, RAP_E1 or RAP_E2";
        return false;
    }
    u8 k[16];
    const u8 zero[16] = {};
    Aes(rk).cbc_dec(zero, rap.data(), k, 16);
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < 16; i++) k[pbox[i]] ^= e1[pbox[i]];
        for (int i = 15; i >= 1; i--) k[pbox[i]] ^= k[pbox[i - 1]];
        int o = 0;
        for (int i = 0; i < 16; i++) {
            int p = pbox[i];
            u8 kc = (u8)(k[p] - o), ec2 = e2[p];
            if (o != 1 || kc != 0xFF) {
                o = kc < ec2 ? 1 : 0;
                k[p] = (u8)(kc - ec2);
            } else {
                k[p] = (u8)(kc - ec2);
            }
        }
    }
    memcpy(out, k, 16);
    return true;
}

bool klic_fits(const std::vector<u8>& f, const u8 klic[16]) {
    const u8* omac = key("NP_OMAC_KEY_2", 16);
    if (!omac) return false;
    u8 k[16], mac[16];
    for (int i = 0; i < 16; i++) k[i] = klic[i] ^ omac[i];
    cmac(k, f.data(), 0x60, mac);
    return memcmp(mac, f.data() + 0x60, 16) == 0;
}

bool decrypt_with(const std::vector<u8>& f, const u8 crypt_key[16], std::vector<u8>& out, std::string* err) {
    const u8* d = f.data();
    s32 version = (s32)be32(d + 4);
    const u8* digest = d + 0x40;  // the data IV for NPD version > 1
    const u8* dev_hash = d + 0x60;
    u32 flags = be32(d + 0x80), bs = be32(d + 0x84);
    u64 fsz = be64(d + 0x88);
    if (flags & F_COMPRESSED) {
        if (err) *err = "compressed EDATA is not supported";
        return false;
    }
    if (!bs) {
        if (err) *err = "bad block size";
        return false;
    }
    const u8* ek = nullptr;
    if ((flags & F_ENCRYPTED_KEY) && !(ek = key(version == 4 ? "EDAT_KEY_1" : "EDAT_KEY_0", 16))) {
        if (err) *err = std::string("the key file is missing ") + (version == 4 ? "EDAT_KEY_1" : "EDAT_KEY_0");
        return false;
    }
    u64 nblk = (fsz + bs - 1) / bs;
    u64 meta = (flags & (F_INLINE_META | F_COMPRESSED)) ? 0x20 : 0x10;
    out.assign(fsz, 0);
    const u8 zero[16] = {};
    Aes ck(crypt_key);
    for (u64 b = 0; b < nblk; b++) {
        u64 len = (b == nblk - 1 && fsz % bs) ? fsz % bs : bs;
        u64 padded = (len + 15) & ~15ull;
        u8 want[20] = {};
        u64 off;
        if (flags & F_INLINE_META) {
            u64 mo = 0x100 + b * (meta + bs);
            if (mo + 0x20 > f.size()) break;
            for (int j = 0; j < 16; j++) want[j] = d[mo + j] ^ d[mo + 0x10 + j];
            memcpy(want + 16, d + mo + 0x10, 4);
            off = mo + 0x20;
        } else {
            u64 mo = 0x100 + b * meta;
            if (mo + 0x10 > f.size()) break;
            memcpy(want, d + mo, 16);
            off = 0x100 + b * bs + nblk * meta;
        }
        if (off + padded > f.size()) {
            if (err) *err = "file is truncated";
            return false;
        }
        const u8* enc = d + off;
        if (flags & F_DEBUG) {
            memcpy(out.data() + b * bs, enc, len);
            continue;
        }
        // block key: first 12 bytes of dev_hash (zero for NPD version <= 1) + big-endian block number
        u8 bkey[16] = {}, key_result[16], hash[16], data_key[16], hash_key[20] = {};
        if (version > 1) memcpy(bkey, dev_hash, 12);
        bkey[12] = (u8)(b >> 24), bkey[13] = (u8)(b >> 16), bkey[14] = (u8)(b >> 8), bkey[15] = (u8)b;
        ck.enc(bkey, key_result);
        if (flags & F_HASH_TWICE) ck.enc(key_result, hash);
        else memcpy(hash, key_result, 16);
        if (flags & F_ENCRYPTED_KEY) {
            Aes a(ek);
            a.cbc_dec(zero, key_result, data_key, 16);
            a.cbc_dec(zero, hash, hash_key, 16);
        } else {
            memcpy(data_key, key_result, 16);
            memcpy(hash_key, hash, 16);
        }
        // the block's hash, checked so a wrong .rap or key file is reported instead of giving garbage
        bool ok;
        if (!(flags & F_HASH_TWICE)) {
            u8 m[16];
            cmac(hash_key, enc, padded, m);
            ok = !memcmp(m, want, 16);
        } else {
            u8 m[20];
            bool sha20 = flags & F_INLINE_META;
            hmac_sha1(hash_key, sha20 ? 20 : 16, enc, padded, m);
            ok = !memcmp(m, want, sha20 ? 20 : 16);
        }
        if (!ok) {
            if (err) *err = "block " + std::to_string(b) + " fails its hash check (wrong licence or key file)";
            return false;
        }
        std::vector<u8> plain(padded);
        if (flags & F_PLAIN) memcpy(plain.data(), enc, padded);
        else Aes(data_key).cbc_dec(version > 1 ? digest : zero, enc, plain.data(), padded);
        memcpy(out.data() + b * bs, plain.data(), len);
    }
    return true;
}

}  // namespace

std::string keys_path() {
    if (const char* e = getenv("GT6_PS3_KEYS"); e && *e) return e;
    // like the launcher: the folder holding the player's GAME folder wins over the one next to GT6.exe
    std::string iso = g_settings.iso;
    for (int up = 0; up < 2 && !iso.empty(); up++) {
        size_t cut = iso.find_last_of("\\/");
        iso.resize(cut == std::string::npos ? 0 : cut);
    }
    if (!iso.empty()) {
        std::string beside = iso + "\\ps3_keys.txt";
        if (FILE* f = fopen(beside.c_str(), "rb")) {
            fclose(f);
            return beside;
        }
    }
    std::string ini = settings_default_path();
    size_t slash = ini.find_last_of("\\/");
    return (slash == std::string::npos ? std::string() : ini.substr(0, slash + 1)) + "ps3_keys.txt";
}

Info inspect(const std::vector<u8>& f) {
    Info i;
    if (f.size() < 0x100 || be32(f.data()) != 0x4E504400) return i;
    i.npd = true;
    i.version = (s32)be32(f.data() + 4);
    i.license = (s32)be32(f.data() + 8);
    i.flags = be32(f.data() + 0x80);
    i.content_id.assign((const char*)f.data() + 0x10, strnlen((const char*)f.data() + 0x10, 0x30));
    return i;
}

std::string keys_missing(const Info& info) {
    std::string out;
    for (const char* n : needed_keys(info)) {
        size_t len = 16;
        if (!key(n, len)) out += out.empty() ? n : std::string(", ") + n;
    }
    return out;
}

s32 check_license(const std::vector<u8>& f, const u8 klic[16], std::string* why) {
    Info i = inspect(f);
    if (!i.npd) return 0;
    std::string miss = keys_missing(i);
    if (!miss.empty()) {
        if (why) *why = "the key file " + keys_path() + " is missing " + miss;
        return (s32)SCE_NP_DRM_ERROR_NO_ENTITLEMENT;
    }
    if (!(i.flags & F_SDAT)) {
        if ((i.license & 3) == 3) {
            if (!klic_fits(f, klic)) {
                if (why) *why = "the game's licence key does not fit this file";
                return (s32)SCE_NP_DRM_ERROR_NO_ENTITLEMENT;
            }
        } else {
            std::vector<u8> rap;
            if (!read_whole(rap_path(i.content_id), rap)) {
                if (why) *why = "licence " + i.content_id + ".rap not found";
                return (s32)SCE_NP_DRM_ERROR_LICENSE_NOT_FOUND;
            }
        }
    }
    std::array<u8, 16> k;
    memcpy(k.data(), klic, 16);
    std::lock_guard<std::mutex> lk(g_mtx);
    for (auto& e : g_klics)
        if (e == k) return 0;
    g_klics.push_back(k);
    return 0;
}

bool decrypt(const std::vector<u8>& f, std::vector<u8>& out, std::string* err) {
    Info i = inspect(f);
    if (!i.npd) {
        out = f;
        return true;
    }
    if (i.flags & F_SDAT) {
        const u8* sk = key("SDAT_KEY", 16);
        if (!sk) {
            if (err) *err = "the key file is missing SDAT_KEY";
            return false;
        }
        u8 k[16];
        for (int j = 0; j < 16; j++) k[j] = f[0x60 + j] ^ sk[j];
        return decrypt_with(f, k, out, err);
    }
    if ((i.license & 3) != 3) {
        u8 k[16];
        return rif_key_from_rap(i.content_id, k, err) && decrypt_with(f, k, out, err);
    }
    std::vector<std::array<u8, 16>> klics;
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        klics = g_klics;
    }
    for (size_t n = klics.size(); n-- > 0;)
        if (klic_fits(f, klics[n].data())) return decrypt_with(f, klics[n].data(), out, err);
    if (err) *err = klics.empty() ? "no licence key registered by the game" : "none of the game's licence keys fits";
    return false;
}

}  // namespace npdrm
