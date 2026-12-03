#include "core/hle.h"

#include <unordered_map>

#include "core/ppu_thread.h"

// ---- SHA-1 (for NIDs) ---------------------------------------------------------
static void sha1(const u8* data, size_t len, u8 out[20]) {
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    std::vector<u8> msg(data, data + len);
    msg.push_back(0x80);
    while (msg.size() % 64 != 56) msg.push_back(0);
    u64 bits = (u64)len * 8;
    for (int i = 7; i >= 0; i--) msg.push_back((u8)(bits >> (i * 8)));
    for (size_t off = 0; off < msg.size(); off += 64) {
        u32 w[80];
        for (int i = 0; i < 16; i++)
            w[i] = (u32)msg[off + 4 * i] << 24 | (u32)msg[off + 4 * i + 1] << 16 | (u32)msg[off + 4 * i + 2] << 8 |
                   msg[off + 4 * i + 3];
        for (int i = 16; i < 80; i++) {
            u32 x = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = (x << 1) | (x >> 31);
        }
        u32 a = h[0], b = h[1], cc = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            u32 f, k;
            if (i < 20) { f = (b & cc) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ cc ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & cc) | (b & d) | (cc & d); k = 0x8F1BBCDC; }
            else { f = b ^ cc ^ d; k = 0xCA62C1D6; }
            u32 t = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = cc; cc = (b << 30) | (b >> 2); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += cc; h[3] += d; h[4] += e;
    }
    for (int i = 0; i < 5; i++)
        for (int j = 0; j < 4; j++) out[i * 4 + j] = (u8)(h[i] >> (24 - 8 * j));
}

u32 nid_of(const char* name) {
    static const u8 suffix[16] = {0x67, 0x59, 0x65, 0x99, 0x04, 0x25, 0x04, 0x90,
                                  0x56, 0x64, 0x27, 0x49, 0x94, 0x89, 0x74, 0x1A};
    std::vector<u8> buf(name, name + strlen(name));
    buf.insert(buf.end(), suffix, suffix + 16);
    u8 d[20];
    sha1(buf.data(), buf.size(), d);
    return (u32)d[0] | (u32)d[1] << 8 | (u32)d[2] << 16 | (u32)d[3] << 24;
}

// ---- registry ---------------------------------------------------------------
struct HleEntry {
    const char* lib;
    const char* name;
    hle_fn fn;
    bool override_lle;
};
static std::vector<HleEntry>& registry() {
    static std::vector<HleEntry> r;
    return r;
}

HleRegistrar::HleRegistrar(const char* lib, const char* name, hle_fn fn, bool override_lle) {
    registry().push_back({lib, name, fn, override_lle});
}

struct ImportSlot {
    hle_fn fn = nullptr;
    const char* name = nullptr;  // nullptr when unknown
    const char* lib = "";
    u32 nid = 0;
    u32 lle_code = 0, lle_toc = 0;  // set when a translated firmware module exports this function
    std::atomic<u32> calls{0};
};
static std::vector<ImportSlot>* g_slots;

// Names of firmware functions we know but have not implemented, for readable logs.
extern const char* const g_known_names[];

static std::unordered_map<u32, const char*>& known_names() {
    static std::unordered_map<u32, const char*> m;
    return m;
}

void hle_init() {
    std::unordered_map<u64, const HleEntry*> by_key;
    for (auto& e : registry()) {
        u32 nid = nid_of(e.name);
        u64 key = (u64)std::hash<std::string>()(e.lib) << 32 | nid;
        by_key[key] = &e;
        known_names()[nid] = e.name;
    }
    for (int i = 0; g_known_names[i]; i++) known_names().emplace(nid_of(g_known_names[i]), g_known_names[i]);

    // exports of translated firmware modules (already loaded into guest memory)
    std::unordered_map<u64, std::pair<u32, u32>> lle;
    for (const PPUModule* mod : ppu_modules())
        for (u32 i = 0; i < mod->export_count; i++) {
            const PPUExport& e = mod->exports[i];
            if (e.is_var || !e.lib[0]) continue;
            u64 key = (u64)std::hash<std::string>()(e.lib) << 32 | e.nid;
            lle[key] = {vm_r32(e.addr), vm_r32(e.addr + 4)};
        }

    u32 total = g_ppu_import_count;
    for (const PPUModule* mod : ppu_modules()) total = std::max(total, mod->image->import_offset + mod->import_count);
    g_slots = new std::vector<ImportSlot>(total);
    int found = 0, lle_found = 0, count = 0;
    auto resolve = [&](u32 index, const PPUImport& im) {
        u64 key = (u64)std::hash<std::string>()(im.lib) << 32 | im.nid;
        auto& s = (*g_slots)[index];
        s.lib = im.lib;
        s.nid = im.nid;
        auto kn = known_names().find(im.nid);
        s.name = kn == known_names().end() ? nullptr : kn->second;
        count++;
        auto it = by_key.find(key);
        auto l = lle.find(key);
        if (l != lle.end() && !(it != by_key.end() && it->second->override_lle)) {
            s.lle_code = l->second.first;
            s.lle_toc = l->second.second;
            lle_found++;
            return;
        }
        if (it != by_key.end()) {
            s.fn = it->second->fn;
            s.name = it->second->name;
            found++;
        }
    };
    for (u32 i = 0; i < g_ppu_import_count; i++) resolve(i, g_ppu_imports[i]);
    for (const PPUModule* mod : ppu_modules())
        for (u32 i = 0; i < mod->import_count; i++) resolve(mod->image->import_offset + i, mod->imports[i]);
    LOGI("HLE: %d imports -> %d emulated, %d translated firmware, %d missing (%zu HLE functions registered)", count,
         found, lle_found, count - found - lle_found, registry().size());
}

void hle_dump_calls() {
    std::string line;
    for (auto& s : *g_slots) {
        u32 n = s.calls.load();
        if (!n) continue;
        char b[160];
        snprintf(b, sizeof(b), " %s::%s=%u%s", s.lib, s.name ? s.name : "?", n, s.fn || s.lle_code ? "" : "(missing)");
        line += b;
        if (line.size() > 600) {
            LOGI("HLE calls:%s", line.c_str());
            line.clear();
        }
    }
    if (!line.empty()) LOGI("HLE calls:%s", line.c_str());
}

const char* hle_name(u32 i) {
    if (i >= g_slots->size()) return "?";
    return (*g_slots)[i].name ? (*g_slots)[i].name : "?";
}

void hle_call(PPUContext& c, u8* m, u32 index) {
    auto& s = (*g_slots)[index];
    u32 n = s.calls.fetch_add(1);
    if (s.lle_code) {
        // call into a translated firmware module with its own TOC; the PRX stub restores r2
        u64 save_r2 = c.r[2];
        c.r[2] = s.lle_toc;
        ppu_call(c, m, s.lle_code);
        c.r[2] = save_r2;
        return;
    }
    if (s.fn) {
        if (g_log_level <= LOG_TRACE)
            LOGT("HLE %s::%s(%llx, %llx, %llx, %llx)", s.lib, s.name, (unsigned long long)c.r[3],
                 (unsigned long long)c.r[4], (unsigned long long)c.r[5], (unsigned long long)c.r[6]);
        s.fn(c, m);
        return;
    }
    if (n < 3)
        LOGW("HLE unimplemented %s::%s [nid %08x] (%llx, %llx, %llx, %llx) lr=%08x", s.lib, s.name ? s.name : "?",
             s.nid, (unsigned long long)c.r[3], (unsigned long long)c.r[4], (unsigned long long)c.r[5],
             (unsigned long long)c.r[6], (u32)c.lr);
    c.r[3] = 0;
}

u64 ppu_call_opd(PPUContext& c, u32 opd, const u64* args, int nargs) {
    u32 code = vm_r32(opd), toc = vm_r32(opd + 4);
    u64 save_r1 = c.r[1], save_r2 = c.r[2], save_lr = c.lr;
    c.r[1] = (c.r[1] - 0x200) & ~15ull;
    c.r[2] = toc;
    for (int i = 0; i < nargs && i < 8; i++) c.r[3 + i] = args[i];
    c.lr = 0;
    ppu_call(c, g_mem, code);
    u64 ret = c.r[3];
    c.r[1] = save_r1;
    c.r[2] = save_r2;
    c.lr = save_lr;
    return ret;
}
