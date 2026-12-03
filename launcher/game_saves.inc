// The Game saves page: shows the save, what it says about progress, and backups the player can make
// and restore. Included by gt6_launcher.cpp inside its anonymous namespace.
//
// The save lives in <hdd0>\home\00000001\savedata\<id>-GAME6 (the game's own second copy is -BKUP6).
// Its GT6_1.x files are compressed and encrypted, but each boot the game unpacks them to its cache
// folder (<hdd1>\caches\BCES01893): tmp_save_work.dat (the profile) and game<nn>.db (SQLite, with event
// records). Those are only scrambled by a fixed stream (see kStream), so progress is read from there.
// Only PARAM.SFO can be read from a backup, so a backup made here also keeps a summary in backup.ini.
//
// Nothing here writes the save except do_restore(), and that first makes a checked backup.

namespace saves {

typedef unsigned char u8;
typedef std::vector<u8> Bytes;

// ---- reading files -------------------------------------------------------------------------------
Bytes read_all(const wstring& path) {
    Bytes out;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return out;
    LARGE_INTEGER size{};
    GetFileSizeEx(f, &size);
    if (size.QuadPart > 0 && size.QuadPart < (1 << 28)) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr)) got = 0;
        out.resize(got);
    }
    CloseHandle(f);
    return out;
}
unsigned be32(const u8* p) { return (unsigned)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
unsigned le32(const u8* p) { return (unsigned)p[3] << 24 | p[2] << 16 | p[1] << 8 | p[0]; }
long long be_int(const u8* p, int n) {
    unsigned long long v = 0;
    for (int i = 0; i < n; i++) v = v << 8 | p[i];
    return (long long)v;
}
wstring from_utf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
std::string to_utf8(const wstring& s) {
    int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
    std::string o(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &o[0], n, nullptr, nullptr);
    return o;
}
wstring with_commas(long long v) {
    wstring s = std::to_wstring(v < 0 ? -v : v);
    for (int i = (int)s.size() - 3; i > 0; i -= 3) s.insert(i, L",");
    return v < 0 ? L"-" + s : s;
}
wstring date_text(const FILETIME& t) {
    FILETIME lt;
    SYSTEMTIME st;
    if (!t.dwHighDateTime && !t.dwLowDateTime) return L"unknown";
    FileTimeToLocalFileTime(&t, &lt);
    FileTimeToSystemTime(&lt, &st);
    static const wchar_t* const mon[] = {L"Jan", L"Feb", L"Mar", L"Apr", L"May", L"Jun", L"Jul", L"Aug", L"Sep", L"Oct", L"Nov", L"Dec"};
    wchar_t b[64];
    swprintf(b, 64, L"%d %s %d, %02d:%02d", st.wDay, mon[st.wMonth - 1], st.wYear, st.wHour, st.wMinute);
    return b;
}
FILETIME file_time(const wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    FILETIME none{};
    return GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) ? a.ftLastWriteTime : none;
}

// ---- PARAM.SFO: the save's own summary, as "Days Elapsed: 3\nCredits: 17,420\nCurrent Car: ..." ------
struct Summary {
    bool ok = false;
    wstring days, credits, car;
};
Summary read_summary(const wstring& dir) {
    Summary s;
    Bytes b = read_all(dir + L"\\PARAM.SFO");
    if (b.size() < 20 || memcmp(b.data(), "\0PSF", 4)) return s;
    unsigned keys = le32(&b[8]), vals = le32(&b[12]), count = le32(&b[16]);
    for (unsigned i = 0; i < count && 20 + (size_t)i * 16 + 16 <= b.size(); i++) {
        const u8* e = &b[20 + i * 16];
        size_t k = (size_t)keys + (e[0] | e[1] << 8);
        size_t len = le32(e + 4), v = (size_t)vals + le32(e + 12);
        if (k >= b.size() || v + len > b.size()) continue;
        if (strncmp((const char*)&b[k], "DETAIL", b.size() - k)) continue;
        // the labels follow the game's language, so go by line
        std::string text((const char*)&b[v], strnlen((const char*)&b[v], len));
        std::vector<wstring> lines;
        size_t p = 0;
        while (p <= text.size()) {
            size_t q = text.find('\n', p);
            if (q == std::string::npos) q = text.size();
            std::string l = text.substr(p, q - p);
            size_t c = l.find(": ");
            lines.push_back(trim(from_utf8(c == std::string::npos ? l : l.substr(c + 2))));
            p = q + 1;
        }
        if (lines.size() >= 3) {
            s.ok = true;
            s.days = lines[0];
            s.credits = lines[1];
            s.car = lines[2];
        }
    }
    return s;
}

// ---- progress --------------------------------------------------------------------------------------
// The game's cache files are XORed with one fixed byte stream: four registers of 17, 19, 23 and 29 bits,
// each rotated right 8 bits per byte (GT6's own function at 0x00ac5198). This is that stream's start state.
void unscramble(Bytes& b) {
    unsigned r0 = 0x76c4, r1 = 0x47336, r2 = 0x13c6a, r3 = 0xab8f7fe;
    for (auto& c : b) {
        c ^= (u8)(r0 ^ r1 ^ r2 ^ r3);
        r0 = r0 >> 8 | (r0 & 255) << 9;
        r1 = r1 >> 8 | (r1 & 255) << 11;
        r2 = r2 >> 8 | (r2 & 255) << 15;
        r3 = r3 >> 8 | (r3 & 255) << 21;
    }
}

struct Progress {
    bool ok = false;
    FILETIME when{};
    long long cash = 0, days = 0, prize = 0, spent = 0, secs = 0, b_secs = 0;
    long long races = 0, wins = 0, b_races = 0, b_wins = 0, tuning = 0, photos = 0, stockyard = 0, best_wins = 0;
    unsigned current_car = 0, far_car = 0, win_car = 0, speed_car = 0;  // garage ids
    std::string best_track;
    double km = 0, b_km = 0, fuel = 0, best_km = 0, best_speed = 0, best_track_km = 0;
    std::string fav_tuner;
    int fav_cars = 0;
    std::string licence;
    int ev_played = 0, ev_finished = 0, ev_won = 0, stars = 0, tracks = 0, cars = 0, paints = 0, gear = 0;
};
std::map<std::string, long long> g_flags;  // tutorial milestones: non-zero once reached

// tmp_save_work.dat: after a 16 byte header, a walk of tagged values ending in a table of names.
// A key (tag 7) is followed by its value, which may itself be a name.
bool read_profile(const Bytes& s, Progress* out) {
    if (s.size() < 32 || s[0x10] != 0x0e) return false;
    size_t table = (size_t)be32(&s[0x11]) + 0x10;
    if (table + 2 >= s.size()) return false;
    auto read_id = [&](size_t* p, size_t end) -> int {
        if (*p >= end) return -1;
        int v = s[*p];
        if (v < 0x80) {
            (*p)++;
            return v;
        }
        if (*p + 1 >= end) return -1;
        v = (v << 8 | s[*p + 1]) & 0x7fff;
        *p += 2;
        return v;
    };
    size_t p = table;
    int count = read_id(&p, s.size());
    if (count <= 0) return false;
    std::vector<std::string> names;
    for (int i = 0; i < count && p < s.size(); i++) {
        size_t n = s[p++];
        if (p + n > s.size()) return false;
        names.emplace_back((const char*)&s[p], n);
        p += n;
    }
    auto name_of = [&](int id) -> std::string { return id >= 0 && id < (int)names.size() ? names[id] : std::string(); };
    auto wanted = [](const std::string& k) {
        static const std::set<std::string> w = {"cash", "gameday", "total_prize", "total_pay", "total_aspec_race_complete", "total_aspec_win", "total_aspec_time",
                                                "total_bspec_race_complete", "total_bspec_win", "total_bspec_time", "total_tuning_cost", "total_photo_count", "garage_stockyard_carcount"};
        return w.count(k) != 0;
    };
    p = 0x10;
    std::string key, best_of;  // best_of: which max_*_car its "record" belongs to
    bool have_key = false, flags_on = false;
    std::map<std::string, long long> nums;
    while (p < table) {
        u8 t = s[p++];
        long long iv = 0;
        double fv = 0;
        std::string sv;
        bool is_num = false, is_float = false, is_name = false;
        switch (t) {
        case 0: case 0xa: case 0xb: break;
        case 1: case 0x10:
            if (p + 1 > table) return false;
            iv = (signed char)s[p];
            p += 1;
            is_num = true;
            break;
        case 2: case 0x11:
            if (p + 2 > table) return false;
            iv = (short)be_int(&s[p], 2);
            p += 2;
            is_num = true;
            break;
        case 3: case 8: case 9: case 0xc: case 0xe:
            if (p + 4 > table) return false;
            iv = (t == 3 ? (long long)(int)be32(&s[p]) : (long long)be32(&s[p]));
            p += 4;
            is_num = true;
            break;
        case 5: {
            if (p + 4 > table) return false;
            unsigned u = be32(&s[p]);
            float f;
            memcpy(&f, &u, 4);
            fv = f;
            p += 4;
            is_float = true;
            break;
        }
        case 4: case 0xd: case 0xf:
            if (p + 8 > table) return false;
            iv = be_int(&s[p], 8);
            p += 8;
            is_num = true;
            break;
        case 6: {
            if (p + 4 > table) return false;
            size_t n = be32(&s[p]);
            p += 4;
            if (n > table - p) return false;
            // the current car's garage record, after 8 bytes; its id is at +0x60 as in the garage file
            if (key == "garage" && !out->current_car && n >= 8 + 0x64) out->current_car = be32(&s[p + 8 + 0x60]);
            p += n;
            break;
        }
        case 7: {
            int id = read_id(&p, table);
            if (id < 0) return false;
            sv = name_of(id);
            is_name = true;
            break;
        }
        default: return false;  // not a tag we know: don't guess at the rest
        }
        if (have_key) {
            have_key = false;
            if (key == "tutorial") flags_on = true;
            if (key == "quest_list") flags_on = false;
            if (is_num && flags_on) g_flags[key] = iv;
            if (is_name && key == "career_mode_license" && out->licence.empty()) out->licence = sv;
            if (is_float && key == "total_aspec_running_km") out->km = fv;
            if (is_float && key == "total_bspec_running_km") out->b_km = fv;
            if (is_float && key == "total_gas_consumption") out->fuel = fv;
            if (key == "max_distance_car" || key == "max_win_car" || key == "max_speed_car") best_of = key;
            if (key == "code" && is_num && !best_of.empty()) (best_of == "max_distance_car" ? out->far_car : best_of == "max_win_car" ? out->win_car : out->speed_car) = (unsigned)iv;
            if (key == "record" && !best_of.empty() && (is_num || is_float)) {
                if (best_of == "max_distance_car") out->best_km = fv / 1000;
                else if (best_of == "max_win_car") out->best_wins = iv;
                else out->best_speed = fv;
                best_of.clear();
            }
            if (is_num && wanted(key) && !nums.count(key)) nums[key] = iv;
        } else if (is_name) {
            key = sv;
            have_key = true;
        }
    }
    if (!nums.count("cash")) return false;
    out->cash = nums["cash"];
    out->days = nums["gameday"];
    out->prize = nums["total_prize"];
    out->spent = nums["total_pay"];
    out->races = nums["total_aspec_race_complete"];
    out->wins = nums["total_aspec_win"];
    out->secs = nums["total_aspec_time"];
    out->b_races = nums["total_bspec_race_complete"];
    out->b_wins = nums["total_bspec_win"];
    out->b_secs = nums["total_bspec_time"];
    out->tuning = nums["total_tuning_cost"];
    out->photos = nums["total_photo_count"];
    out->stockyard = nums["garage_stockyard_carcount"];
    return true;
}

// Just enough of SQLite to read whole tables: each row is {rowid, then its columns as numbers or text}.
struct Cell {
    long long num = 0;
    std::string text;
    bool is_text = false;
};
struct Db {
    const Bytes& b;
    size_t page = 0;
    unsigned usable = 0;
    explicit Db(const Bytes& data) : b(data) {
        if (b.size() < 100 || memcmp(b.data(), "SQLite format 3", 15)) return;
        page = b[16] << 8 | b[17];
        if (page == 1) page = 65536;
        usable = page ? (unsigned)page - b[20] : 0;
    }
    bool varint(size_t& i, size_t end, unsigned long long* v) const {
        *v = 0;
        for (int k = 0; k < 9; k++) {
            if (i >= end) return false;
            u8 c = b[i++];
            if (k == 8) {
                *v = *v << 8 | c;
                return true;
            }
            *v = *v << 7 | (c & 0x7f);
            if (!(c & 0x80)) return true;
        }
        return false;
    }
    bool cell(size_t base, size_t c, std::vector<Cell>* row) const {
        size_t i = base + c, end = base + page;
        unsigned long long len, rowid;
        if (!varint(i, end, &len) || !varint(i, end, &rowid)) return false;
        Bytes pay;
        unsigned X = usable - 35;
        if (len <= X) {
            if (i + len > end) return false;
            pay.assign(b.begin() + i, b.begin() + i + (size_t)len);
        } else {
            size_t M = ((usable - 12) * 32 / 255) - 23, K = M + ((size_t)len - M) % (usable - 4), loc = K <= X ? K : M;
            if (i + loc + 4 > end) return false;
            pay.assign(b.begin() + i, b.begin() + i + loc);
            unsigned next = be32(&b[i + loc]);
            int guard = 0;
            while (next && pay.size() < len && guard++ < 4096) {
                size_t at = (size_t)(next - 1) * page;
                if (at + page > b.size()) return false;
                next = be32(&b[at]);
                pay.insert(pay.end(), b.begin() + at + 4, b.begin() + at + usable);
            }
            if (pay.size() < len) return false;
            pay.resize((size_t)len);
        }
        Db sub(pay);
        size_t j = 0;
        unsigned long long hl;
        if (!sub.varint(j, pay.size(), &hl) || hl > pay.size()) return false;
        std::vector<unsigned long long> types;
        while (j < hl) {
            unsigned long long t;
            if (!sub.varint(j, (size_t)hl, &t)) return false;
            types.push_back(t);
        }
        Cell id;
        id.num = (long long)rowid;
        row->push_back(id);
        size_t q = (size_t)hl;
        for (auto t : types) {
            Cell v;
            size_t n = t == 7 ? 8 : t <= 4 ? (size_t)t : t == 5 ? 6 : t == 6 ? 8 : t >= 12 ? (size_t)((t - 12) / 2) : 0;
            if (q + n > pay.size()) return false;
            if (t >= 1 && t <= 6) {
                v.num = be_int(&pay[q], (int)n);
                int bits = (int)n * 8;
                if (bits < 64 && (v.num >> (bits - 1)) & 1) v.num -= 1LL << bits;
            } else if (t == 9) {
                v.num = 1;
            } else if (t >= 13 && (t & 1)) {
                v.is_text = true;
                v.text.assign((const char*)pay.data() + q, n);
            }
            q += n;
            row->push_back(v);
        }
        return true;
    }
    void rows(unsigned root, const std::function<void(const std::vector<Cell>&)>& fn, int depth = 0) const {
        if (!page || !root || depth > 16) return;
        size_t base = (size_t)(root - 1) * page, o = root == 1 ? 100 : 0;
        if (base + page > b.size()) return;
        u8 type = b[base + o];
        unsigned n = b[base + o + 3] << 8 | b[base + o + 4];
        size_t ptrs = base + o + (type == 5 ? 12 : 8);
        for (unsigned i = 0; i < n && ptrs + 2 * i + 2 <= base + page; i++) {
            size_t c = b[ptrs + 2 * i] << 8 | b[ptrs + 2 * i + 1];
            if (type == 5) {
                if (base + c + 4 <= b.size()) rows(be32(&b[base + c]), fn, depth + 1);
            } else if (type == 13) {
                std::vector<Cell> row;
                if (cell(base, c, &row)) fn(row);
            }
        }
        if (type == 5) rows(be32(&b[base + o + 8]), fn, depth + 1);
    }
    unsigned table_root(const char* name) const {
        unsigned root = 0;
        rows(1, [&](const std::vector<Cell>& r) {  // sqlite_master: rowid, type, name, tbl_name, rootpage, sql
            if (r.size() >= 5 && r[1].text == "table" && r[2].text == name) root = (unsigned)r[4].num;
        });
        return root;
    }
};
void read_database(const Bytes& b, Progress* out) {
    Db db(b);
    if (!db.page) return;
    // t_event_record: event_id, event_type, folder_id, category, result, eval_type, best_record, star_num, is_online
    // A row exists once an event has been opened; result is the finishing place from 0, -1 if not finished.
    db.rows(db.table_root("t_event_record"), [&](const std::vector<Cell>& r) {
        if (r.size() < 10) return;
        out->ev_played++;
        if (r[5].num >= 0) out->ev_finished++;
        if (r[5].num == 0) out->ev_won++;
        out->stars += (int)std::max(0LL, r[8].num);
    });
    db.rows(db.table_root("t_paint"), [&](const std::vector<Cell>& r) {  // rowid, paint_id, category, type, tuner_id, hue, count, ...
        if (r.size() >= 7) out->paints += (int)r[6].num;
    });
    db.rows(db.table_root("t_racing_gear"), [&](const std::vector<Cell>& r) {  // rowid, type, code, count, ...
        if (r.size() >= 4) out->gear += (int)r[3].num;
    });
    db.rows(db.table_root("t_racing_gear2"), [&](const std::vector<Cell>&) { out->gear++; });
    db.rows(db.table_root("t_key_value"), [&](const std::vector<Cell>& r) {  // rowid, category, key, value
        if (r.size() < 4) return;
        if (r[1].text == "course_mileage") {
            out->tracks++;
            if (atof(r[3].text.c_str()) > out->best_track_km) {
                out->best_track_km = atof(r[3].text.c_str());
                out->best_track = r[2].text;
            }
        }
        // favourite_tuner counts cars by dealership
        if (r[1].text == "favorite_tuner" && atoi(r[3].text.c_str()) > out->fav_cars) {
            out->fav_cars = atoi(r[3].text.c_str());
            out->fav_tuner = r[2].text;
        }
    });
}
// garage<nn>.dat: "GARG", a 32 byte header with the record size at +8, then records. Each car has several
// records, all with its garage id at +0x60.
int count_cars(const Bytes& g) {
    if (g.size() < 32 || memcmp(g.data(), "GARG", 4)) return 0;
    size_t size = be32(&g[8]);
    if (size < 0x64 || size > 65536) return 0;
    std::set<unsigned> ids;
    for (size_t p = 32; p + size <= g.size(); p += size)
        if (std::any_of(g.begin() + p, g.begin() + p + size, [](u8 c) { return c != 0; })) ids.insert(be32(&g[p + 0x60]));
    return (int)ids.size();
}
wstring newest_match(const wstring& dir, const wchar_t* pattern) {
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return L"";
    wstring best;
    FILETIME bt{};
    do {
        if (CompareFileTime(&d.ftLastWriteTime, &bt) > 0) {
            bt = d.ftLastWriteTime;
            best = dir + L"\\" + d.cFileName;
        }
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return best;
}
Progress read_progress() {
    Progress p;
    g_flags.clear();
    wstring cache = folder_of(g_cfg[L"hdd0"]) + L"\\dev_hdd1\\caches\\BCES01893";
    Bytes s = read_all(cache + L"\\tmp_save_work.dat");
    if (s.empty()) return p;
    unscramble(s);
    if (!read_profile(s, &p)) {
        g_flags.clear();
        return p;
    }
    p.ok = true;
    p.when = file_time(cache + L"\\tmp_save_work.dat");
    wstring dbp = newest_match(cache, L"game*.db");
    if (dbp.empty()) dbp = cache + L"\\tmp_db_work.dat";
    Bytes d = read_all(dbp);
    if (!d.empty()) {
        unscramble(d);
        read_database(d, &p);
    }
    wstring gp = newest_match(cache, L"garage0*.dat");
    if (gp.empty()) gp = cache + L"\\tmp_garage_work.dat";
    Bytes g = read_all(gp);
    if (!g.empty()) {
        unscramble(g);
        p.cars = count_cars(g);
    }
    return p;
}

// ---- backups ---------------------------------------------------------------------------------------
struct Backup {
    wstring path, title, detail;
    Summary sum;
    FILETIME saved{};
    bool ours = false, complete = false;
    std::vector<wstring> dirs;
};
Progress g_prog;
Summary g_cur, g_slot;
FILETIME g_cur_time, g_slot_time;
int g_section;  // 0 Game Saves, 1 Game Progress
std::vector<Backup> g_list;
wstring g_message;
bool g_message_bad;

wstring home_dir() { return g_cfg[L"hdd0"] + L"\\home\\00000001"; }
wstring live_dir() { return home_dir() + L"\\savedata"; }
wstring backups_dir() { return home_dir() + L"\\save_backups"; }

bool ends_with(const wstring& s, const wchar_t* e) {
    size_t n = wcslen(e);
    return s.size() >= n && !s.compare(s.size() - n, n, e);
}
// GT6's save folders in a savedata folder (an RPCS3 one holds other games' saves too)
std::vector<wstring> gt6_dirs(const wstring& root) {
    std::vector<wstring> out;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        wstring n = d.cFileName;
        if ((d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && (ends_with(n, L"-GAME6") || ends_with(n, L"-BKUP6"))) out.push_back(n);
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return out;
}
std::vector<wstring> files_in(const wstring& dir) {
    std::vector<wstring> out;
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &d);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(d.cFileName);
    } while (FindNextFileW(h, &d));
    FindClose(h);
    return out;
}
// The game can't load a save without its data, so an interrupted copy doesn't count.
bool save_complete(const wstring& dir) {
    Bytes sfo = read_all(dir + L"\\PARAM.SFO");
    if (sfo.empty()) return false;
    for (const wchar_t* f : {L"GT6_1.0", L"GT6_1.1", L"GT6_1.2", L"GT6_1.3"}) {
        WIN32_FILE_ATTRIBUTE_DATA a;
        if (!GetFileAttributesExW((dir + L"\\" + f).c_str(), GetFileExInfoStandard, &a) || (!a.nFileSizeLow && !a.nFileSizeHigh)) return false;
    }
    return true;
}
Backup describe(const wstring& root, const wstring& title, bool ours) {
    Backup b;
    b.path = root;
    b.title = title;
    b.ours = ours;
    b.dirs = gt6_dirs(root);
    for (auto& d : b.dirs)
        if (ends_with(d, L"-GAME6")) {
            b.sum = read_summary(root + L"\\" + d);
            b.saved = file_time(root + L"\\" + d + L"\\PARAM.SFO");
            b.complete = save_complete(root + L"\\" + d);
        }
    return b;
}
void reload() {
    g_saves_loaded = true;
    g_list.clear();
    std::vector<wstring> live = gt6_dirs(live_dir());
    g_cur = g_slot = Summary();
    g_cur_time = FILETIME{};
    for (auto& d : live) {
        if (ends_with(d, L"-GAME6")) {
            g_cur = read_summary(live_dir() + L"\\" + d);
            g_cur_time = file_time(live_dir() + L"\\" + d + L"\\PARAM.SFO");
        } else {
            g_slot = read_summary(live_dir() + L"\\" + d);
            g_slot_time = file_time(live_dir() + L"\\" + d + L"\\PARAM.SFO");
        }
    }
    g_prog = read_progress();

    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((backups_dir() + L"\\*").c_str(), &d);
    std::vector<Backup> ours;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wstring n = d.cFileName;
            if (!(d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n[0] == L'.' || ends_with(n, L".partial")) continue;
            wstring root = backups_dir() + L"\\" + n;
            Backup b = describe(root, n, true);
            // "label=...", "detail=...": written by make_backup()
            Bytes ini = read_all(root + L"\\backup.ini");
            std::string text(ini.begin(), ini.end());
            size_t p = 0;
            while (p < text.size()) {
                size_t q = text.find('\n', p);
                if (q == std::string::npos) q = text.size();
                std::string l = text.substr(p, q - p);
                if (!l.compare(0, 6, "label=")) b.title = trim(from_utf8(l.substr(6)));
                else if (!l.compare(0, 7, "detail=")) b.detail = trim(from_utf8(l.substr(7)));
                p = q + 1;
            }
            b.saved = file_time(root);
            ours.push_back(std::move(b));
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
    std::sort(ours.begin(), ours.end(), [](const Backup& a, const Backup& b) { return CompareFileTime(&a.saved, &b.saved) > 0; });
    g_list = std::move(ours);

    wstring cheats = home_dir() + L"\\savedata_before_cheats";
    if (dir_exists(cheats)) {
        Backup b = describe(cheats, L"Before cheats were first turned on", false);
        if (!b.dirs.empty()) g_list.push_back(std::move(b));
    }
    wstring rpcs3 = g_cfg[L"hdd0_read"] + L"\\home\\00000001\\savedata";
    if (dir_exists(rpcs3)) {
        Backup b = describe(rpcs3, L"Your original RPCS3 save", false);
        if (!b.dirs.empty()) g_list.push_back(std::move(b));
    }
}

bool same_file(const wstring& a, const wstring& b) {
    Bytes x = read_all(a), y = read_all(b);
    return x.size() == y.size() && x == y;
}
void remove_tree(const wstring& dir) {
    WIN32_FIND_DATAW d;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &d);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            wstring n = d.cFileName;
            if (n == L"." || n == L"..") continue;
            wstring p = dir + L"\\" + n;
            if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_tree(p);
            else DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &d));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}
// Copies each save folder from one savedata folder to another and reads every file back.
bool copy_checked(const wstring& from, const wstring& to, const std::vector<wstring>& dirs) {
    CreateDirectoryW(to.c_str(), nullptr);
    for (auto& d : dirs) {
        wstring src = from + L"\\" + d, dst = to + L"\\" + d;
        if (!CreateDirectoryW(dst.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        std::vector<wstring> files = files_in(src);
        if (files.empty()) return false;
        for (auto& f : files) {
            wstring a = src + L"\\" + f, b = dst + L"\\" + f;
            if (!CopyFileW(a.c_str(), b.c_str(), FALSE) || !same_file(a, b)) return false;
        }
    }
    return true;
}
wstring progress_line(const Summary& s) {
    if (!s.ok) return L"No summary in this save";
    return L"Day " + s.days + L"  ·  " + s.credits + L" credits  ·  " + s.car;
}
// The progress details come from the last time the game ran, so they can be behind the save itself.
bool progress_matches_save() {
    if (!g_prog.ok || !g_cur.ok) return false;
    wstring cr;
    for (wchar_t c : g_cur.credits)
        if (iswdigit(c)) cr += c;
    return !cr.empty() && _wtoi64(cr.c_str()) == g_prog.cash && _wtoi64(g_cur.days.c_str()) == g_prog.days;
}
wstring progress_detail(const Progress& p) {
    wchar_t b[160];
    swprintf(b, 160, L"Races finished %lld  \u00b7  Wins %lld  \u00b7  Stars %d", p.races, p.wins, p.stars);
    return b;
}
bool make_backup(const wstring& label, wstring* err) {
    std::vector<wstring> dirs = gt6_dirs(live_dir());
    if (dirs.empty()) {
        *err = L"There's no save to back up yet.";
        return false;
    }
    CreateDirectoryW(backups_dir().c_str(), nullptr);
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[64];
    swprintf(name, 64, L"%04d-%02d-%02d %02d.%02d.%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    wstring dst = backups_dir() + L"\\" + name, tmp = dst + L".partial";
    remove_tree(tmp);
    if (!copy_checked(live_dir(), tmp, dirs)) {
        remove_tree(tmp);
        *err = L"Copying the save failed, so no backup was made. Your save was not touched.";
        return false;
    }
    std::string ini = "label=" + to_utf8(label) + "\n";
    if (progress_matches_save()) ini += "detail=" + to_utf8(progress_detail(g_prog)) + "\n";
    FILE* f = _wfopen((tmp + L"\\backup.ini").c_str(), L"wb");
    if (f) {
        fwrite(ini.data(), 1, ini.size(), f);
        fclose(f);
    }
    if (!MoveFileW(tmp.c_str(), dst.c_str())) {
        remove_tree(tmp);
        *err = L"Finishing the backup failed. Your save was not touched.";
        return false;
    }
    return true;
}
bool do_restore(const Backup& b, wstring* err) {
    if (!b.complete) {
        *err = L"This backup is incomplete, so it can't be restored.";
        return false;
    }
    if (!make_backup(L"Before restoring: " + b.title, err)) return false;
    // staged beside savedata rather than in it, where the game could mistake it for a save
    wstring stage = home_dir() + L"\\save_restore_tmp", old = home_dir() + L"\\save_restore_old";
    remove_tree(stage);
    remove_tree(old);
    if (!copy_checked(b.path, stage, b.dirs)) {
        remove_tree(stage);
        *err = L"Copying the backup failed. Your save was not touched.";
        return false;
    }
    CreateDirectoryW(old.c_str(), nullptr);
    CreateDirectoryW(live_dir().c_str(), nullptr);
    std::vector<wstring> moved, placed;
    bool ok = true;
    for (auto& d : b.dirs) {
        wstring live = live_dir() + L"\\" + d;
        if (dir_exists(live)) {
            if (!MoveFileW(live.c_str(), (old + L"\\" + d).c_str())) {
                ok = false;
                break;
            }
            moved.push_back(d);
        }
        if (!MoveFileW((stage + L"\\" + d).c_str(), live.c_str())) {
            ok = false;
            break;
        }
        placed.push_back(d);
    }
    if (!ok) {
        for (auto& d : placed) MoveFileW((live_dir() + L"\\" + d).c_str(), (stage + L"\\" + d).c_str());
        for (auto& d : moved) MoveFileW((old + L"\\" + d).c_str(), (live_dir() + L"\\" + d).c_str());
        remove_tree(stage);
        remove_tree(old);
        *err = L"Something had the save open, so it was put back as it was. Close it and try again.";
        return false;
    }
    remove_tree(stage);
    remove_tree(old);
    return true;
}
void delete_backup(const Backup& b) {  // to the Recycle Bin
    wstring from = b.path;
    from.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.hwnd = g_main;
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT;
    SHFileOperationW(&op);
}
// The game must not be writing the save underneath us: this launcher's game, or one started another way.
bool game_is_running() {
    if (g_game) return true;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    bool found = false;
    for (BOOL more = Process32FirstW(snap, &e); more && !found; more = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, L"GT6.exe")) continue;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, e.th32ProcessID);
        wchar_t path[MAX_PATH];
        DWORD n = MAX_PATH;
        if (!p) found = true;  // can't tell, so assume it's ours
        else {
            if (QueryFullProcessImageNameW(p, 0, path, &n) && !_wcsicmp(path, g_cfg[L"gt6_exe"].c_str())) found = true;
            CloseHandle(p);
        }
    }
    CloseHandle(snap);
    return found;
}
void say(const wstring& s, bool bad = false) {
    g_message = s;
    g_message_bad = bad;
    reload();
    InvalidateRect(g_main, nullptr, FALSE);
}
bool blocked_by_game() {
    if (!game_is_running()) return false;
    ask(L"The game is running", L"Close the game first, so nothing changes the save while it's being copied.", L"OK", L"", nullptr);
    return true;
}

// ---- the page --------------------------------------------------------------------------------------
wstring time_text(long long secs) {
    wchar_t b[32];
    if (secs >= 3600) swprintf(b, 32, L"%lld h %lld min", secs / 3600, secs % 3600 / 60);
    else swprintf(b, 32, L"%lld min", secs / 60);
    return b;
}
void stat_tile(float x, float y, float w, const wstring& label, const wstring& value, const wstring& sub = L"") {
    const float h = sub.empty() ? 62 : 80;
    rrect(x, y, w, h, 10, C_CARD);
    text(label, x + 14, y + 8, w - 24, 18, F_SMALL, C_MUTED);
    text(value, x + 14, y + 28, w - 24, 24, F_VALUE, C_TEXT);
    if (!sub.empty()) text(sub, x + 14, y + 54, w - 24, 18, F_SMALL, C_MUTED);
}
long long flag(const char* name) {
    auto it = g_flags.find(name);
    return it == g_flags.end() ? 0 : it->second;
}
float draw_career(float x, float y) {
    struct Tier {
        const char* code;
        const wchar_t* name;
        const char* done;
    };
    static const Tier tiers[] = {{"N", L"Novice", "complete_career_n"},          {"B", L"National B", "complete_career_b"},
                                 {"A", L"National A", "complete_career_a"},      {"IB", L"International B", "complete_career_ib"},
                                 {"IA", L"International A", "complete_career_ia"}, {"S", L"Super", "complete_career_s"}};
    const float gap = 8, w = (kCW - gap * 5) / 6, h = 62;
    for (int i = 0; i < 6; i++) {
        float tx = x + i * (w + gap);
        bool done = flag(tiers[i].done) != 0, cur = g_prog.licence == tiers[i].code;
        rrect(tx, y, w, h, 10, cur ? C_CARD_HI : C_CARD);
        if (cur) rrect_line(tx, y, w, h, 10, C_ACCENT);
        text(tiers[i].name, tx + 10, y + 8, w - 16, 20, F_SMALL, done || cur ? C_TEXT : C_MUTED);
        circle(tx + 15, y + 42, 4, done ? C_GREEN : cur ? C_ACCENT : C_DIM);
        text(done ? L"Complete" : cur ? L"You're here" : L"Not yet", tx + 24, y + 32, w - 30, 20, F_SMALL, done ? C_GREEN : cur ? C_TEXT : C_DIM);
    }
    return y + h;
}
float draw_modes(float x, float y) {
    struct Mode {
        const wchar_t* name;
        const wchar_t* status;
        bool on;
    };
    wchar_t goodwood[32], auto_shop[32];
    int gw = 0, shop = 0;
    for (const char* n : {"open_goodwood_0", "open_goodwood_1", "open_goodwood_2", "open_goodwood_3", "open_goodwood_4"}) gw += flag(n) != 0;
    for (const char* n : {"gtauto_open", "gtauto_open_tune", "gtauto_open_custom", "gtauto_open_gear", "gtauto_open_paint", "gtauto_open_pit"}) shop += flag(n) != 0;
    swprintf(goodwood, 32, L"%d of 5 open", gw);
    swprintf(auto_shop, 32, L"%d of 6 open", shop);
    const Mode modes[] = {
        {L"Licence tests", flag("open_b_license") ? L"Unlocked" : L"Not yet", flag("open_b_license") != 0},
        {L"Mission races", flag("open_mission_race") ? L"Unlocked" : L"Not yet", flag("open_mission_race") != 0},
        {L"Coffee breaks", flag("open_coffee_break") ? L"Unlocked" : L"Not yet", flag("open_coffee_break") != 0},
        {L"One-make races", flag("open_onemake_race") ? L"Unlocked" : L"Not yet", flag("open_onemake_race") != 0},
        {L"Goodwood", goodwood, gw != 0},
        {L"GT Auto", auto_shop, shop != 0},
        {L"Senna tribute", flag("senna_tribute") ? L"Reached" : L"Not yet", flag("senna_tribute") != 0},
        {L"Career finished", flag("complete_career_s") ? L"Yes" : L"Not yet", flag("complete_career_s") != 0},
    };
    const float gap = 8, w = (kCW - gap) / 2, h = 38;
    int i = 0;
    for (auto& m : modes) {
        float mx = x + (i % 2) * (w + gap), my = y + (i / 2) * (h + 6);
        rrect(mx, my, w, h, 8, C_CARD);
        text(m.name, mx + 14, my, w * 0.55f, h, F_BODY, C_TEXT);
        circle(mx + w - 110, my + h / 2, 4, m.on ? C_GREEN : C_DIM);
        text(m.status, mx + w - 100, my, 92, h, F_SMALL, m.on ? C_TEXT : C_MUTED);
        i++;
    }
    return y + ((i + 1) / 2) * (h + 6) - 6;
}
float draw_backups(float x, float y) {
    if (g_list.empty()) {
        rrect(x, y, kCW, 54, 10, C_CARD);
        text(L"No backups yet. Press Back up now to make one.", x + 16, y, kCW - 32, 54, F_BODY, C_MUTED);
        return y + 54;
    }
    for (size_t i = 0; i < g_list.size(); i++) {
        const Backup& b = g_list[i];
        const float h = b.detail.empty() ? 62 : 80, bw = b.ours ? 158 : 88;
        rrect(x, y, kCW, h, 10, C_CARD);
        text(b.title, x + 16, y + 8, kCW - bw - 40, 22, F_BODY_B, C_TEXT);
        wstring line2 = date_text(b.saved) + L"  ·  " + progress_line(b.sum);
        text(line2, x + 16, y + 32, kCW - bw - 40, 20, F_SMALL, C_MUTED);
        if (!b.detail.empty()) text(b.detail, x + 16, y + 52, kCW - bw - 40, 20, F_SMALL, C_MUTED);
        float by = y + (h - 34) / 2;
        if (b.complete) {
            wstring path = b.path;
            button(L"Restore", x + kCW - bw - 8, by, 80, 34, [path] {
                if (blocked_by_game()) return;
                for (auto& e : g_list)
                    if (e.path == path) {
                        wstring msg = L"Your save now: " + progress_line(g_cur) + L"\n\nThis backup: " + progress_line(e.sum) +
                                      L"\n\nYour save is backed up first, so you can come back to it.";
                        ask(L"Restore this backup?", msg, L"Restore", L"Cancel", [path] {
                            for (auto& r : g_list)
                                if (r.path == path) {
                                    wstring err;
                                    Backup copy = r;
                                    if (do_restore(copy, &err)) say(L"Restored \"" + copy.title + L"\". Your previous save is in the list below.");
                                    else say(err, true);
                                    return;
                                }
                        });
                        return;
                    }
            });
        } else {
            rrect(x + kCW - bw - 8, by + 5, 80, 24, 12, C_CTRL);
            text(L"Incomplete", x + kCW - bw - 8, by + 5, 80, 24, F_SMALL, C_AMBER, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        if (b.ours) {
            wstring path = b.path, title = b.title;
            button(L"Delete", x + kCW - 78, by, 66, 34, [path, title] {
                ask(L"Delete this backup?", title + L"\n\nIt goes to the Recycle Bin.", L"Delete", L"Cancel", [path] {
                    for (auto& r : g_list)
                        if (r.path == path) {
                            Backup copy = r;
                            delete_backup(copy);
                            say(L"Backup moved to the Recycle Bin.");
                            return;
                        }
                });
            });
        }
        y += h + 8;
    }
    return y - 8;
}

}  // namespace saves

wstring licence_name(const std::string& code) {
    static const std::map<std::string, const wchar_t*> names = {{"N", L"Novice"}, {"B", L"National B"}, {"A", L"National A"}, {"IB", L"International B"}, {"IA", L"International A"}, {"S", L"Super"}};
    auto it = names.find(code);
    return it == names.end() ? L"-" : it->second;
}
void draw_save_section(float x, float y) {
    using namespace saves;
    const float gap = 10, tw = (kCW - gap * 2) / 3;
    stat_tile(x, y, tw, L"Credits", g_cur.ok ? g_cur.credits : L"-");
    stat_tile(x + tw + gap, y, tw, L"Days played", g_cur.ok ? g_cur.days : L"-");
    stat_tile(x + 2 * (tw + gap), y, tw, L"Current car", g_cur.ok ? g_cur.car : L"-");
    y += 62 + 16;

    draw_section(L"Your saves", x, y);
    y += 26;
    struct Slot {
        const wchar_t* title;
        const Summary& sum;
        FILETIME when;
    };
    const Slot slots[] = {{L"Your save", g_cur, g_cur_time}, {L"The game's own backup copy", g_slot, g_slot_time}};
    for (auto& s : slots) {
        rrect(x, y, kCW, 62, 10, C_CARD);
        text(s.title, x + 16, y + 8, kCW - 32, 22, F_BODY_B, C_TEXT);
        text(s.sum.ok ? L"Saved " + date_text(s.when) + L"  \u00b7  " + progress_line(s.sum) : wstring(L"Not found yet. It's made the first time the game saves."), x + 16, y + 32, kCW - 32, 20, F_SMALL, C_MUTED);
        y += 62 + 8;
    }
    y += 8;
    button(L"Back up now", x + kCW - 130, y, 130, 34, [] {
        if (blocked_by_game()) return;
        wstring err;
        if (make_backup(L"Backup", &err)) say(L"Backup made.");
        else say(err, true);
    }, true);
    button(L"Open folder", x + kCW - 250, y, 110, 34, [] {
        wstring p = home_dir();
        ShellExecuteW(g_main, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
    draw_section(L"Backups", x, y + 8);
    y += 34 + 8;
    if (!g_message.empty()) {
        float h = text_height(g_message, kCW, F_SMALL);
        text(g_message, x, y, kCW, h + 2, F_SMALL, g_message_bad ? C_AMBER : C_GREEN, DT_LEFT | DT_WORDBREAK);
        y += h + 8;
    }
    y = draw_backups(x, y);
    g_page_h[P_SAVES] = y + 24 + g_scroll[P_SAVES];
}

void draw_progress_section(float x, float y) {
    using namespace saves;
    if (!g_prog.ok) {
        rrect(x, y, kCW, 54, 10, C_CARD);
        text(L"Details appear here after the game has been started once.", x + 16, y, kCW - 32, 54, F_BODY, C_MUTED);
        g_page_h[P_SAVES] = y + 54 + 24 + g_scroll[P_SAVES];
        return;
    }
    const Progress& p = g_prog;
    if (!progress_matches_save()) {
        const wstring note = L"These details are from when the game last ran, and they differ from the save. They'll catch up the next time you start the game.";
        float h = text_height(note, kCW, F_SMALL);
        text(note, x, y, kCW, h + 2, F_SMALL, C_AMBER, DT_LEFT | DT_WORDBREAK);
        y += h + 10;
    }
    const float gap = 10, tw = (kCW - gap * 3) / 4;
    auto row = [&](std::initializer_list<std::pair<const wchar_t*, wstring>> tiles) {
        int i = 0;
        for (auto& t : tiles) {
            stat_tile(x + i * (tw + gap), y, tw, t.first, t.second);
            i++;
        }
        y += 62 + 8;
    };
    auto heading = [&](const wchar_t* s) {
        y += 8;
        draw_section(s, x, y);
        y += 26;
    };
    auto fmt = [](const wchar_t* f, double v) {
        wchar_t b[48];
        swprintf(b, 48, f, v);
        return wstring(b);
    };
    wstring win_rate = p.races ? fmt(L"%.0f%%", 100.0 * p.wins / p.races) : L"-";
    wstring avg = p.secs ? fmt(L"%.0f km/h", p.km * 3600 / p.secs) : L"-";

    draw_section(L"Career", x, y);
    y += 26;
    y = draw_career(x, y) + 8;
    // the game's page rounds stars out of 573 to its percentage
    row({{L"Game progress", fmt(L"%.0f%%", 100.0 * p.stars / 573)}, {L"Stars", std::to_wstring(p.stars) + L" of 573"}, {L"Licence awards", L"? of 75"}, {L"Licence", licence_name(p.licence)}});

    heading(L"Racing");
    row({{L"Races entered", with_commas(p.races)}, {L"Races won", with_commas(p.wins)}, {L"Win rate", win_rate}, {L"Tracks driven", std::to_wstring(p.tracks)}});
    row({{L"Events tried", std::to_wstring(p.ev_played)}, {L"Events finished", std::to_wstring(p.ev_finished)}, {L"Events won", std::to_wstring(p.ev_won)}, {L"Photos", with_commas(p.photos)}});

    heading(L"Driving");
    row({{L"Total mileage", fmt(L"%.1f km", p.km)}, {L"Total driving time", fmt(L"%.1f h", p.secs / 3600.0)}, {L"Average speed", avg}, {L"Fuel used", fmt(L"%.1f L", p.fuel)}});

    heading(L"Records");
    // Only the current car's name is in the save; the others need a table of car codes.
    auto car_name = [&](unsigned id) { return g_cur.ok && id && id == p.current_car ? g_cur.car : wstring(L"Car no. ") + std::to_wstring(id); };
    wstring fav = from_utf8(p.fav_tuner);
    if (!fav.empty()) fav[0] = towupper(fav[0]);
    wstring track = p.best_track == "76" ? wstring(L"High Speed Ring") : p.best_track.empty() ? wstring(L"-") : L"Track no. " + from_utf8(p.best_track);
    const float rw = (kCW - gap * 4) / 5;
    stat_tile(x, y, rw, L"Longest run", fmt(L"%.1f km", p.best_km), car_name(p.far_car));
    stat_tile(x + rw + gap, y, rw, L"Most victories", with_commas(p.best_wins), car_name(p.win_car));
    stat_tile(x + 2 * (rw + gap), y, rw, L"Top speed", fmt(L"%.0f km/h", p.best_speed), car_name(p.speed_car));
    stat_tile(x + 3 * (rw + gap), y, rw, L"Favourite track", fmt(L"%.1f km", p.best_track_km), track);
    stat_tile(x + 4 * (rw + gap), y, rw, L"Favourite dealership", fav.empty() ? wstring(L"-") : fav, std::to_wstring(p.fav_cars) + (p.fav_cars == 1 ? L" car" : L" cars"));
    y += 80 + 8;

    heading(L"Money and collection");
    row({{L"Total credits earned", with_commas(p.prize)}, {L"Credits spent", with_commas(p.spent)}, {L"Total cost of tuning", with_commas(p.tuning)}, {L"Current credits", with_commas(p.cash)}});
    row({{L"Cars owned", p.cars ? std::to_wstring(p.cars) : L"-"}, {L"Cars in stockyard", with_commas(p.stockyard)}, {L"Paint colours", std::to_wstring(p.paints)}, {L"Racing gear", std::to_wstring(p.gear) + L" items"}});

    heading(L"B-Spec");
    row({{L"Races", with_commas(p.b_races)}, {L"Wins", with_commas(p.b_wins)}, {L"Distance", fmt(L"%.1f km", p.b_km)}, {L"Time", time_text(p.b_secs)}});

    heading(L"Other modes");
    y = draw_modes(x, y);
    g_page_h[P_SAVES] = y + 24 + g_scroll[P_SAVES];
}

void draw_saves(float x, float y) {
    using namespace saves;
    if (!g_saves_loaded) reload();
    y = draw_page_title(P_SAVES, x, y);
    // the two sections, each with its own view
    static const wchar_t* const names[2] = {L"Game Saves", L"Game Progress"};
    const float sw = 300, sh = 34, bw = sw / 2;
    rrect(x, y, sw, sh, 8, C_CTRL);
    for (int i = 0; i < 2; i++) {
        float bx = x + bw * i;
        bool cur = g_section == i;
        if (cur) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_ACCENT);
        else if (hot(bx, y, bw, sh)) rrect(bx + 2, y + 2, bw - 4, sh - 4, 6, C_CTRL_HI);
        text(names[i], bx, y, bw, sh, cur ? F_BTN : F_BODY, C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        if (!cur)
            hit(bx, y, bw, sh, [i] {
                g_section = i;
                g_scroll[P_SAVES] = 0;
                InvalidateRect(g_main, nullptr, FALSE);
            });
    }
    y += sh + 18;
    if (g_section == 0) draw_save_section(x, y);
    else draw_progress_section(x, y);
}
