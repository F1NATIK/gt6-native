// dbdump <db> <table> [rowid ...] : prints a table's CREATE sql and the given rows (integers, text shown quoted)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
typedef unsigned char u8;
static std::vector<u8> B;
static int page_, usable_;
static unsigned be32(const u8* p) { return p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static const u8* at(int pg) { return (size_t)pg * page_ <= B.size() && pg > 0 ? &B[(size_t)(pg - 1) * page_] : nullptr; }
static long long varint(const u8* p, const u8* end, int* n) {
    long long v = 0;
    for (int i = 0; i < 9 && p + i < end; i++) {
        if (i == 8) return *n = 9, v << 8 | p[i];
        v = v << 7 | (p[i] & 0x7f);
        if (!(p[i] & 0x80)) return *n = i + 1, v;
    }
    return *n = 1, v;
}
struct Row { long long rowid; std::vector<std::string> v; };
static bool walk(int pg, std::vector<Row>* out, int depth = 0) {
    const u8* p = at(pg);
    if (!p || depth > 20) return false;
    const u8* end = p + page_;
    const u8* h = pg == 1 ? p + 100 : p;
    const int type = h[0], cells = h[3] << 8 | h[4];
    const u8* ptrs = h + (type == 5 ? 12 : 8);
    if (type == 5) {
        for (int i = 0; i < cells; i++) {
            const int off = ptrs[i * 2] << 8 | ptrs[i * 2 + 1];
            if (!walk((int)be32(p + off), out, depth + 1)) return false;
        }
        return walk((int)be32(h + 8), out, depth + 1);
    }
    if (type != 13) return false;
    for (int i = 0; i < cells; i++) {
        const int off = ptrs[i * 2] << 8 | ptrs[i * 2 + 1];
        const u8* c = p + off;
        int n;
        const long long size = varint(c, end, &n); c += n;
        Row r; r.rowid = varint(c, end, &n); c += n;
        const long long X = usable_ - 35, M = (usable_ - 12) * 32 / 255 - 23;
        long long local = size;
        if (size > X) { const long long K = M + (size - M) % (usable_ - 4); local = K <= X ? K : M; }
        const u8 *rec = c, *rend = std::min(c + local, end);
        int hn; const long long hsize = varint(rec, rend, &hn);
        const u8 *t = rec + hn, *data = rec + hsize;
        while (t < rec + hsize && t < rend) {
            const long long st = varint(t, rend, &n); t += n;
            int len = st <= 0 ? 0 : st <= 4 ? (int)st : st == 5 ? 6 : st == 6 || st == 7 ? 8 : st >= 12 ? (int)((st - 12) / 2) : 0;
            std::string s;
            if (st == 0) s = "NULL";
            else if (st >= 1 && st <= 6 && data + len <= rend) { long long v = (signed char)data[0]; for (int k = 1; k < len; k++) v = v << 8 | data[k]; s = std::to_string(v); }
            else if (st == 8) s = "0"; else if (st == 9) s = "1";
            else if (st == 7 && data + 8 <= rend) { unsigned long long u = 0; for (int k = 0; k < 8; k++) u = u << 8 | data[k]; double dv; memcpy(&dv, &u, 8); char t[32]; snprintf(t, 32, "%g", dv); s = t; }
            else if (st >= 13 && (st & 1)) { s = "'" + std::string((const char*)data, std::min<long long>(len, rend - data)) + "'"; }
            else if (st >= 12) s = "blob" + std::to_string(len);
            r.v.push_back(s);
            data += len;
        }
        out->push_back(r);
    }
    return true;
}
int main(int argc, char** argv) {
    FILE* f = fopen(argv[1], "rb"); fseek(f, 0, SEEK_END); B.resize(ftell(f)); fseek(f, 0, SEEK_SET); fread(B.data(), 1, B.size(), f); fclose(f);
    page_ = B[16] << 8 | B[17]; if (page_ == 1) page_ = 65536; usable_ = page_ - B[20];
    std::vector<Row> master; walk(1, &master);
    if (argc < 3) { for (auto& m : master) if (m.v.size() > 1) printf("%s\n", m.v[1].c_str()); return 0; }
    for (auto& m : master) {
        if (m.v.size() > 4 && m.v[1] == std::string("'") + argv[2] + "'") {
            printf("%s\n", m.v[4].c_str());
            std::vector<Row> rows; walk(atoi(m.v[3].c_str()), &rows);
            for (auto& r : rows) {
                bool want = argc == 3;
                for (int a = 3; a < argc; a++) if (atoll(argv[a]) == r.rowid) want = true;
                if (!want) continue;
                printf("%lld:", r.rowid);
                for (auto& s : r.v) printf(" %s", s.c_str());
                printf("\n");
            }
        }
    }
}
