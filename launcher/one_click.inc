// The Install tab of the Game files page, the page's first tab: one folder holding the player's own files, what was found
// in it, and Install everything, which runs every setup step in order: updates, DLC, DLC licences, game program and firmware,
// the game's first-boot install, then the shader cache when there is a list to build. Each step skips what's already in, so
// pressing it again is safe and carries on after a stop. Saves are never touched. The Advanced tab keeps the separate steps
// and every location. Files are found by what they are, not by folder names. No key values are shown here: only the names
// in ps3_keys.txt. When keys are missing, the scan makes or completes ps3_keys.txt from the player's own RPCS3 (key_finder.inc).
// Included by gt6_launcher.cpp after file_locations.inc.

namespace gamebuild { float draw(float x, float y); }  // game_build.inc: the Build GT6.exe section

namespace oneclick {

// ---- what the folder holds ---------------------------------------------------------------------------------------
struct Scan {
    wstring dir;
    bool dir_ok = false;
    wstring disc, pup, keys;
    std::vector<pkg::Info> updates, dlc;  // updates oldest first
    std::vector<wstring> unreadable;      // pkgs that couldn't be read: "name: why"
    bool pkg_key = false;                 // the key file has a usable PKG_KEY
    std::vector<std::string> keys_missing;
    std::vector<wstring> raps, edats;
    std::vector<wstring> dlc_without_rap;  // DLC content ids with no .rap in the folder (free packs need none)
    wstring rpcs3_here;                    // an rpcs3.exe inside the folder
    wstring keys_from;                     // this scan added keys to ps3_keys.txt from this rpcs3.exe
    wstring keys_taken;                    // the key file says it was made from this rpcs3.exe
    std::set<std::string> keys_have;       // names in the key file with a value of the right length
    bool rpcs3_none = false;               // keys were missing and no rpcs3.exe on this PC had them
};

// Key names, never values. The game program, its loader and the 4.93 firmware modules are all revision 0x1C.
const char* const kKeysGame[] = {"PKG_KEY", "SCEPKG_ERK", "SCEPKG_RIV", "SELF_APP_ERK_1C", "SELF_APP_RIV_1C",
                                 "SELF_NPDRM_ERK_1C", "SELF_NPDRM_RIV_1C", "NP_KLIC_KEY", "NP_KLIC_FREE"};
const char* const kKeysDlc[] = {"EDAT_KEY_1", "RAP_KEY", "RAP_PBOX", "RAP_E1", "RAP_E2"};

std::set<std::string> key_names(const wstring& path) {
    std::set<std::string> names;
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return names;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string l = line;
        const size_t eq = l.find('=');
        if (eq == std::string::npos || l[0] == '#' || l[0] == ';') continue;
        std::string n = l.substr(0, eq), v = l.substr(eq + 1);
        n.erase(0, n.find_first_not_of(" \t"));
        n.erase(n.find_last_not_of(" \t") + 1);
        if (!n.empty() && v.find_first_not_of(" \t\r\n") != std::string::npos) names.insert(n);
    }
    fclose(f);
    return names;
}

bool ends_with(const wchar_t* n, const wchar_t* ext) {
    const size_t a = wcslen(n), b = wcslen(ext);
    return a > b && !_wcsicmp(n + a - b, ext);
}
void walk(const wstring& dir, int depth, Scan& s, std::vector<wstring>& pkgs, int& budget) {
    if (--budget < 0) return;
    if (s.disc.empty() && finder::is_gt6_disc_folder(dir)) {
        s.disc = dir;
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<wstring> subs;
    do {
        const wchar_t* n = fd.cFileName;
        if (!wcscmp(n, L".") || !wcscmp(n, L"..")) continue;
        const wstring p = dir + L"\\" + n;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !finder::skip_dir(n)) subs.push_back(p);
            continue;
        }
        const unsigned long long size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (ends_with(n, L".iso")) {
            if (s.disc.empty() && size > (1ull << 30) && finder::is_gt6_iso(p)) s.disc = p;
        } else if (ends_with(n, L".pkg")) {
            pkgs.push_back(p);
        } else if (ends_with(n, L".pup")) {
            if (s.pup.empty() || !_wcsicmp(n, L"PS3UPDAT.PUP")) s.pup = p;
        } else if (!_wcsicmp(n, L"rpcs3.exe")) {
            if (s.rpcs3_here.empty()) s.rpcs3_here = p;
        } else if (!_wcsicmp(n, L"ps3_keys.txt")) {
            if (s.keys.empty()) s.keys = p;  // the folder's own files come before its sub-folders'
        } else if (ends_with(n, L".rap")) {
            s.raps.push_back(p);
        } else if (ends_with(n, L".edat")) {
            s.edats.push_back(p);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(subs.begin(), subs.end());
    for (const wstring& d : subs) walk(d, depth - 1, s, pkgs, budget);
}
wstring name_of(const wstring& p) { return p.substr(p.find_last_of(L"\\/") + 1); }

// Keys missing: take them from the player's RPCS3 into the key file (made in the folder when there's none). A search
// that found nothing isn't repeated for 5 minutes, as the page rescans every 20 s.
void keys_from_rpcs3(Scan& s, std::set<std::string>& names, const wstring& chosen_exe, const wstring& rpcs3_hdd0) {
    const std::set<std::string> have = keyfind::usable(s.keys);
    std::set<std::string> need;
    for (const keyfind::Want& w : keyfind::kWant)
        if (!have.count(w.name)) need.insert(w.name);
    if (need.empty()) return;
    static std::mutex m;
    static wstring last;
    static ULONGLONG last_when;
    const wstring key = chosen_exe + L"|" + s.rpcs3_here + L"|" + rpcs3_hdd0 + L"|" + s.keys;
    {
        std::lock_guard<std::mutex> l(m);
        if (key == last && GetTickCount64() - last_when < 300000) {
            s.rpcs3_none = true;
            return;
        }
    }
    const keyfind::Found f = keyfind::best(keyfind::find_rpcs3({chosen_exe, s.rpcs3_here}, rpcs3_hdd0), need);
    const wstring target = s.keys.empty() ? s.dir + L"\\ps3_keys.txt" : s.keys;
    const std::vector<std::string> wrote = f.keys.empty() ? std::vector<std::string>() : keyfind::write(target, f, nullptr);
    if (wrote.empty()) {
        std::lock_guard<std::mutex> l(m);
        last = key, last_when = GetTickCount64();
        s.rpcs3_none = true;
        return;
    }
    s.keys = target;
    s.keys_from = f.from;
    names = key_names(target);
}

Scan scan(const wstring& dir, const wstring& fallback_keys, const wstring& chosen_exe, const wstring& rpcs3_hdd0) {
    Scan s;
    s.dir = dir;
    s.dir_ok = !dir.empty() && dir_exists(dir);
    if (!s.dir_ok) return s;
    std::vector<wstring> pkgs;
    int budget = 20000;
    walk(dir, 4, s, pkgs, budget);
    if (s.keys.empty() && file_exists(fallback_keys)) s.keys = fallback_keys;
    std::set<std::string> names = key_names(s.keys);
    keys_from_rpcs3(s, names, chosen_exe, rpcs3_hdd0);
    s.keys_taken = keyfind::taken_from(s.keys);
    s.keys_have = keyfind::usable(s.keys);
    pkg::u8 key[16];
    s.pkg_key = !s.keys.empty() && pkg::read_key(s.keys, key) == 2;
    for (const wstring& p : pkgs) {
        pkg::Info in = pkg::inspect(p, s.pkg_key ? key : nullptr);
        if (!in.error.empty()) s.unreadable.push_back(in.name + L": " + in.error);
        else if (in.is_update()) s.updates.push_back(std::move(in));
        else s.dlc.push_back(std::move(in));
    }
    std::stable_sort(s.updates.begin(), s.updates.end(), [](const pkg::Info& a, const pkg::Info& b) { return a.version < b.version; });
    for (const char* k : kKeysGame)
        if (!s.keys_have.count(k)) s.keys_missing.push_back(k);  // present with the right length
    if (!s.dlc.empty() || !s.edats.empty())
        for (const char* k : kKeysDlc)
            if (!s.keys_have.count(k)) s.keys_missing.push_back(k);  // present with the right length
    std::set<wstring> rap_names;
    for (const wstring& r : s.raps) {
        wstring n = name_of(r);
        CharUpperBuffW(&n[0], (DWORD)n.size());
        rap_names.insert(n);
    }
    for (const pkg::Info& in : s.dlc) {
        wstring want = pkg::wide(in.content_id) + L".RAP";
        CharUpperBuffW(&want[0], (DWORD)want.size());
        if (!rap_names.count(want)) s.dlc_without_rap.push_back(pkg::wide(in.content_id));
    }
    return s;
}

// The updates to install on top of version `own`, in order. A gap stops the plan there.
struct Plan {
    std::vector<const pkg::Info*> install;
    unsigned long long bytes = 0;
    wstring blocked;
};
Plan plan(const Scan& s, int own) {
    Plan p;
    int have = own;
    for (const pkg::Info& in : s.updates) {
        if (in.version <= have || in.version > kGameVersion) continue;
        if ((have >= 0 && in.target > have) || (have < 0 && in.target >= 0)) {
            p.blocked = L"update " + pkg::show_version(have < 0 ? 102 : in.target) + L" is missing";
            return p;
        }
        p.install.push_back(&in);
        p.bytes += in.unpacked;
        have = in.version;
    }
    if (have < kGameVersion) p.blocked = L"update " + pkg::show_version(kGameVersion) + L" isn't there";
    return p;
}

Scan* g_scan;  // the last finished scan
bool g_scanning;
ULONGLONG g_scan_when;
bool g_apply_next;  // fill in the launcher's locations from the next scan (Change, or the first look at a folder)

const wstring& cfg_get(const wchar_t* k) {
    static const wstring none;
    const auto it = g_cfg.find(k);
    return it == g_cfg.end() ? none : it->second;
}
// The folder: the one chosen here, else the one around the disc the launcher already uses.
wstring files_dir() {
    const wstring& set = cfg_get(L"files_dir");
    if (!set.empty()) return set;
    const wstring& iso = cfg_get(L"iso");
    if (iso.empty() || !(file_exists(iso) || dir_exists(iso))) return L"";
    const wstring up = folder_of(iso), up2 = folder_of(up);
    if (file_exists(up + L"\\ps3_keys.txt") || up2.size() < 4) return up;
    return up2;  // the disc in its own folder (GAME\<iso>): the rest sits beside it
}

void start_scan(bool apply) {
    if (g_scanning) {
        g_apply_next |= apply;
        return;
    }
    g_scanning = true;
    g_apply_next |= apply;
    std::thread([dir = files_dir(), keys = folder_of(g_cfg[L"gt6_exe"]) + L"\\ps3_keys.txt", exe = cfg_get(L"rpcs3_exe"), ro = cfg_get(L"hdd0_read"), wnd = g_main] {
        PostMessageW(wnd, WM_ONECLICK_SCANNED, 0, (LPARAM) new Scan(scan(dir, keys, exe, ro)));
    }).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}

void set_path(const wchar_t* key, const wstring& v) {
    if (v.empty() || g_cfg[key] == v) return;
    g_cfg[key] = v;
    for (int i = 0; i < kNumPaths; i++)
        if (!wcscmp(kPaths[i].key, key) && g_edits[i]) SetWindowTextW(g_edits[i], v.c_str());
}
// The folder is where the launcher's own locations come from: the disc, updates, firmware and key file.
// only_missing: just fill in what can't be found now.
void apply(const Scan& s, bool only_missing) {
    auto want = [&](const wchar_t* key, bool folder) {
        if (!only_missing) return true;
        const wstring& v = cfg_get(key);
        return v.empty() || !(folder ? dir_exists(v) : (file_exists(v) || dir_exists(v)));
    };
    if (!s.disc.empty() && want(L"iso", false)) set_path(L"iso", s.disc);
    if (!s.updates.empty() && want(L"updates_dir", true)) g_cfg[L"updates_dir"] = folder_of(s.updates.back().path);
    if (!s.pup.empty() && want(L"pup", false)) g_cfg[L"pup"] = s.pup;
    if (!s.keys.empty() && want(L"keys_file", false)) g_cfg[L"keys_file"] = s.keys;
    save_now();
    upd_scan();
}

void scanned(Scan* s) {
    g_scanning = false;
    g_scan_when = GetTickCount64();
    const bool first = !g_scan;
    delete g_scan;
    g_scan = s;
    if (s->dir_ok && (g_apply_next || first)) apply(*s, !g_apply_next);
    g_apply_next = false;
    InvalidateRect(g_main, nullptr, FALSE);
}

// For an RPCS3 the search didn't find: the chosen rpcs3.exe is tried first from then on.
void pick_rpcs3() {
    wchar_t buf[MAX_PATH] = L"rpcs3.exe";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"RPCS3\0rpcs3.exe\0Programs\0*.exe\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrTitle = L"Your rpcs3.exe";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    g_cfg[L"rpcs3_exe"] = plain_path(buf);
    save_now();
    start_scan(false);
}

// For players without RPCS3: download the official build, take the keys, delete it (key_finder.inc). Only on their press.
keyfind::Download g_dl;
std::atomic<int> g_dl_state;  // 0 idle, 1 downloading, 2 finished (g_dl_msg says how)
bool g_dl_ok;
wstring g_dl_msg;
wstring g_dl_title;  // what the running download is
// Every key the PC version can use, for the "Which keys are needed?" list (names and uses only).
struct KeyInfo {
    const char* name;
    int digits;
    const wchar_t* use;
    bool optional;
};
const KeyInfo kKeyList[] = {
    {"PKG_KEY", 32, L"Opens Sony's game update and DLC pkgs", false},
    {"SCEPKG_ERK", 64, L"Opens the system packages inside PS3UPDAT.PUP", false},
    {"SCEPKG_RIV", 32, L"Goes with SCEPKG_ERK", false},
    {"SELF_APP_ERK_1C", 64, L"Decrypts the firmware modules the game needs (libsre, libfiber)", false},
    {"SELF_APP_RIV_1C", 32, L"Goes with SELF_APP_ERK_1C", false},
    {"SELF_NPDRM_ERK_1C", 64, L"Decrypts the game program from update 1.22 (EMAIN.SELF)", false},
    {"SELF_NPDRM_RIV_1C", 32, L"Goes with SELF_NPDRM_ERK_1C", false},
    {"NP_KLIC_KEY", 32, L"Unlocks the game program's licence", false},
    {"NP_KLIC_FREE", 32, L"The licence key for free content, used with NP_KLIC_KEY", false},
    {"EDAT_KEY_1", 32, L"Reads the DLC files (vou*.edat)", false},
    {"RAP_KEY", 32, L"Turns a .rap licence into the key for a paid DLC pack", false},
    {"RAP_PBOX", 32, L"Goes with RAP_KEY", false},
    {"RAP_E1", 32, L"Goes with RAP_KEY", false},
    {"RAP_E2", 32, L"Goes with RAP_KEY", false},
    {"EDAT_KEY_0", 32, L"Reads older-format DLC files; only some DLC needs it", true},
    {"SDAT_KEY", 32, L"Reads free (SDAT) DLC files; only some DLC needs it", true},
    {"NP_OMAC_KEY_2", 32, L"Checks some DLC licence types; only some DLC needs it", true},
};
bool g_show_keys;

// The game updates the folder is missing, above what's installed (sony_get.inc lists them all).
std::vector<int> updates_missing(const Scan& s, int own) {
    std::vector<int> v;
    for (const sonyget::Update& u : sonyget::kUpdates) {
        if (u.version <= own) continue;
        bool have = false;
        for (const pkg::Info& in : s.updates) have |= in.version == u.version;
        if (!have) v.push_back(u.version);
    }
    return v;
}
void get_updates_download(std::vector<int> versions) {
    if (g_dl_state == 1 || versions.empty()) return;
    g_dl.done = 0, g_dl.total = 0, g_dl.cancel = false;
    g_dl_title = L"Downloading " + std::to_wstring(versions.size()) + (versions.size() == 1 ? L" game update" : L" game updates") + L" from Sony";
    g_dl_state = 1;
    std::thread([] {
        while (g_dl_state == 1) {
            InvalidateRect(g_main, nullptr, FALSE);
            Sleep(250);
        }
    }).detach();
    std::thread([versions, dir = files_dir(), keys = folder_of(g_cfg[L"gt6_exe"]) + L"\\ps3_keys.txt", exe = cfg_get(L"rpcs3_exe"), ro = cfg_get(L"hdd0_read"), wnd = g_main] {
        std::string err;
        const int n = sonyget::get_updates(dir, versions, &g_dl, &err);
        g_dl_ok = n == (int)versions.size();
        g_dl_msg = g_dl_ok ? L"Got " + std::to_wstring(n) + L" game updates from Sony, each checked, in " + dir + L"\\UPDATES."
                           : L"Got " + std::to_wstring(n) + L" of " + std::to_wstring(versions.size()) + L" updates; stopped: " + keyfind::widen(err) +
                                 L". Press Get the updates again to carry on.";
        g_dl_state = 2;
        PostMessageW(wnd, WM_ONECLICK_SCANNED, 0, (LPARAM) new Scan(scan(dir, keys, exe, ro)));
    }).detach();
}

// Firmware 4.93 from Sony's own update server (sony_get.inc), into the game files folder.
void get_firmware_download() {
    if (g_dl_state == 1) return;
    g_dl.done = 0, g_dl.total = 0, g_dl.cancel = false;
    g_dl_title = L"Downloading PS3 system software 4.93 from Sony";
    g_dl_state = 1;
    std::thread([] {
        while (g_dl_state == 1) {
            InvalidateRect(g_main, nullptr, FALSE);
            Sleep(250);
        }
    }).detach();
    std::thread([dir = files_dir(), keys = folder_of(g_cfg[L"gt6_exe"]) + L"\\ps3_keys.txt", exe = cfg_get(L"rpcs3_exe"), ro = cfg_get(L"hdd0_read"), wnd = g_main] {
        std::string err;
        const wstring path = sonyget::get_pup(dir, &g_dl, &err);
        g_dl_ok = !path.empty();
        g_dl_msg = g_dl_ok ? L"Got PS3UPDAT.PUP 4.93 from Sony, checked, saved to " + path + L"."
                           : L"Couldn't get the firmware: " + keyfind::widen(err) + L".";
        g_dl_state = 2;
        PostMessageW(wnd, WM_ONECLICK_SCANNED, 0, (LPARAM) new Scan(scan(dir, keys, exe, ro)));
    }).detach();
}

void get_keys_download() {
    if (g_dl_state == 1) return;
    g_dl.done = 0, g_dl.total = 0, g_dl.cancel = false;
    g_dl_title = L"Getting the keys from RPCS3's official download";
    g_dl_state = 1;
    const wstring dir = files_dir();
    const wstring target = g_scan && !g_scan->keys.empty() ? g_scan->keys : dir + L"\\ps3_keys.txt";
    std::thread([] {  // keeps the progress moving on screen
        while (g_dl_state == 1) {
            InvalidateRect(g_main, nullptr, FALSE);
            Sleep(250);
        }
    }).detach();
    std::thread([dir, target, keys = folder_of(g_cfg[L"gt6_exe"]) + L"\\ps3_keys.txt", exe = cfg_get(L"rpcs3_exe"), ro = cfg_get(L"hdd0_read"), wnd = g_main] {
        const keyfind::Found f = keyfind::from_download(&g_dl);
        wstring msg;
        bool ok = false;
        if (!f.keys.empty()) {
            std::string err;
            const std::vector<std::string> w = keyfind::write(target, f, &err);
            ok = !w.empty() || err.empty();
            msg = !w.empty() ? L"Got " + std::to_wstring(w.size()) + L" keys from " + f.from + L", written to " + target + L". The download is deleted."
                  : err.empty() ? L"ps3_keys.txt already had every key RPCS3 has."
                                : L"Couldn't write " + target + L".";
        } else {
            msg = L"Couldn't get the keys: " + keyfind::widen(f.error) + L".";
        }
        g_dl_ok = ok;
        g_dl_msg = msg;
        g_dl_state = 2;
        PostMessageW(wnd, WM_ONECLICK_SCANNED, 0, (LPARAM) new Scan(scan(dir, keys, exe, ro)));
    }).detach();
}

void pick_folder() {
    IFileOpenDialog* d = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
    DWORD opts = 0;
    d->GetOptions(&opts);
    d->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    d->SetTitle(L"The folder holding your Gran Turismo 6 files");
    const wstring now = files_dir();
    IShellItem* start = nullptr;
    if (!now.empty() && SUCCEEDED(SHCreateItemFromParsingName(now.c_str(), nullptr, IID_PPV_ARGS(&start)))) {
        d->SetFolder(start);
        start->Release();
    }
    IShellItem* item = nullptr;
    if (SUCCEEDED(d->Show(g_main)) && SUCCEEDED(d->GetResult(&item))) {
        PWSTR p = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
            g_cfg[L"files_dir"] = plain_path(p);
            save_now();
            start_scan(true);
            CoTaskMemFree(p);
        }
        item->Release();
    }
    d->Release();
}

// ---- Install everything ------------------------------------------------------------------------------------------
enum Stage { S_NONE, S_UPDATES, S_DLC, S_RAPS, S_SETUP, S_UNPACK, S_SHADERS, S_COUNT };
const wchar_t* const kStageNames[S_COUNT] = {L"", L"Game updates", L"DLC packs", L"DLC licences", L"Game program and firmware",
                                             L"First-boot install", L"Shader cache"};

struct Job {
    Scan s;
    wstring hdd0, hdd0_read, keys, disc, elf, pup, out_dir;
    bool setup_ok = false;
    std::vector<wstring> updates, dlc;  // what to install
};
struct Outcome {
    wstring error;              // why it stopped; empty when it went all the way
    std::vector<wstring> notes;  // what didn't stop it but is worth saying
    wstring elf, modules;       // made by the game program step
    bool cancelled = false;
    double secs = 0;
};

std::atomic<bool> g_busy{false};
std::atomic<int> g_stage{0};
pkg::Progress* g_pr;
ULONGLONG g_started;
double g_weight[S_COUNT];  // expected seconds of each step this run, for the one progress bar
std::atomic<ULONGLONG> g_stage_started{0};
int g_n_updates;            // the first g_n_updates of g_upd_names are updates, the rest DLC
wstring g_result;
bool g_result_ok;
bool g_shaders_after;       // the shader cache is building as the last step

bool shader_list_exists() {
    WIN32_FIND_DATAW fd;
    const wstring rd = run_dir();
    HANDLE h = FindFirstFileW((rd + L"\\shader_cache*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool any = false;
    do any = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && file_exists(rd + L"\\" + fd.cFileName + L"\\manifest.bin");
    while (!any && FindNextFileW(h, &fd));
    FindClose(h);
    return any;
}

void enter(Stage s, pkg::Progress* pr) {
    pr->done = 0;
    pr->total = 0;
    g_stage_started = GetTickCount64();
    g_stage = s;
}

void run(Job j, pkg::Progress* pr, Outcome* o) {
    pkg::u8 key[16];
    const bool have_key = pkg::read_key(j.keys, key) == 2;
    // 1: the updates
    if (!j.updates.empty()) {
        enter(S_UPDATES, pr);
        unsigned long long t = 0;
        for (const pkg::Info& in : j.s.updates)
            for (const wstring& p : j.updates) t += p == in.path ? in.unpacked : 0;
        pr->total = t;
        const wstring e = upd_run_pkgs(j.updates, true, j.hdd0, have_key ? key : nullptr, pr, 0);
        if (e == L"cancelled") return void(o->cancelled = true);
        if (!e.empty()) return void(o->error = L"An update didn't install: " + e);
    } else if (pkg::installed_version(j.hdd0) == kGameVersion) {
        DeleteFileW((j.hdd0 + pkg::kGameDir + kInstallMarker).c_str());  // stopped after a pkg's last file: it's all in
    }
    // 2: DLC pkgs. Files already there are kept; a pack that fails doesn't stop the game's own steps.
    if (!j.dlc.empty()) {
        enter(S_DLC, pr);
        unsigned long long t = 0;
        for (const pkg::Info& in : j.s.dlc) t += in.unpacked;
        pr->total = t;
        for (size_t i = 0; i < j.dlc.size(); i++) {
            const wstring e = upd_run_pkgs({j.dlc[i]}, false, j.hdd0, have_key ? key : nullptr, pr, (int)(j.updates.size() + i));
            if (e == L"cancelled") return void(o->cancelled = true);
            if (!e.empty()) o->notes.push_back(L"A DLC pack didn't install: " + e);
        }
    } else if (!j.s.edats.empty()) {
        // no DLC pkgs, but DLC files already taken out of them: they go where the pkgs would put them
        const wstring vou = j.hdd0 + pkg::kGameDir + L"\\USRDIR\\vou";
        pkg::make_dirs(vou);
        for (const wstring& e : j.s.edats) CopyFileW(e.c_str(), (vou + L"\\" + name_of(e)).c_str(), TRUE);
    }
    // 3: DLC licences, where the game looks for them. One that's already there is kept.
    if (!j.s.raps.empty()) {
        enter(S_RAPS, pr);
        const wstring exdata = j.hdd0 + L"\\home\\00000001\\exdata";
        pkg::make_dirs(exdata);
        for (const wstring& r : j.s.raps) {
            const wstring to = exdata + L"\\" + name_of(r);
            if (!file_exists(to) && !CopyFileW(r.c_str(), to.c_str(), TRUE)) o->notes.push_back(L"Couldn't copy the licence " + name_of(r) + L".");
        }
    }
    // 4: the game program and firmware modules
    wstring elf = j.elf;
    if (!j.setup_ok) {
        enter(S_SETUP, pr);
        g_setup_step = 0;
        const SetupOutcome so = setup_run(j.keys, j.hdd0, j.hdd0_read, j.pup, j.out_dir, g_setup_step);
        g_setup_step = 0;
        if (!so.error.empty()) return void(o->error = so.error);
        o->elf = elf = so.elf;
        o->modules = so.modules;
    }
    // 5: what the game would do on its first boot after the updates
    if (!tpps::pending(j.hdd0 + pkg::kGameDir + L"\\USRDIR").empty()) {
        enter(S_UNPACK, pr);
        const wstring why = upd_unpack(j.hdd0, j.disc, elf, j.keys, pr);
        if (why == L"cancelled") return void(o->cancelled = true);
        if (!why.empty()) o->notes.push_back(L"The game will unpack the updates itself the first time you press Play, for several minutes (the launcher couldn't: " + why + L").");
    }
}

// The window's thread: checks, then the work beside it.
void start() {
    if (g_busy || g_upd_busy || g_setup_busy) return;
    if (!g_scan || !g_scan->dir_ok) return pick_folder();
    if (g_game || game_is_running()) return ask(L"The game is running", L"Close GT6 first, then install.", L"OK", L"", nullptr);
    if (g_build) return ask(L"Shaders are building", L"Wait for the shader cache to finish, or cancel it on the Display page, then install.", L"OK", L"", nullptr);
    const Scan& s = *g_scan;
    apply(s, false);  // the folder is the source on this tab
    const wstring hdd0 = g_cfg[L"hdd0"];
    const wstring ro = g_cfg[L"hdd0_read"] == L"none" ? wstring() : g_cfg[L"hdd0_read"];
    if (hdd0.empty() || !_wcsicmp(plain_path(hdd0).c_str(), plain_path(ro).c_str()))
        return ask(L"Can't install here", L"The game data and saves folder is the same as the extra game data folder, and the launcher never writes to that one. Change it under Advanced, Locations.", L"OK", L"", nullptr);
    const int own = pkg::installed_version(hdd0);
    const Plan p = plan(s, own);
    if (own < kGameVersion && !p.blocked.empty() && !s.pkg_key)
        return ask(L"Can't read the updates", L"The key file needs a PKG_KEY line to open Sony's update pkgs. Press Get the keys or Choose rpcs3.exe on this page (the launcher takes the keys from RPCS3), or add the line to ps3_keys.txt in your game files folder, then press Install everything again.", L"OK", L"", nullptr);
    if (own < kGameVersion && !p.blocked.empty())
        return ask(L"An update is missing", L"The game needs every update from 1.02 to " + pkg::show_version(kGameVersion) + L", and " + p.blocked + L" in your game files folder. Add it, then press Install everything again.", L"OK", L"", nullptr);
    if (s.disc.empty())
        return ask(L"The game disc is missing", L"Put your Gran Turismo 6 disc (BCES01893, an .iso or an extracted disc folder) in your game files folder, then press Install everything again.", L"OK", L"", nullptr);

    Job j;
    j.s = s;
    j.hdd0 = hdd0;
    j.hdd0_read = ro;
    j.keys = keys_file();
    j.disc = s.disc;
    j.elf = g_cfg[L"elf"];
    j.pup = s.pup.empty() ? pup_path() : s.pup;
    j.out_dir = setup_out_dir();
    j.setup_ok = g_setup.ok[0] && g_setup.ok[1] && g_setup.ok[2] && file_exists(j.elf);
    for (const pkg::Info* in : p.install) j.updates.push_back(in->path);
    unsigned long long dlc_bytes = 0;
    for (const pkg::Info& in : s.dlc) j.dlc.push_back(in.path), dlc_bytes += in.unpacked;
    const bool unpack = !p.install.empty() || upd_unpack_pending();
    if (j.setup_ok && !file_has_sha(j.elf, kBuildFiles[0].sha256)) j.setup_ok = false;

    ULARGE_INTEGER free_bytes{};
    wstring probe = hdd0;
    while (!dir_exists(probe) && probe.size() > 3) probe = folder_of(probe);
    const unsigned long long need = p.bytes + dlc_bytes + (unpack ? 5000000000ull : 0);
    if (GetDiskFreeSpaceExW(probe.c_str(), &free_bytes, nullptr, nullptr) && free_bytes.QuadPart < need + 1000000000ull)
        return ask(L"Not enough disk space", L"This needs about " + show_size(need) + L", and only " + show_size(free_bytes.QuadPart) + L" is free on that drive.", L"OK", L"", nullptr);

    // the one bar: each step's share is about how long it takes on a typical PC
    for (double& w : g_weight) w = 0;
    g_weight[S_UPDATES] = p.bytes / 350e6;
    g_weight[S_DLC] = dlc_bytes / 350e6 + (j.dlc.empty() ? 0 : 0.5);
    g_weight[S_RAPS] = s.raps.empty() ? 0 : 0.2;
    g_weight[S_SETUP] = j.setup_ok ? 0 : 4;
    g_weight[S_UNPACK] = unpack ? 25 : 0;

    g_busy = true;
    g_upd_busy = true;  // the rest of the launcher already waits for this (Play, the Advanced steps, closing)
    g_pr = g_upd_pr = new pkg::Progress;
    g_upd_names = j.updates;
    g_n_updates = (int)j.updates.size();
    g_upd_names.insert(g_upd_names.end(), j.dlc.begin(), j.dlc.end());
    g_upd_started = g_started = GetTickCount64();
    g_stage = S_NONE;
    g_result.clear();
    g_shaders_after = false;
    SetTimer(g_main, TIMER_UPD, 500, nullptr);
    std::thread([j, pr = g_pr, wnd = g_main] {
        auto* o = new Outcome;
        run(j, pr, o);
        PostMessageW(wnd, WM_ONECLICK_DONE, 0, (LPARAM)o);
    }).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}

wstring show_secs(double s) {
    wchar_t b[48];
    if (s < 90) swprintf(b, 48, L"%.0f s", s);
    else swprintf(b, 48, L"%d min %02d s", (int)(s / 60), (int)s % 60);
    return b;
}

void done(Outcome* o) {
    o->secs = (GetTickCount64() - g_started) / 1000.0;
    KillTimer(g_main, TIMER_UPD);
    g_busy = false;
    g_upd_busy = false;
    g_stage = S_NONE;
    delete g_pr;
    g_pr = g_upd_pr = nullptr;
    if (!o->elf.empty()) {
        set_path(L"elf", o->elf);
        set_path(L"modules", o->modules);
        save_now();
    }
    const bool all_in = pkg::installed_version(g_cfg[L"hdd0"]) == kGameVersion;
    if (all_in && !o->cancelled && o->error.empty()) rpcs3_folder_off();  // this build's own copy is complete now
    g_result_ok = !o->cancelled && o->error.empty();
    g_result = o->cancelled ? L"Stopped. Press Install everything to carry on from where it stopped."
             : !o->error.empty() ? o->error
                                 : L"Everything is installed (" + show_secs(o->secs) + L"). Press Play: the game goes straight in.";
    for (const wstring& n : o->notes) g_result += L"\n" + n;
    delete o;
    setup_check();
    upd_scan();
    start_scan(false);
    // last step: the shader cache, when the game has a list of shaders to build (it makes one as you play)
    if (g_result_ok && shader_list_exists() && !g_game && !g_build) {
        g_shaders_after = true;
        start_build();
    }
    InvalidateRect(g_main, nullptr, FALSE);
}

// ---- drawing -----------------------------------------------------------------------------------------------------
void tick(float cx, float cy, int state) {  // 1 done, 0 to do / missing, -1 not needed, 2 running
    if (state == 1) {
        circle(cx, cy, 10, C_GREEN);
        line(cx - 4.5f, cy + 0.5f, cx - 1.2f, cy + 3.8f, C_BG, 2.2f);
        line(cx - 1.2f, cy + 3.8f, cx + 4.8f, cy - 3.5f, C_BG, 2.2f);
    } else if (state == 0) {
        circle(cx, cy, 10, C_AMBER);
        line(cx, cy - 5, cx, cy + 1.5f, C_BG, 2.4f);
        circle(cx, cy + 5, 1.4f, C_BG);
    } else if (state == 2) {
        circle(cx, cy, 10, C_ACCENT);
        circle(cx, cy, 4, C_TEXT);
    } else {
        circle(cx, cy, 10, C_CTRL_HI);
        line(cx - 4, cy, cx + 4, cy, C_MUTED, 2);
    }
}
// A checklist card: per line a tick, a title, and what was found or what to add.
struct Line {
    int state;
    wstring title, detail;
};
float detail_w() { return kCW - 300; }  // (the page's width follows the window)
float detail_h(const Line& l) { return std::max(22.f, text_height(l.detail, detail_w(), F_BODY) + 2); }
float line_h(const Line& l) { return std::max(48.f, detail_h(l) + 26); }
float card(float x, float y, const std::vector<Line>& ls) {
    float h = 8;
    for (const Line& l : ls) h += line_h(l);
    rrect(x, y, kCW, h, 12, C_CARD);
    float ry = y + 4;
    for (size_t i = 0; i < ls.size(); i++) {
        const Line& l = ls[i];
        const float lh = line_h(l), dh = detail_h(l);
        tick(x + 30, ry + lh / 2, l.state);
        text(l.title, x + 54, ry, 230, lh, F_BODY_B, C_TEXT);
        text(l.detail, x + 284, ry + (lh - dh) / 2, detail_w(), dh, F_BODY, l.state == 0 ? C_AMBER : C_MUTED, DT_LEFT | DT_WORDBREAK);
        if (i + 1 < ls.size()) fill(x + 16, ry + lh - 1, kCW - 32, 1, C_CTRL);
        ry += lh;
    }
    return h;
}

struct Have {  // what's installed now, checked at most every 2 s
    int own = -1;
    bool marker = false, pending = false, shaders = false;
    int vou = 0, raps_in = 0;
    ULONGLONG when = 0;
};
const Have& have() {
    static Have h;
    if (h.when && GetTickCount64() - h.when < 2000) return h;
    h.when = GetTickCount64();
    const wstring& hdd0 = g_cfg[L"hdd0"];
    h.own = pkg::installed_version(hdd0);
    h.marker = install_unfinished();
    h.pending = upd_unpack_pending();
    h.shaders = shader_list_exists();
    h.vou = dlc_check(hdd0, L"", keys_file()).packs;
    h.raps_in = 0;
    if (g_scan)
        for (const wstring& r : g_scan->raps) h.raps_in += file_exists(hdd0 + L"\\home\\00000001\\exdata\\" + name_of(r));
    return h;
}

void draw(float x, float y) {
    const bool busy = g_busy;
    const wstring dir = files_dir();
    if (!g_scanning && !busy && (!g_scan || g_scan->dir != dir || GetTickCount64() - g_scan_when > 20000)) start_scan(false);
    if (!g_setup_checked) setup_check();
    const Scan* s = g_scan && g_scan->dir == dir ? g_scan : nullptr;
    const Have& h = have();
    const bool updates_in = h.own == kGameVersion && !h.marker;
    const bool setup_ok = g_setup.ok[0] && g_setup.ok[1] && g_setup.ok[2];

    // the folder
    rrect(x, y, kCW, 78, 12, C_CARD);
    text(L"Your game files folder", x + 18, y + 10, kCW - 260, 20, F_SMALL, C_MUTED);
    text(dir.empty() ? wstring(L"Not chosen yet") : dir, x + 18, y + 32, kCW - 260, 32, F_VALUE, dir.empty() ? C_AMBER : C_TEXT,
         DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
    if (!busy) {
        button(dir.empty() ? L"Choose" : L"Change", x + kCW - 224, y + 22, 100, 34, [] { pick_folder(); }, dir.empty());
        if (!dir.empty()) button(L"Open", x + kCW - 116, y + 22, 100, 34, [dir] { show_in_explorer(dir); });
    }
    y += 78 + 8;
    const wstring tip = L"Put everything in this one folder (sub-folders are fine): your Gran Turismo 6 disc, the update pkgs, Sony's PS3UPDAT.PUP, and any DLC pkgs and .rap licences. The keys come from RPCS3: yours if it's on this PC, else its official download on your press (or put your own ps3_keys.txt in the folder).";
    const float th = text_height(tip, kCW, F_SMALL) + 2;
    text(tip, x + 2, y, kCW - 4, th, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
    y += th + 16;

    // what's in it
    draw_section(L"What's in it", x, y);
    y += 26;
    if (!s) {
        rrect(x, y, kCW, 56, 12, C_CARD);
        text(dir.empty() ? L"Choose the folder holding your game files." : g_scanning ? L"Looking through the folder..." : L"That folder can't be opened.", x + 18, y, kCW - 36, 56, F_BODY, C_MUTED);
        y += 56 + 18;
    } else {
        std::vector<Line> ls;
        auto R = [&](int st, const wstring& t, const wstring& d) { ls.push_back({st, t, d}); };
        {
            R(!s->disc.empty(), L"Game disc", s->disc.empty() ? L"Missing: your Gran Turismo 6 disc (BCES01893), an .iso or an extracted disc folder" : name_of(s->disc));
            {
                const Plan p = plan(*s, h.own);
                const int n = (int)s->updates.size();
                const int newest = n ? s->updates.back().version : -1;
                wstring d;
                int st = 1;
                if (updates_in) d = n ? std::to_wstring(n) + L" found, up to " + pkg::show_version(newest) + L" (already installed)" : L"Already installed";
                else if (!s->pkg_key && !s->unreadable.empty()) st = 0, d = L"Missing: a PKG_KEY line in ps3_keys.txt, to open them";
                else if (!n) st = 0, d = L"Missing: the update pkgs, 1.02 to " + pkg::show_version(kGameVersion) + L". Press Get the updates below";
                else if (!p.blocked.empty()) st = 0, d = std::to_wstring(n) + L" found. Missing: " + p.blocked;
                else d = std::to_wstring(n) + L" found, up to " + pkg::show_version(newest);
                R(st, L"Updates", d);
            }
            R(!s->pup.empty() ? 1 : setup_ok ? -1 : 0, L"Firmware",
              !s->pup.empty() ? name_of(s->pup) : setup_ok ? L"Not needed: the game program and firmware are already set up" : L"Missing: Sony's PS3UPDAT.PUP, version " + wstring(kFirmwareVersion) + L". Press Get the firmware below");
            {
                wstring d;
                const wstring no_rpcs3 = s->rpcs3_none ? L". RPCS3 isn't on this PC: press Get the keys below, or choose your rpcs3.exe, or put ps3_keys.txt in the folder" : L"";
                if (s->keys.empty()) d = L"Missing: ps3_keys.txt" + no_rpcs3;
                else if (!s->keys_missing.empty()) {
                    d = L"ps3_keys.txt is missing:";
                    for (size_t i = 0; i < s->keys_missing.size(); i++) d += (i ? L", " : L" ") + pkg::wide(s->keys_missing[i]);
                    d += no_rpcs3;
                } else if (!s->keys_taken.empty()) {
                    d = name_of(s->keys) + L", made from " + s->keys_taken + L", with every key the install needs";
                } else {
                    d = name_of(s->keys) + L", with every key the install needs";
                }
                R(!s->keys.empty() && s->keys_missing.empty(), L"Keys", d);
            }
            const size_t packs = s->dlc.size();
            R(packs || !s->edats.empty() ? 1 : -1, L"DLC packs", packs ? std::to_wstring(packs) + (packs == 1 ? L" pack" : L" packs") : !s->edats.empty() ? std::to_wstring(s->edats.size()) + L" DLC files" : L"None (optional)");
            {
                const size_t raps = s->raps.size();
                wstring d = raps ? std::to_wstring(raps) + (raps == 1 ? L" licence" : L" licences") : L"None (optional)";
                if (packs && s->dlc_without_rap.empty()) d += L", one for each pack";
                else if (packs && !s->dlc_without_rap.empty()) d += L". No licence for " + std::to_wstring(s->dlc_without_rap.size()) + L" pack(s), e.g. " + s->dlc_without_rap[0] + L".rap (free packs need none)";
                R(raps ? 1 : -1, L"DLC licences", d);
            }
        }
        y += card(x, y, ls) + 18;
        if (g_dl_state == 1) {
            const unsigned long long done = g_dl.done, total = g_dl.total;
            rrect(x, y, kCW, 96, 12, C_CARD);
            text(g_dl_title, x + 18, y + 12, kCW - 36, 26, F_BODY_B, C_TEXT);
            rrect(x + 18, y + 48, kCW - 36, 10, 5, C_CTRL);
            if (total) rrect(x + 18, y + 48, std::max(10.f, (kCW - 36) * (float)done / (float)total), 10, 5, C_ACCENT);
            text(total ? std::to_wstring(done >> 20) + L" of " + std::to_wstring(total >> 20) + L" MB" : wstring(L"Starting..."), x + 18, y + 64, kCW - 180, 24, F_SMALL, C_MUTED);
            if (g_dl.cancel) text(L"Stopping...", x + kCW - 130, y + 60, 112, 32, F_SMALL, C_MUTED);
            else button(L"Cancel", x + kCW - 118, y + 58, 100, 32, [] { g_dl.cancel = true; });
            y += 96 + 18;
        } else if (!busy && (s->keys.empty() || !s->keys_missing.empty())) {
            const bool none = s->rpcs3_none;
            if (none) button(L"Get the keys", x, y, 200, 36, [] { get_keys_download(); }, true);
            button(L"Choose rpcs3.exe", x + (none ? 212 : 0), y, 200, 36, [] { pick_rpcs3(); });
            const float tx = x + (none ? 426 : 214);
            text(none ? L"Downloads RPCS3 from its official site (36 MB), takes the keys, then deletes it. Nothing is installed."
                      : L"The launcher takes the keys from your own RPCS3 and writes them to ps3_keys.txt in this folder.",
                 tx, y - 4, kCW - (tx - x), 44, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK | DT_VCENTER);
            y += 44 + 14;
        }
        if (g_dl_state != 1 && !busy && !updates_in) {
            const std::vector<int> need = updates_missing(*s, h.own);
            if (!need.empty()) {
                unsigned long long bytes = 0;
                for (const sonyget::Update& u : sonyget::kUpdates)
                    if (std::find(need.begin(), need.end(), u.version) != need.end()) bytes += u.size;
                const wstring size = bytes >= (1ull << 30) ? std::to_wstring((bytes * 10 >> 30) / 10) + L"." + std::to_wstring((bytes * 10 >> 30) % 10) + L" GB"
                                                           : std::to_wstring(bytes >> 20) + L" MB";
                button(L"Get the updates", x, y, 200, 36, [need] { get_updates_download(need); }, true);
                text(L"Downloads " + std::to_wstring(need.size()) + (need.size() == 1 ? L" update" : L" updates") + L" (" + size +
                         L") from Sony's own servers into this folder, and checks each one is the right file.",
                     x + 214, y - 4, kCW - 214, 44, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK | DT_VCENTER);
                y += 44 + 14;
            }
        }
        if (g_dl_state != 1 && !busy && s->pup.empty() && !setup_ok) {
            button(L"Get the firmware", x, y, 200, 36, [] { get_firmware_download(); }, true);
            text(L"Downloads PS3UPDAT.PUP 4.93 (197 MB) from Sony's own update server into this folder, and checks it's the right file.",
                 x + 214, y - 4, kCW - 214, 44, F_SMALL, C_MUTED, DT_LEFT | DT_WORDBREAK | DT_VCENTER);
            y += 44 + 14;
        }
        if (g_dl_state == 2 && !g_dl_msg.empty()) {
            const float rh = text_height(g_dl_msg, kCW - 56, F_BODY) + 2;
            rrect(x, y, kCW, rh + 24, 12, C_CARD);
            circle(x + 23, y + 12 + 10, 5, g_dl_ok ? C_GREEN : C_AMBER);
            text(g_dl_msg, x + 38, y + 12, kCW - 56, rh, F_BODY, C_TEXT, DT_LEFT | DT_WORDBREAK);
            y += rh + 24 + 16;
        }
        // the key list, for players who make ps3_keys.txt themselves: names and uses only, never values
        button(g_show_keys ? L"Hide the key list" : L"Which keys are needed?", x, y, 220, 32, [] { g_show_keys = !g_show_keys; });
        y += 32 + 12;
        if (g_show_keys) {
            std::vector<Line> ls;
            for (const KeyInfo& k : kKeyList) {
                const bool have = s->keys_have.count(k.name) > 0;
                const bool dlc_only = !strncmp(k.name, "EDAT", 4) || !strncmp(k.name, "RAP", 3);
                const bool spare = k.optional || (dlc_only && s->dlc.empty() && s->edats.empty());
                ls.push_back({have ? 1 : spare ? -1 : 0, pkg::wide(k.name),
                              wstring(k.use) + L" (" + std::to_wstring(k.digits) + L" hex digits)" +
                                  (have ? L". In your file." : k.optional ? L". Optional." : spare ? L". Only needed for DLC." : L". Missing.")});
            }
            y += card(x, y, ls) + 8;
            const wstring how = L"ps3_keys.txt is a text file in your game files folder with one key per line, written as NAME = hex digits, for example PKG_KEY = followed by 32 hex digits. Lines starting with # are notes. The keys are the same ones PS3 tools and RPCS3 use.";
            const float hh = text_height(how, kCW, F_SMALL) + 2;
            text(how, x + 2, y, kCW - 4, hh, F_SMALL, C_DIM, DT_LEFT | DT_WORDBREAK);
            y += hh + 18;
        }
    }

    // the button, or how it's going
    if (busy) {
        const int st = g_stage;
        pkg::Progress* pr = g_pr;
        const unsigned long long done = pr->done, total = pr->total;
        double sum = 0, before = 0;
        for (int i = 1; i < S_COUNT; i++) {
            sum += g_weight[i];
            if (i < st) before += g_weight[i];
        }
        double frac_stage = total ? std::min(1.0, (double)done / (double)total) : 0;
        if (st == S_SETUP) frac_stage = std::min(1.0, g_setup_step / 3.0);
        const double frac = sum > 0 ? std::min(1.0, (before + (st > 0 ? g_weight[st] * frac_stage : 0)) / sum) : 0;
        int steps = 0, at = 0;
        for (int i = 1; i <= S_UNPACK; i++)
            if (g_weight[i] > 0) {
                steps++;
                if (i <= st) at = steps;
            }
        wstring line1 = L"Getting ready...";
        const int cur = pr->current;
        if (st == S_UPDATES && cur > 0 && cur <= (int)g_upd_names.size()) {
            const wstring& path = g_upd_names[cur - 1];
            int v = -1;
            if (s)
                for (const pkg::Info& in : s->updates)
                    if (in.path == path) v = in.version;
            line1 = L"Installing update " + (v >= 0 ? pkg::show_version(v) : name_of(path)) + L"  ·  " + std::to_wstring(cur) + L" of " + std::to_wstring(g_n_updates);
        } else if (st == S_DLC) {
            const int n = (int)g_upd_names.size() - g_n_updates;
            line1 = L"Installing DLC packs  ·  " + std::to_wstring(std::clamp(cur - g_n_updates, 1, std::max(1, n))) + L" of " + std::to_wstring(n);
        } else if (st == S_RAPS) {
            line1 = L"Copying the DLC licences";
        } else if (st == S_SETUP) {
            line1 = L"Making the game program and firmware modules from your files";
        } else if (st == S_UNPACK) {
            line1 = L"Unpacking the updates into the game data, as the game would on its first boot";
        }
        rrect(x, y, kCW, 120, 12, C_CARD);
        text(steps ? L"Step " + std::to_wstring(std::max(1, at)) + L" of " + std::to_wstring(steps) : wstring(L"Checking"), x + 18, y + 10, 200, 22, F_SMALL, C_MUTED);
        text(line1, x + 18, y + 32, kCW - 36, 26, F_BODY_B, C_TEXT);
        rrect(x + 18, y + 66, kCW - 36, 10, 5, C_CTRL);
        if (frac > 0.005) rrect(x + 18, y + 66, (kCW - 36) * (float)frac, 10, 5, C_ACCENT);
        const double secs = (GetTickCount64() - g_started) / 1000.0;
        wstring line2 = show_secs(secs);
        if (secs > 5 && frac > 0.03) line2 += L"  ·  about " + show_secs(secs / frac - secs + 1) + L" left";
        text(line2, x + 18, y + 84, kCW - 180, 26, F_SMALL, C_MUTED);
        if (pr->cancel) text(L"Stopping...", x + kCW - 130, y + 80, 112, 32, F_SMALL, C_MUTED);
        else button(L"Cancel", x + kCW - 118, y + 78, 100, 32, [pr] { pr->cancel = true; });
        y += 120 + 18;
    } else if (g_build && g_shaders_after) {
        const unsigned done = g_build_done, total = g_build_total;
        rrect(x, y, kCW, 96, 12, C_CARD);
        text(L"Last step: building the shader cache", x + 18, y + 12, kCW - 36, 26, F_BODY_B, C_TEXT);
        rrect(x + 18, y + 48, kCW - 36, 10, 5, C_CTRL);
        if (total) rrect(x + 18, y + 48, std::max(10.f, (kCW - 36) * done / total), 10, 5, C_ACCENT);
        text(total ? std::to_wstring(done) + L" of " + std::to_wstring(total) + L"  ·  you can already press Play once it's done, or cancel it on the Display page" : wstring(L"Starting..."),
             x + 18, y + 64, kCW - 36, 24, F_SMALL, C_MUTED);
        y += 96 + 18;
    } else {
        const bool ready = s && !s->disc.empty();
        button(L"Install everything", x, y, 260, 52, [] { start(); }, true);
        wstring side;
        if (!s) side = L"";
        else if (updates_in && !h.pending && setup_ok && (s->dlc.empty() || h.vou >= (int)s->dlc.size()) && h.raps_in >= (int)s->raps.size())
            side = L"Everything is already in. Pressing it again only checks.";
        else if (!ready) side = L"Add what's missing above first.";
        else side = L"One press does every step below, and skips what's done. You can stop it and carry on later.";
        text(side, x + 280, y, kCW - 280, 52, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK | DT_VCENTER);
        y += 52 + 16;
        if (!g_result.empty()) {
            const float rh = text_height(g_result, kCW - 56, F_BODY) + 2;
            rrect(x, y, kCW, rh + 24, 12, C_CARD);
            circle(x + 23, y + 12 + 10, 5, g_result_ok ? C_GREEN : C_AMBER);
            text(g_result, x + 38, y + 12, kCW - 56, rh, F_BODY, C_TEXT, DT_LEFT | DT_WORDBREAK);
            y += rh + 24 + 16;
        }
    }

    // GT6.exe, when this launcher sits in a copy of the source (game_build.inc)
    if (!busy) y = gamebuild::draw(x, y);

    // the steps
    draw_section(L"What Install everything does", x, y);
    y += 26;
    {
        const int st = busy ? (int)g_stage : 0;
        auto state = [&](Stage stage, int done_state) { return st == stage ? 2 : done_state; };
        const size_t packs = s ? s->dlc.size() : 0, raps = s ? s->raps.size() : 0;
        const bool unpacked = updates_in && !h.pending;
        std::vector<Line> ls = {
            {state(S_UPDATES, updates_in ? 1 : 0), L"1  Game updates",
             updates_in ? L"Installed: " + pkg::show_version(kGameVersion) : h.own >= 0 ? L"To do: " + pkg::show_version(h.own) + L" now, " + pkg::show_version(kGameVersion) + L" needed" : wstring(L"To do")},
            {state(S_DLC, !packs ? -1 : h.vou >= (int)packs ? 1 : 0), L"2  DLC packs", !packs ? L"No DLC pkgs in the folder" : h.vou >= (int)packs ? L"Installed" : L"To do"},
            {state(S_RAPS, !raps ? -1 : h.raps_in >= (int)raps ? 1 : 0), L"3  DLC licences",
             !raps ? L"No .rap files in the folder" : h.raps_in >= (int)raps ? L"In place" : L"To do: copied to where the game looks for them"},
            {state(S_SETUP, g_setup_checking ? -1 : setup_ok ? 1 : 0), L"4  Game program",
             setup_ok ? L"Ready" : g_setup_checking ? L"Checking" : L"To do: made from your update and firmware files"},
            {state(S_UNPACK, unpacked ? 1 : 0), L"5  First-boot install",
             unpacked ? L"Done: Play goes straight into the game" : L"To do: the launcher does it, so the game doesn't on its first Play"},
            {g_build && g_shaders_after ? 2 : -1, L"6  Shader cache",
             h.shaders ? L"Built last, from the shaders the game has listed (only what isn't built yet)" : L"Nothing to build yet: the game lists its shaders as you play. Build them later on the Display page."},
        };
        y += card(x, y, ls) + 18;
    }

    // the rest
    text(L"To choose where things go, or run one step at a time, use Advanced at the top of this page.", x + 2, y, kCW - 4, 22, F_SMALL, C_DIM);
    y += 40;
    g_page_h[P_FILES] = y + g_scroll[P_FILES];
}

}  // namespace oneclick

void draw_install(float x, float y) { oneclick::draw(x, y); }
