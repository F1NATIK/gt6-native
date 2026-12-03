// Debug output for the GL back end: the dump directory and image files (PNG, uncompressed).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "rsx/gl/gl_renderer.h"

namespace glr {

// GT6_DUMP_DIR=<dir>: where debug dumps go (created on first use; default the run directory).
std::string dump_path(const std::string& name) {
    static const std::string dir = [] {
        const char* d = getenv("GT6_DUMP_DIR");
        if (!d || !*d) return std::string();
        std::string p = d;
        for (size_t i = 1; i <= p.size(); i++)
            if (i == p.size() || p[i] == '\\' || p[i] == '/') CreateDirectoryA(p.substr(0, i).c_str(), nullptr);
        return p + "\\";
    }();
    return dir + name;
}

namespace {

u32 crc32(const u8* p, size_t n) {
    static u32 table[256];
    if (!table[1])
        for (u32 i = 0; i < 256; i++) {
            u32 v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? 0xEDB88320u ^ (v >> 1) : v >> 1;
            table[i] = v;
        }
    u32 c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void put32(std::vector<u8>& v, u32 x) {
    v.push_back((u8)(x >> 24));
    v.push_back((u8)(x >> 16));
    v.push_back((u8)(x >> 8));
    v.push_back((u8)x);
}

void chunk(FILE* f, const char* type, const std::vector<u8>& data) {
    std::vector<u8> b;
    put32(b, (u32)data.size());
    b.insert(b.end(), type, type + 4);
    b.insert(b.end(), data.begin(), data.end());
    put32(b, crc32(b.data() + 4, b.size() - 4));
    fwrite(b.data(), 1, b.size(), f);
}

}  // namespace

// rgba: rows top first, R G B A bytes per pixel; alpha dropped unless keep_alpha. The image data is
// stored in uncompressed deflate blocks (no zlib here).
void write_png(const std::string& path, u32 w, u32 h, const u8* rgba, bool keep_alpha) {
    if (!w || !h) return;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    static const u8 sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    std::vector<u8> ihdr;
    put32(ihdr, w);
    put32(ihdr, h);
    u32 ch = keep_alpha ? 4 : 3;
    ihdr.insert(ihdr.end(), {8, (u8)(keep_alpha ? 6 : 2), 0, 0, 0});
    chunk(f, "IHDR", ihdr);
    std::vector<u8> raw;  // per row: filter type 0, then the pixels
    raw.reserve((size_t)h * (w * ch + 1));
    for (u32 y = 0; y < h; y++) {
        raw.push_back(0);
        const u8* s = rgba + (size_t)y * w * 4;
        for (u32 x = 0; x < w; x++) raw.insert(raw.end(), s + 4 * x, s + 4 * x + ch);
    }
    std::vector<u8> z = {0x78, 0x01};
    u32 a = 1, b = 0;  // Adler-32, reduced every 5552 bytes (the most that cannot overflow)
    for (size_t i = 0; i < raw.size();) {
        size_t e = std::min(raw.size(), i + 5552);
        for (; i < e; i++) {
            a += raw[i];
            b += a;
        }
        a %= 65521;
        b %= 65521;
    }
    size_t p = 0;
    do {
        size_t n = std::min<size_t>(65535, raw.size() - p);
        bool last = p + n >= raw.size();
        z.push_back(last ? 1 : 0);
        z.push_back((u8)n);
        z.push_back((u8)(n >> 8));
        z.push_back((u8)~n);
        z.push_back((u8)(~n >> 8));
        z.insert(z.end(), raw.begin() + p, raw.begin() + p + n);
        p += n;
    } while (p < raw.size());
    put32(z, b << 16 | a);
    chunk(f, "IDAT", z);
    chunk(f, "IEND", {});
    fclose(f);
}

// BGRA pixels as GL reads them back: <stem>.png with the colour, and <stem>_a.png with alpha as grey.
void write_png_bgra(const std::string& stem, u32 w, u32 h, const u8* bgra, bool alpha) {
    std::vector<u8> c((size_t)w * h * 4), a(alpha ? (size_t)w * h * 4 : 0);
    for (size_t i = 0; i < (size_t)w * h; i++) {
        const u8* s = bgra + 4 * i;
        c[4 * i] = s[2], c[4 * i + 1] = s[1], c[4 * i + 2] = s[0], c[4 * i + 3] = 255;
        if (alpha) a[4 * i] = a[4 * i + 1] = a[4 * i + 2] = s[3], a[4 * i + 3] = 255;
    }
    write_png(stem + ".png", w, h, c.data(), false);
    if (alpha) write_png(stem + "_a.png", w, h, a.data(), false);
}

}  // namespace glr
