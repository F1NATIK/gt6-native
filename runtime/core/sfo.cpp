#include "core/sfo.h"

#include <cstring>

namespace sfo {

static u32 le32(const u8* p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static u16 le16(const u8* p) { return (u16)(p[0] | p[1] << 8); }
static void put32(std::vector<u8>& v, size_t at, u32 x) {
    for (int i = 0; i < 4; i++) v[at + i] = (u8)(x >> (8 * i));
}
static void put16(std::vector<u8>& v, size_t at, u16 x) {
    v[at] = (u8)x;
    v[at + 1] = (u8)(x >> 8);
}

bool parse(const std::vector<u8>& d, Table* out) {
    out->clear();
    if (d.size() < 20 || memcmp(d.data(), "\0PSF", 4)) return false;
    u32 keys = le32(&d[8]), data = le32(&d[12]), n = le32(&d[16]);
    if (20 + (size_t)n * 16 > d.size() || keys > d.size() || data > d.size()) return false;
    for (u32 i = 0; i < n; i++) {
        const u8* e = &d[20 + i * 16];
        u32 koff = keys + le16(e), len = le32(e + 4), max = le32(e + 8), doff = data + le32(e + 12);
        if (koff >= d.size() || doff + (u64)len > d.size()) return false;
        std::string key((const char*)&d[koff], strnlen((const char*)&d[koff], d.size() - koff));
        Value v;
        v.fmt = le16(e + 2);
        v.max_len = max;
        if (v.fmt == FMT_INT) {
            v.integer = len >= 4 ? le32(&d[doff]) : 0;
        } else {
            v.str.assign((const char*)&d[doff], len);
            if (v.fmt == FMT_STRING) v.str.resize(strnlen(v.str.c_str(), v.str.size()));
        }
        (*out)[key] = v;
    }
    return true;
}

std::vector<u8> build(const Table& t) {
    u32 n = (u32)t.size();
    u32 key_bytes = 0, data_bytes = 0;
    for (auto& kv : t) {
        key_bytes += (u32)kv.first.size() + 1;
        data_bytes += (kv.second.fmt == FMT_INT ? 4 : (kv.second.max_len + 3) & ~3u);
    }
    u32 keys = 20 + n * 16, data = keys + ((key_bytes + 3) & ~3u);
    std::vector<u8> v(data + data_bytes, 0);
    memcpy(v.data(), "\0PSF", 4);
    put32(v, 4, 0x00000101);
    put32(v, 8, keys);
    put32(v, 12, data);
    put32(v, 16, n);
    u32 i = 0, kpos = 0, dpos = 0;
    for (auto& kv : t) {
        const Value& val = kv.second;
        size_t e = 20 + (size_t)i * 16;
        u32 max = val.fmt == FMT_INT ? 4 : (val.max_len + 3) & ~3u;
        u32 len = val.fmt == FMT_INT ? 4
                  : val.fmt == FMT_STRING ? (u32)std::min<size_t>(val.str.size() + 1, val.max_len)
                                          : (u32)std::min<size_t>(val.str.size(), val.max_len);
        put16(v, e, (u16)kpos);
        put16(v, e + 2, val.fmt);
        put32(v, e + 4, len);
        put32(v, e + 8, val.fmt == FMT_INT ? 4 : val.max_len);
        put32(v, e + 12, dpos);
        memcpy(&v[keys + kpos], kv.first.c_str(), kv.first.size() + 1);
        if (val.fmt == FMT_INT) put32(v, data + dpos, val.integer);
        else memcpy(&v[data + dpos], val.str.data(), std::min<size_t>(val.str.size(), len));
        kpos += (u32)kv.first.size() + 1;
        dpos += max;
        i++;
    }
    return v;
}

Value string(const std::string& s, u32 max_len) {
    Value v;
    v.fmt = FMT_STRING;
    v.max_len = max_len;
    v.str = s.substr(0, max_len ? max_len - 1 : 0);
    return v;
}
Value binary(const std::string& bytes, u32 max_len) {
    Value v;
    v.fmt = FMT_BINARY;
    v.max_len = max_len;
    v.str = bytes.substr(0, max_len);
    v.str.resize(max_len, '\0');
    return v;
}
Value integer(u32 x) {
    Value v;
    v.fmt = FMT_INT;
    v.max_len = 4;
    v.integer = x;
    return v;
}

}  // namespace sfo
