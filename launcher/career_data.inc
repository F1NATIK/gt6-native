// garage4: GT Mode event names and prize cars, read from the player's OWN game files (nothing of the game is in this
// source or shipped). Included by garage4_dealers.inc.
//
// Where they are (the game's table of contents, PDIPFS\K\4D -> its TOC node; files from the installed PDIPFS when an
// update put them there, else from GT.VOL on the disc, same keystream and deflate as tpps_install.inc):
//   game_parameter/gt6/event/<folder>.xml   one per event folder: id, event_type (tier * 1000 + kind), title, stars,
//                                           event_id_list
//   game_parameter/gt6/event/r<id>.xml      the folder's events: event_id, information/title, reward/present items
//                                           (type_id 9 = a car, f_name = its label)
//   projects/gt6/gtmode/gtmode.adc          the GT Mode script: "PRESENT_STAR_01_B_HALF" "<car label>" and so on for
//                                           the career star, licence, mission and Goodwood prize cars
// The result is kept in <launcher folder>\gt6-career.txt (made on this PC from this player's game, never shipped) and
// read from there afterwards. Car labels become car codes through garage_labels.inc.
#include "garage_labels.inc"

bool upd_program(const wstring& elf_path, const wstring& keys_path, const wstring& hdd0, self::Bytes* elf);  // game_updates.inc
wstring keys_file();                                                                                          // game_updates.inc

namespace career {

struct Folder {
    int id = 0, type = 0, star = 0, need_star = 0, order = 0;  // order: its first event's number (the game's order)
    wstring name;
};
struct Prize {
    int tier = 0;  // 0..5 the career tiers, 6 special
    unsigned code = 0;
    wstring what;
};
std::map<int, Folder> g_folders;
std::map<long long, wstring> g_event_names;
std::vector<Prize> g_prizes;
std::atomic<int> g_state{0};  // 0 not looked at, 1 reading the game's files, 2 ready, 3 failed
wstring g_error;              // why it failed (set before g_state = 3)
const int kVersion = 1;

wstring cache_path() { return g_dir + L"\\gt6-career.txt"; }

unsigned code_of(const std::string& label) {
    static std::map<std::string, unsigned> m;
    if (m.empty())
        for (auto& c : kCarLabels) m[c.label] = c.code;
    auto it = m.find(label);
    return it == m.end() ? 0 : it->second;
}

// Tier of a folder's event_type: 1000..6999 -> 0..5, the rest (Red Bull, Moon, Goodwood, Senna) -> 6
int tier_of_type(int type) { return type >= 1000 && type < 7000 ? type / 1000 - 1 : 6; }

// ---- the game's files ----
class Game {
public:
    bool open(wstring* err) {
        const wstring iso = g_cfg[L"iso"];
        for (const wstring& h : {g_cfg[L"hdd0"], g_cfg[L"hdd0_read"]}) {
            if (h.empty() || h == L"none") continue;
            const wstring p = h + pkg::kGameDir + L"\\USRDIR\\PDIPFS";
            if (file_exists(p + L"\\K\\4D")) {
                pdipfs_ = p;
                break;
            }
        }
        if (pdipfs_.empty()) return *err = L"The game's installed files (USRDIR\\PDIPFS) weren't found. Install the game first.", false;
        self::Bytes elf;
        if (!upd_program(g_cfg[L"elf"], keys_file(), g_cfg[L"hdd0"], &elf)) return *err = L"The game program couldn't be read.", false;
        key_ = tpps::key_for(elf, iso);
        if (!key_.ok) return *err = L"The game disc couldn't be read (set it under Locations).", false;
        tpps::Bytes head;
        if (!tpps::read_all(pdipfs_ + L"\\K\\4D", &head) || head.size() < 0xa0) return *err = L"The game's volume header couldn't be read.", false;
        tpps::crypt(key_, 1, head.data(), 0xa0);
        tpps::u32 w[40];
        for (int i = 0; i < 40; i++) w[i] = tpps::be32(&head[i * 4]);
        if (w[0] != 0x5B745162) return *err = L"The game's volume header isn't as expected.", false;
        tpps::u32 prev = w[0];
        for (int i = 1; i < 40; i++) {
            const tpps::u32 old = w[i];
            w[i] ^= crc4(prev);
            prev = old;
        }
        if (!read_node(w[1], &toc_) || toc_.size() < 24 || tpps::be32(toc_.data()) != 0x5B74516E)
            return *err = L"The game's table of contents couldn't be read.", false;
        iso_ = iso;
        names_ = strings(tpps::be32(&toc_[4]));
        exts_ = strings(tpps::be32(&toc_[8]));
        return true;
    }
    // A file's plain contents by its path in the game ("game_parameter/gt6/event/r023.xml")
    bool read(const std::string& path, tpps::Bytes* out) {
        size_t dir = 0, s = 0;
        for (;;) {
            const size_t slash = path.find('/', s);
            const std::string part = path.substr(s, slash == std::string::npos ? std::string::npos : slash - s);
            bool found = false;
            for (auto& e : list(dir))
                if (e.name == part && e.is_dir == (slash != std::string::npos)) {
                    if (e.is_dir) dir = e.value;
                    else return read_node(e.value, out);
                    found = true;
                    break;
                }
            if (!found) return false;
            s = slash + 1;
        }
    }
    // A file's plain contents by its node (from list())
    bool read_file(tpps::u32 node, tpps::Bytes* out) { return read_node(node, out); }  // garage4 fix-pics
    struct Entry {
        std::string name;
        bool is_dir;
        tpps::u32 value;  // folder index or node
    };
    std::vector<Entry> list(size_t dir) {
        std::vector<Entry> out;
        const size_t dirs = 16 + 4;
        if (toc_.size() < dirs + 4 * (dir + 1)) return out;
        for (size_t x : pages(tpps::be32(&toc_[dirs + 4 * dir]))) {
            const tpps::u8* p = &toc_[x];
            const int fl = *p++;
            tpps::u32 name, a, node;
            if (!varint(p, &name) || !varint(p, &a) || name >= names_.size()) break;
            if (fl & 1) out.push_back({names_[name], true, a});
            else if (fl & 2) {
                if (!varint(p, &node) || a >= exts_.size()) break;
                out.push_back({names_[name] + exts_[a], false, node});
            } else out.push_back({names_[name], false, a});
        }
        return out;
    }

private:
    wstring pdipfs_, iso_;
    tpps::Key key_;
    tpps::Bytes toc_;
    std::vector<std::string> names_, exts_;
    std::unique_ptr<tpps::Volume> vol_;
    bool vol_tried_ = false;

    static tpps::u32 crc4(tpps::u32 x) {
        tpps::u32 c = 0;
        for (int i = 0; i < 4; i++, x <<= 8) {
            c ^= x & 0xff000000u;
            for (int j = 0; j < 8; j++) c = c & 0x80000000u ? (c << 1) ^ 0x04c11db7u : c << 1;
        }
        return ~c;
    }
    bool read_node(tpps::u32 node, tpps::Bytes* out) {
        const std::string rel = tpps::node_path(node);
        tpps::Bytes st;
        if (!rel.empty() && tpps::read_all(pdipfs_ + L"\\" + tpps::wpath(rel), &st)) {
            tpps::crypt(key_, node, st.data(), st.size());
            return tpps::unpack(st, out, 64u << 20);
        }
        if (!vol_tried_) {
            vol_tried_ = true;
            auto v = std::make_unique<tpps::Volume>();
            std::string e;
            if (v->open(iso_, key_, &e)) vol_ = std::move(v);
        }
        std::string e;
        return vol_ && vol_->read(node, out, &e);
    }
    bool varint(const tpps::u8*& p, tpps::u32* v) const {
        const tpps::u8* end = toc_.data() + toc_.size();
        if (p >= end) return false;
        *v = *p++;
        if (*v & 0x80) {
            tpps::u32 mask = 0x80;
            do {
                if (p >= end || mask > 0x10000000u) return false;
                *v = ((*v - mask) << 8) + *p++;
                mask <<= 7;
            } while (*v & mask);
        }
        return true;
    }
    tpps::u32 idx(size_t page, tpps::u32 i) const {
        const size_t q = page + ((i * 12) >> 3);
        if (q + 2 > toc_.size()) return 0;
        tpps::u32 v = toc_[q] << 8 | toc_[q + 1];
        if (!(i & 1)) v >>= 4;
        return v & 0xfff;
    }
    // the places of a tree's entries, page by page
    std::vector<size_t> pages(size_t tree) const {
        std::vector<size_t> out;
        if (tree + 6 > toc_.size()) return out;
        const unsigned n_pages = toc_[tree + 4] << 8 | toc_[tree + 5];
        size_t page = tree + 6;
        for (unsigned pg = 0; pg < n_pages && page < toc_.size(); pg++) {
            const tpps::u32 n = idx(page, 0) & 0x7ff;
            for (tpps::u32 i = 1; i <= n; i++) {
                const size_t at = page + idx(page, i);
                if (at < toc_.size()) out.push_back(at);
            }
            const tpps::u32 next = idx(page, n + 1);
            if (!next) break;
            page += next;
        }
        return out;
    }
    std::vector<std::string> strings(size_t tree) const {
        std::vector<std::string> out;
        for (size_t x : pages(tree)) {
            const size_t n = toc_[x];
            out.push_back(x + 1 + n <= toc_.size() ? std::string((const char*)&toc_[x + 1], n) : std::string());
        }
        return out;
    }
};

// ---- small XML helpers (the files are plain, regular XML) ----
// The text between <tag> and </tag> after `from`, within [from, to)
std::string inner(const std::string& s, const std::string& tag, size_t from = 0, size_t to = std::string::npos) {
    const size_t a = s.find("<" + tag + ">", from);
    if (a == std::string::npos || a >= to) return "";
    const size_t b = a + tag.size() + 2, c = s.find("</" + tag + ">", b);
    return c == std::string::npos || c > to ? "" : s.substr(b, c - b);
}
// The value="..." of <tag value="..." /> after `from`
std::string value_of(const std::string& s, const std::string& tag, size_t from = 0, size_t to = std::string::npos) {
    const size_t a = s.find("<" + tag + " ", from);
    if (a == std::string::npos || a >= to) return "";
    const size_t v = s.find("value=\"", a);
    const size_t gt = s.find('>', a);
    if (v == std::string::npos || v > gt) return "";
    const size_t e = s.find('"', v + 7);
    return e == std::string::npos ? "" : s.substr(v + 7, e - v - 7);
}
std::string attr(const std::string& s, size_t at, const char* name) {
    const size_t gt = s.find('>', at);
    const std::string key = std::string(" ") + name + "=\"";
    const size_t v = s.find(key, at);
    if (v == std::string::npos || v > gt) return "";
    const size_t e = s.find('"', v + key.size());
    return s.substr(v + key.size(), e - v - key.size());
}
std::string unescape(std::string s) {
    static const std::pair<const char*, const char*> m[] = {{"&amp;", "&"}, {"&apos;", "'"}, {"&quot;", "\""}, {"&lt;", "<"}, {"&gt;", ">"}};
    for (auto& [from, to] : m)
        for (size_t p; (p = s.find(from)) != std::string::npos;) s.replace(p, strlen(from), to);
    return s;
}
std::string one_line(std::string s) {
    for (char& c : s)
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    return s;
}

// Reads the game's files and writes the cache. Runs on a thread.
bool build_cache(wstring* err) {
    Game g;
    if (!g.open(err)) return false;
    std::string out = "V\t" + std::to_string(kVersion) + "\n";
    std::map<int, int> folder_type;
    std::map<int, std::string> folder_name;
    // folders: every <name>.xml in game_parameter/gt6/event (the r<id>.xml ones are the events)
    size_t dir = 0;
    for (const char* part : {"game_parameter", "gt6", "event"}) {
        size_t next = (size_t)-1;
        for (auto& e : g.list(dir))
            if (e.is_dir && e.name == part) next = e.value;
        if (next == (size_t)-1) return *err = L"The game's event files weren't found.", false;
        dir = next;
    }
    std::vector<std::string> folder_files;
    for (auto& e : g.list(dir))
        if (!e.is_dir && e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".xml") == 0 &&
            !(e.name[0] == 'r' && e.name.size() == 8 && isdigit((unsigned char)e.name[1])))
            folder_files.push_back(e.name);
    for (auto& name : folder_files) {
        tpps::Bytes b;
        if (!g.read("game_parameter/gt6/event/" + name, &b)) continue;
        const std::string s(b.begin(), b.end());
        for (size_t at = s.find("<event>"); at != std::string::npos; at = s.find("<event>", at + 7)) {
            const size_t end = s.find("</event>", at);
            const std::string id = inner(s, "id", at, end), type = inner(s, "event_type", at, end);
            if (id.empty()) continue;
            const std::string title = unescape(inner(inner(s, "title", at, end), "GB"));
            out += "F\t" + id + "\t" + type + "\t" + inner(s, "star", at, end) + "\t" + inner(s, "need_star", at, end) + "\t" +
                   name.substr(0, name.size() - 4) + "\t" + one_line(title) + "\t" +
                   std::to_string(atoll(inner(s, "event_id_list", at, end).c_str()) % 1000000) + "\n";
            folder_type[atoi(id.c_str())] = atoi(type.c_str());
            folder_name[atoi(id.c_str())] = one_line(title);
        }
    }
    if (folder_type.empty()) return *err = L"The game's event folders couldn't be read.", false;
    // events and the cars some of them give
    for (auto& [fid, type] : folder_type) {
        char rn[32];
        snprintf(rn, sizeof rn, "r%03d.xml", fid);
        tpps::Bytes b;
        if (!g.read(std::string("game_parameter/gt6/event/") + rn, &b)) continue;
        const std::string s(b.begin(), b.end());
        for (size_t at = s.find("<event>"); at != std::string::npos; at = s.find("<event>", at + 7)) {
            const size_t end = s.find("</event>", at);
            const std::string id = value_of(s, "event_id", at, end);
            if (id.empty()) continue;
            const size_t info = s.find("<information>", at);
            const std::string title = info < end ? one_line(unescape(inner(inner(s, "title", info, end), "GB"))) : "";
            out += "E\t" + id + "\t" + std::to_string(fid) + "\t" + title + "\n";
            for (size_t it = s.find("<item ", at); it != std::string::npos && it < end; it = s.find("<item ", it + 6))
                if (attr(s, it, "type_id") == "9" && !attr(s, it, "f_name").empty())
                    out += "P\t" + std::to_string(tier_of_type(type)) + "\t" + attr(s, it, "f_name") + "\t" + title + "\n";
        }
    }
    // the GT Mode script's prize cars: the string "PRESENT_<KIND>_..." followed by the car's label
    tpps::Bytes adc;
    if (g.read("projects/gt6/gtmode/gtmode.adc", &adc)) {
        std::vector<std::string> strs;
        std::string cur;
        for (tpps::u8 c : adc) {
            if (c >= 0x20 && c < 0x7f) cur += (char)c;
            else {
                if (cur.size() >= 3) strs.push_back(cur);
                cur.clear();
            }
        }
        static const char* const tier_letters[] = {"N", "B", "A", "IB", "IA", "S"};
        auto tier_of_letters = [](const std::string& l) {
            for (int i = 0; i < 6; i++)
                if (l == tier_letters[i]) return i;
            return -1;
        };
        for (size_t i = 0; i + 1 < strs.size(); i++) {
            const std::string& k = strs[i];
            const std::string& label = strs[i + 1];
            if (k.rfind("PRESENT_", 0) != 0 || !code_of(label)) continue;
            // PRESENT_STAR_01_B_HALF, PRESENT_LICENSE_1_A_BRONZE, PRESENT_MISSION_2_IB, PRESENT_GOODWOOD_3_GOLD, ...
            std::vector<std::string> p;
            for (size_t a = 0, b; a <= k.size(); a = b + 1) {
                b = k.find('_', a);
                if (b == std::string::npos) b = k.size();
                p.push_back(k.substr(a, b - a));
            }
            int tier = 6;
            std::string what;
            if (p.size() >= 5 && p[1] == "STAR" && tier_of_letters(p[3]) >= 0) {
                tier = tier_of_letters(p[3]);
                what = p[4] == "HALF" ? "Half the stars" : "All the stars";
            } else if (p.size() >= 4 && p[1] == "LICENSE") {
                tier = std::clamp(atoi(p[2].c_str()), 0, 5);  // the B licence is taken in the Novice tier, and so on
                what = std::string("Licence ") + p[3] + (p.size() >= 5 && p[4] == "BRONZE" ? ": all tests bronze" : ": all tests gold");
            } else if (p.size() >= 4 && p[1] == "MISSION") {
                tier = std::clamp(atoi(p[2].c_str()) + 1, 0, 5);
                what = "Mission Races: all gold";
            } else if (p.size() >= 3 && p[1] == "GOODWOOD") {
                what = "Goodwood Festival of Speed " + p[2] + ": gold";
            } else if (p.size() >= 3 && p[1] == "X2014") {
                what = "Red Bull X2014";
            } else {
                continue;
            }
            out += "P\t" + std::to_string(tier) + "\t" + label + "\t" + what + "\n";
        }
    }
    const wstring tmp = cache_path() + L".tmp";
    if (!tpps::write_all(tmp, (const tpps::u8*)out.data(), out.size()) || !MoveFileExW(tmp.c_str(), cache_path().c_str(), MOVEFILE_REPLACE_EXISTING))
        return *err = L"gt6-career.txt couldn't be written next to the launcher.", false;
    return true;
}

bool load_cache() {
    tpps::Bytes b;
    if (!tpps::read_all(cache_path(), &b)) return false;
    std::map<int, Folder> folders;
    std::map<long long, wstring> events;
    std::vector<Prize> prizes;
    bool version_ok = false;
    std::string s(b.begin(), b.end());
    for (size_t a = 0; a < s.size();) {
        size_t e = s.find('\n', a);
        if (e == std::string::npos) e = s.size();
        std::vector<std::string> f;
        for (size_t x = a, y; x <= e; x = y + 1) {
            y = s.find('\t', x);
            if (y == std::string::npos || y > e) y = e;
            f.push_back(s.substr(x, y - x));
        }
        a = e + 1;
        if (f[0] == "V") version_ok = f.size() > 1 && atoi(f[1].c_str()) == kVersion;
        else if (f[0] == "F" && f.size() >= 7) {
            Folder d;
            d.id = atoi(f[1].c_str()), d.type = atoi(f[2].c_str()), d.star = atoi(f[3].c_str()), d.need_star = atoi(f[4].c_str());
            d.name = saves::from_utf8(f[6]);
            d.order = f.size() >= 8 && atoi(f[7].c_str()) ? atoi(f[7].c_str()) : 1 << 29;  // its first event's number
            folders[d.id] = d;
        } else if (f[0] == "E" && f.size() >= 4) {
            events[atoll(f[1].c_str())] = saves::from_utf8(f[3]);
        } else if (f[0] == "P" && f.size() >= 4) {
            const unsigned code = code_of(f[2]);
            if (code) prizes.push_back({std::clamp(atoi(f[1].c_str()), 0, 6), code, saves::from_utf8(f[3])});
        }
    }
    if (!version_ok || folders.empty()) return false;
    g_folders = std::move(folders);
    g_event_names = std::move(events);
    g_prizes = std::move(prizes);
    return true;
}

// Call while drawing: loads the cache, or starts making it from the game's files (the page is drawn again when done).
void ensure() {
    if (g_state != 0) return;
    if (load_cache()) {
        g_state = 2;
        return;
    }
    g_state = 1;
    std::thread([wnd = g_main] {
        wstring err;
        const bool ok = build_cache(&err) && load_cache();
        if (!ok && err.empty()) err = L"The game's event files couldn't be read.";
        g_error = err;
        g_state = ok ? 2 : 3;
        InvalidateRect(wnd, nullptr, FALSE);
    }).detach();
}
// Read the game's files again (the Prizes tab's "Read again" link)
void reread() {
    if (g_state == 1) return;
    DeleteFileW(cache_path().c_str());
    g_state = 0;
}

}  // namespace career
