// garage4 fix-pics: the Garage and Car Dealers pictures, made on this PC from the player's OWN game files (no picture
// of the game is in this source or shipped). Included by garage4_pages.inc, after career_data.inc (career::Game reads
// the game's table of contents, its installed PDIPFS files and GT.VOL on the disc).
//
//   car/thumbnail_L/<CarLabel>_<NN>   384 x 216, 3/4 front view, see-through background
//   car/thumbnail_S/<CarLabel>_<NN>   240 x 80, side view
// Both are TXS3 textures: GCM format at 0x4a (0x88 DXT5, 0x87 DXT3, 0x86 DXT1, |0x20 linear), width and height at 0x5c
// (16-bit big-endian), DXT blocks in plain row order from 0x100. The 25 "_15anv" cars are also there as plain
// "<label>.png" files (the TXS3 one is used). _00 is the car's main picture; a car with no _00 takes its lowest _NN.
//
// Written once, on first use, as <launcher folder>\car_pictures\<code>.png and car_pictures_S\<code>.png, with
// car_pictures\made.txt when complete (an interrupted run carries on where it stopped). Delete the folders to make
// them again. Owned cars still use the save's own garage picture first when it's a readable PNG.

namespace carpics {

std::atomic<int> g_state{0};  // 0 not looked at, 1 making, 2 ready, 3 failed
std::atomic<int> g_done{0}, g_total{0};
std::atomic<int> g_gen{0};    // goes up as pictures are written, so the pages look for them again
wstring g_error;
const int kVersion = 1;

wstring dir_L() { return g_dir + L"\\car_pictures"; }
wstring dir_S() { return g_dir + L"\\car_pictures_S"; }
wstring marker() { return dir_L() + L"\\made.txt"; }

inline unsigned be16(const tpps::u8* p) { return p[0] << 8 | p[1]; }
inline void c565(unsigned c, int* rgb) {
    const int r = c >> 11 & 31, g = c >> 5 & 63, b = c & 31;
    rgb[0] = r << 3 | r >> 2, rgb[1] = g << 2 | g >> 4, rgb[2] = b << 3 | b >> 2;
}
// TXS3 -> 32-bit BGRA rows (straight alpha), or false
bool txs3_bgra(const tpps::Bytes& d, int* pw, int* ph, std::vector<tpps::u8>* px) {
    if (d.size() < 0x100 || memcmp(d.data(), "TXS3", 4) != 0) return false;
    const int fmt = d[0x4a] & 0x9f, w = be16(&d[0x5c]), h = be16(&d[0x5e]);
    if ((fmt != 0x86 && fmt != 0x87 && fmt != 0x88) || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;
    const size_t bs = fmt == 0x86 ? 8 : 16;
    if (0x100 + (size_t)((w + 3) / 4) * ((h + 3) / 4) * bs > d.size()) return false;
    px->assign((size_t)w * h * 4, 0);
    size_t o = 0x100;
    for (int by = 0; by < h; by += 4)
        for (int bx = 0; bx < w; bx += 4, o += bs) {
            int alpha[16];
            const tpps::u8* p = &d[o];
            if (fmt == 0x88) {
                const int a0 = p[0], a1 = p[1];
                unsigned long long bits = 0;
                for (int i = 5; i >= 0; i--) bits = bits << 8 | p[2 + i];
                int tab[8] = {a0, a1};
                if (a0 > a1)
                    for (int i = 0; i < 6; i++) tab[2 + i] = ((6 - i) * a0 + (i + 1) * a1) / 7;
                else {
                    for (int i = 0; i < 4; i++) tab[2 + i] = ((4 - i) * a0 + (i + 1) * a1) / 5;
                    tab[6] = 0, tab[7] = 255;
                }
                for (int i = 0; i < 16; i++) alpha[i] = tab[bits >> (3 * i) & 7];
                p += 8;
            } else if (fmt == 0x87) {
                for (int i = 0; i < 16; i++) alpha[i] = (p[i / 2] >> (4 * (i & 1)) & 15) * 17;
                p += 8;
            } else {
                for (int& a : alpha) a = 255;
            }
            const unsigned c0 = p[0] | p[1] << 8, c1 = p[2] | p[3] << 8;
            const unsigned cb = p[4] | p[5] << 8 | p[6] << 16 | (unsigned)p[7] << 24;
            int pal[4][4], a[3], b[3];
            c565(c0, a), c565(c1, b);
            for (int k = 0; k < 3; k++) {
                pal[0][k] = a[k], pal[1][k] = b[k];
                if (c0 > c1 || fmt != 0x86) pal[2][k] = (2 * a[k] + b[k]) / 3, pal[3][k] = (a[k] + 2 * b[k]) / 3;
                else pal[2][k] = (a[k] + b[k]) / 2, pal[3][k] = 0;
            }
            for (int k = 0; k < 4; k++) pal[k][3] = 255;
            if (fmt == 0x86 && c0 <= c1) pal[3][3] = 0;
            for (int i = 0; i < 16; i++) {
                const int y = by + (i >> 2), x = bx + (i & 3);
                if (x >= w || y >= h) continue;
                const int* c = pal[cb >> (2 * i) & 3];
                tpps::u8* q = &(*px)[((size_t)y * w + x) * 4];
                q[0] = (tpps::u8)c[2], q[1] = (tpps::u8)c[1], q[2] = (tpps::u8)c[0];
                q[3] = (tpps::u8)(fmt == 0x86 ? c[3] : alpha[i]);
            }
        }
    *pw = w, *ph = h;
    return true;
}

bool save_png(const wstring& path, int w, int h, std::vector<tpps::u8>& px) {
    static const CLSID png = {0x557cf406, 0x1a04, 0x11d3, {0x9a, 0x73, 0x00, 0x00, 0xf8, 0x1e, 0xf3, 0x2e}};
    gp::Bitmap b(w, h, w * 4, PixelFormat32bppARGB, px.data());
    const wstring tmp = path + L".tmp";
    if (b.GetLastStatus() != gp::Ok || b.Save(tmp.c_str(), &png, nullptr) != gp::Ok) return false;
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
}

// Reads the game's two thumbnail folders and writes the pictures. Runs on a thread.
bool make(wstring* err) {
    career::Game g;
    if (!g.open(err)) return false;
    std::map<std::string, unsigned> code_of;
    for (auto& c : kCarLabels) code_of[c.label] = c.code;
    struct Job {
        unsigned code;
        tpps::u32 node;
        bool side, is_png;
    };
    std::vector<Job> jobs;
    for (int side = 0; side < 2; side++) {
        size_t dir = 0;
        bool found = true;
        for (const char* part : {"car", side ? "thumbnail_S" : "thumbnail_L"}) {
            size_t next = (size_t)-1;
            for (auto& e : g.list(dir))
                if (e.is_dir && e.name == part) next = e.value;
            if (next == (size_t)-1) found = false;
            else dir = next;
            if (!found) break;
        }
        if (!found) return *err = L"The game's car pictures weren't found in its files.", false;
        // per car: its _00 picture, else the lowest _NN (the TXS3 one before a plain .png copy)
        std::map<unsigned, std::pair<std::string, Job>> best;
        for (auto& e : g.list(dir)) {
            if (e.is_dir) continue;
            std::string label = e.name;
            const bool is_png = label.size() > 4 && label.compare(label.size() - 4, 4, ".png") == 0;
            if (is_png) label.resize(label.size() - 4);
            unsigned code = 0;
            std::string nn = "00";
            auto it = code_of.find(label);
            if (it != code_of.end()) code = it->second;
            else {
                const size_t u = label.rfind('_');
                if (u == std::string::npos || u + 1 >= label.size() || !std::all_of(label.begin() + u + 1, label.end(), ::isdigit)) continue;
                auto jt = code_of.find(label.substr(0, u));
                if (jt == code_of.end()) continue;
                code = jt->second, nn = label.substr(u + 1);
            }
            const std::string key = nn + (is_png ? "b" : "a");
            auto b = best.find(code);
            if (b == best.end() || key < b->second.first) best[code] = {key, Job{code, e.value, side != 0, is_png}};
        }
        for (auto& [code, kj] : best) jobs.push_back(kj.second);
    }
    if (jobs.empty()) return *err = L"No car pictures were found in the game's files.", false;
    CreateDirectoryW(dir_L().c_str(), nullptr);
    CreateDirectoryW(dir_S().c_str(), nullptr);
    g_total = (int)jobs.size();
    int failed = 0;
    for (const Job& j : jobs) {
        const wstring out = (j.side ? dir_S() : dir_L()) + L"\\" + std::to_wstring(j.code) + L".png";
        if (!file_exists(out)) {  // (already there from a run that was stopped)
            tpps::Bytes d;
            bool ok = g.read_file(j.node, &d);
            if (ok && d.size() >= 8 && memcmp(d.data(), "\x89PNG\r\n\x1a\n", 8) == 0) {
                const wstring tmp = out + L".tmp";
                ok = tpps::write_all(tmp, d.data(), d.size()) && MoveFileExW(tmp.c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING);
            } else if (ok) {
                int w, h;
                std::vector<tpps::u8> px;
                ok = txs3_bgra(d, &w, &h, &px) && save_png(out, w, h, px);
            }
            if (!ok) failed++;
        }
        if (++g_done % 40 == 0) {
            g_gen++;
            InvalidateRect(g_main, nullptr, FALSE);
        }
    }
    const std::string m = "V\t" + std::to_string(kVersion) + "\t" + std::to_string(jobs.size()) + "\t" + std::to_string(failed) + "\n";
    tpps::write_all(marker(), (const tpps::u8*)m.data(), m.size());
    return true;
}

bool made() {
    tpps::Bytes b;
    return tpps::read_all(marker(), &b) && b.size() > 3 && atoi(std::string(b.begin() + 2, b.end()).c_str()) == kVersion;
}

// Call while drawing: starts making the pictures if they aren't there yet (the pages are drawn again as they come).
void ensure() {
    if (g_state != 0) return;
    if (made()) {
        g_state = 2;
        return;
    }
    g_state = 1;
    std::thread([wnd = g_main] {
        wstring err;
        const bool ok = make(&err);
        if (!ok && err.empty()) err = L"The game's car pictures couldn't be read.";
        g_error = err;
        g_state = ok ? 2 : 3;
        g_gen++;
        InvalidateRect(wnd, nullptr, FALSE);
    }).detach();
}
// The note for the Garage page's top line while making, or after a failure (empty otherwise)
wstring note() {
    if (g_state == 1) {
        if (!g_total) return L"Car pictures: reading your game's files...";
        return L"Making car pictures from your game files: " + std::to_wstring(g_done) + L" of " + std::to_wstring(g_total);
    }
    if (g_state == 3) return L"No car pictures: " + g_error;
    return L"";
}

}  // namespace carpics
