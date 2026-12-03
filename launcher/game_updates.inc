// The Setup section of the launcher's Game files page: installs the player's own update and DLC pkgs into the build's dev_hdd0
// (pkg_install.inc does the work). Included by gt6_launcher.cpp after the drawing helpers.

std::vector<pkg::Info> g_upd_list;  // what's in the updates folder, oldest update first
bool g_upd_scanned, g_upd_scanning;
wstring g_upd_result;        // how the last install went
bool g_upd_result_ok;
pkg::Progress* g_upd_pr;     // while installing
std::vector<wstring> g_upd_names;  // the job's pkgs, for the progress line
ULONGLONG g_upd_started;
std::atomic<bool> g_upd_merging{false};        // the job is doing the game's first-boot install now
std::atomic<ULONGLONG> g_upd_merge_started{0};

// The folder holding the player's own files: GAME\<iso>, UPDATES, FIRMWARE and ps3_keys.txt. Its key file wins over one next to GT6.exe.
wstring keys_file() {
    const auto found = g_cfg.find(L"keys_file");  // found in the game files folder by the Install tab (one_click.inc)
    if (found != g_cfg.end() && file_exists(found->second)) return found->second;
    const wstring beside_iso = folder_of(folder_of(g_cfg[L"iso"])) + L"\\ps3_keys.txt";
    return file_exists(beside_iso) ? beside_iso : folder_of(g_cfg[L"gt6_exe"]) + L"\\ps3_keys.txt";
}
wstring updates_dir() {
    const wstring& set = g_cfg[L"updates_dir"];
    if (!set.empty()) return set;
    wstring beside_iso = folder_of(folder_of(g_cfg[L"iso"])) + L"\\Updates";
    if (dir_exists(beside_iso)) return beside_iso;
    return folder_of(folder_of(g_cfg[L"gt6_exe"])) + L"\\Updates";
}
wstring show_size(unsigned long long bytes) {
    wchar_t b[32];
    if (bytes >= 1000000000ull) swprintf(b, 32, L"%.1f GB", bytes / 1e9);
    else swprintf(b, 32, L"%.0f MB", bytes / 1e6);
    return b;
}
wstring plain_path(wstring p) {
    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
    return p;
}
// This build's GT6.exe if it's running (the game relaunches itself when it asks to restart), else null.
HANDLE open_running_game() {
    HANDLE found = nullptr;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return nullptr;
    PROCESSENTRY32W e{};
    e.dwSize = sizeof(e);
    for (BOOL more = Process32FirstW(snap, &e); more && !found; more = Process32NextW(snap, &e)) {
        if (_wcsicmp(e.szExeFile, L"GT6.exe")) continue;
        if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE | PROCESS_TERMINATE, FALSE, e.th32ProcessID)) {
            wchar_t path[MAX_PATH];
            DWORD n = MAX_PATH;
            if (QueryFullProcessImageNameW(p, 0, path, &n) && !_wcsicmp(path, g_cfg[L"gt6_exe"].c_str())) found = p;
            else CloseHandle(p);
        }
    }
    CloseHandle(snap);
    return found;
}
bool game_is_running() {
    if (g_game) return true;
    HANDLE p = open_running_game();
    if (p) CloseHandle(p);
    return p != nullptr;
}

// A folder's pkgs can take a while to read, so this runs beside the window.
void upd_scan() {
    if (g_upd_scanning) return;
    g_upd_scanning = g_upd_scanned = true;
    std::thread([dir = updates_dir(), keys = keys_file(), wnd = g_main] {
        auto* list = new std::vector<pkg::Info>;
        pkg::u8 key[16];
        const bool have = pkg::read_key(keys, key) == 2;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((dir + L"\\*.pkg").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do list->push_back(pkg::inspect(dir + L"\\" + fd.cFileName, have ? key : nullptr));
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::stable_sort(list->begin(), list->end(), [](const pkg::Info& a, const pkg::Info& b) {  // anything else after the updates
            return (unsigned)a.version < (unsigned)b.version;
        });
        PostMessageW(wnd, WM_UPD_SCANNED, 0, (LPARAM)list);
    }).detach();
}

// Which pkgs would bring the build's own game data up to kGameVersion. A gap in the chain stops the plan there.
struct UpdPlan {
    std::vector<const pkg::Info*> install;
    unsigned long long bytes = 0;
    wstring blocked;  // why it can't go all the way
};
UpdPlan upd_plan(int own) {
    UpdPlan plan;
    int have = own;
    for (const pkg::Info& in : g_upd_list) {
        if (!in.is_update() || in.version <= have || in.version > kGameVersion) continue;
        if (have >= 0 && in.target > have) {
            plan.blocked = L"Update " + pkg::show_version(in.target) + L" is missing. It has to go in before " + pkg::show_version(in.version) + L".";
            return plan;
        }
        plan.install.push_back(&in);
        plan.bytes += in.unpacked;
        have = in.version;
    }
    if (have < kGameVersion) {
        bool unread = false;
        for (const pkg::Info& in : g_upd_list) unread |= in.error.find(L"PKG_KEY") != wstring::npos;  // can't tell what those are yet
        if (!unread) plan.blocked = L"Update " + pkg::show_version(kGameVersion) + L" isn't in this folder.";
    }
    return plan;
}

void rpcs3_folder_off() {
    g_cfg[L"hdd0_read"] = L"none";  // the game reads this as "no read-only tree"
    for (int i = 0; i < kNumPaths; i++)
        if (!wcscmp(kPaths[i].key, L"hdd0_read") && g_edits[i]) SetWindowTextW(g_edits[i], L"none");
    save_now();
    InvalidateRect(g_main, nullptr, FALSE);
}

// The update folders the game would still unpack on its next boot (USRDIR\TPPS-*), checked at most every 2 s
bool upd_unpack_pending() {
    static bool cached;
    static ULONGLONG when;
    if (when && GetTickCount64() - when < 2000) return cached;
    when = GetTickCount64();
    cached = !g_cfg[L"hdd0"].empty() && !tpps::pending(g_cfg[L"hdd0"] + pkg::kGameDir + L"\\USRDIR").empty();
    return cached;
}

// The decrypted game program, for the keys the unpacking needs: the one Setup made, else straight from the update's
// EMAIN.SELF the way Setup makes it.
bool upd_program(const wstring& elf_path, const wstring& keys_path, const wstring& hdd0, self::Bytes* elf) {
    if (!elf_path.empty() && self::read_file(elf_path, elf, 1ull << 30) && elf->size() > 64) return true;
    return tpps::program_from_self(hdd0 + pkg::kGameDir + L"\\USRDIR", keys_path, kMainSelfSize, elf);
}

// After the pkgs: what the game does on its first boot after updates (tpps_install.inc), on every core. Returns why it
// couldn't, or "" when it's done (or there was nothing to do). Whatever is left, the game still does itself.
wstring upd_unpack(const wstring& hdd0, const wstring& disc, const wstring& elf_path, const wstring& keys, pkg::Progress* pr) {
    const wstring usrdir = hdd0 + pkg::kGameDir + L"\\USRDIR";
    if (tpps::pending(usrdir).empty()) return L"";
    self::Bytes elf;
    if (!upd_program(elf_path, keys, hdd0, &elf)) return L"the 1.22 game program couldn't be read with the keys in ps3_keys.txt";
    const tpps::Key key = tpps::key_for(elf, disc);
    if (!key.ok) return L"the game disc couldn't be read (set it under Locations)";
    pr->done = 0;
    pr->total = 0;
    g_upd_merge_started = GetTickCount64();
    g_upd_merging = true;
    tpps::Stats st;
    std::string err;
    const int threads = (int)std::max(1u, std::thread::hardware_concurrency());
    const bool ok = tpps::install(usrdir, disc, key, threads, &pr->done, &pr->total, &pr->cancel, &st, &err);
    g_upd_merging = false;
    return ok ? L"" : pkg::wide(err);
}

// Installs pkgs one after another. Returns "" when all went in, else why it stopped ("cancelled" when cancelled).
// pr->current counts from first + 1. An update job keeps a marker in the game's folder until all of it is in.
wstring upd_run_pkgs(const std::vector<wstring>& paths, bool is_update, const wstring& hdd0, const pkg::u8* key, pkg::Progress* pr, int first = 0) {
    const wstring marker = hdd0 + pkg::kGameDir + kInstallMarker;
    if (is_update) {
        pkg::make_dirs(hdd0 + pkg::kGameDir);
        if (FILE* f = _wfopen(marker.c_str(), L"wb")) fclose(f);
    }
    for (size_t i = 0; i < paths.size(); i++) {
        pr->current = first + (int)i + 1;
        wstring e;
        if (!pkg::install(paths[i], key, hdd0, is_update, *pr, &e)) {
            const size_t s = paths[i].find_last_of(L'\\');
            return e == L"cancelled" ? e : paths[i].substr(s + 1) + L": " + e;
        }
    }
    if (is_update) DeleteFileW(marker.c_str());
    return L"";
}

void upd_start_job(const std::vector<wstring>& paths, bool is_update, unsigned long long total) {
    const wstring hdd0 = g_cfg[L"hdd0"];
    if (hdd0.empty() || !_wcsicmp(plain_path(hdd0).c_str(), plain_path(g_cfg[L"hdd0_read"]).c_str())) {
        ask(L"Can't install here", L"The game data and saves folder is the same as the extra game data folder, and the launcher never writes to that one. Change it under Locations.", L"OK", L"", nullptr);
        return;
    }
    if (game_is_running()) {
        ask(L"The game is running", L"Close GT6 first, then install.", L"OK", L"", nullptr);
        return;
    }
    ULARGE_INTEGER free_bytes{};
    wstring probe = hdd0;
    while (!dir_exists(probe) && probe.size() > 3) probe = folder_of(probe);
    if (GetDiskFreeSpaceExW(probe.c_str(), &free_bytes, nullptr, nullptr) && free_bytes.QuadPart < total + 1000000000ull) {
        ask(L"Not enough disk space", L"This needs about " + show_size(total) + L", and only " + show_size(free_bytes.QuadPart) + L" is free on that drive.", L"OK", L"", nullptr);
        return;
    }
    g_upd_busy = true;
    g_upd_result.clear();
    g_upd_pr = new pkg::Progress;
    g_upd_pr->total = total;
    g_upd_names = paths;
    g_upd_started = GetTickCount64();
    SetTimer(g_main, TIMER_UPD, 500, nullptr);
    std::thread([paths, is_update, hdd0, keys = keys_file(), disc = g_cfg[L"iso"], elf = g_cfg[L"elf"], pr = g_upd_pr, wnd = g_main] {
        pkg::u8 key[16];
        const bool have = pkg::read_key(keys, key) == 2;
        const wstring e = upd_run_pkgs(paths, is_update, hdd0, have ? key : nullptr, pr);
        wstring* err = e.empty() ? nullptr : new wstring(e);
        // then the game's own first-boot install, so Play goes straight into the game
        // note: null when there was nothing to unpack, empty when it's unpacked, else why the game is left to do it
        wstring* note = nullptr;
        if (!err && is_update && !tpps::pending(hdd0 + pkg::kGameDir + L"\\USRDIR").empty()) {
            const wstring why = upd_unpack(hdd0, disc, elf, keys, pr);
            if (why == L"cancelled") err = new wstring(why);
            else note = new wstring(why);
        }
        PostMessageW(wnd, WM_UPD_DONE, (WPARAM)note, (LPARAM)err);
    }).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}

void upd_install_chain() {
    const UpdPlan plan = upd_plan(pkg::installed_version(g_cfg[L"hdd0"]));
    std::vector<wstring> paths;
    for (const pkg::Info* in : plan.install) paths.push_back(in->path);
    upd_start_job(paths, true, plan.bytes);
}

void upd_install_dlc() {
    wchar_t b[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = L"PS3 pkg files\0*.pkg\0";
    ofn.lpstrFile = b;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    pkg::u8 key[16];
    const bool have = pkg::read_key(keys_file(), key) == 2;
    pkg::Info in = pkg::inspect(b, have ? key : nullptr);
    if (!in.error.empty()) {
        ask(L"Can't use this pkg", in.name + L" " + in.error + L".", L"OK", L"", nullptr);
        return;
    }
    wstring path = in.path;
    unsigned long long bytes = in.unpacked;
    ask(L"Install this DLC?",
        pkg::wide(in.content_id) + L"\n" + std::to_wstring(in.files) + L" files, " + show_size(bytes) +
            L".\n\nFiles already in the game's folder are kept. A DLC file installed here is used in place of any copy with the same name in the extra game data folder.",
        L"Install", L"Cancel", [path, bytes] { upd_start_job({path}, false, bytes); });
}

float upd_card_text(const wstring& s, float x, float y, float w, COLORREF c) {
    float h = text_height(s, w, F_BODY) + 2;
    text(s, x, y, w, h, F_BODY, c, DT_LEFT | DT_WORDBREAK);
    return h;
}

void draw_updates(float x, float y) {
    if (!g_upd_scanned) upd_scan();
    const int own = pkg::installed_version(g_cfg[L"hdd0"]);
    const int used = game_version();
    const wstring problem = version_problem();
    const bool busy = g_upd_busy;

    // where things stand
    float th = problem.empty() ? 22 : text_height(problem, kCW - 36, F_BODY) + 2;
    float ch = 62 + th;
    rrect(x, y, kCW, ch, 12, C_CARD);
    circle(x + 23, y + 26, 5, problem.empty() ? C_GREEN : C_AMBER);
    wstring head = used < 0 ? L"No update data found" : L"Game data version " + pkg::show_version(used);
    text(head + L"  ·  this build needs " + pkg::show_version(kGameVersion), x + 38, y + 12, kCW - 56, 28, F_VALUE, C_TEXT);
    if (!problem.empty()) text(problem, x + 18, y + 48, kCW - 36, th, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
    else text(own == used ? L"Installed in this build's own folder." : L"Read from the extra game data folder. Install below to stop relying on it.", x + 18, y + 48, kCW - 36, th, F_BODY, C_MUTED);
    y += ch + 18;

    // The game removes its update files once it has unpacked them. Read through from RPCS3's copy, they look new again on every boot.
    if (own == kGameVersion && g_cfg[L"hdd0_read"] != L"none" && !busy) {
        const wstring msg = L"The game is also reading the extra game data folder. If that's an RPCS3 folder, it can bring old update files back, and the game then quits a few seconds after Play. Your saves in this build aren't affected.";
        const float h = text_height(msg, kCW - 190, F_BODY) + 2;
        rrect(x, y, kCW, std::max(h + 24, 60.f), 12, C_CARD);
        circle(x + 23, y + 21, 5, C_AMBER);
        text(msg, x + 38, y + 12, kCW - 190, h, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
        button(L"Stop using it", x + kCW - 136, y + 12, 118, 36, [] { rpcs3_folder_off(); });
        y += std::max(h + 24, 60.f) + 18;
    }

    // while installing
    if (busy) {
        rrect(x, y, kCW, 112, 12, C_CARD);
        const unsigned long long done = g_upd_pr->done, total = g_upd_pr->total;
        const int cur = g_upd_pr->current;
        const bool merging = g_upd_merging;
        wstring name;
        if (cur > 0 && cur <= (int)g_upd_names.size()) name = g_upd_names[cur - 1].substr(g_upd_names[cur - 1].find_last_of(L'\\') + 1);
        if (merging) text(L"Unpacking the updates into the game data, as the game would on its first boot", x + 18, y + 12, kCW - 36, 24, F_BODY_B, C_TEXT);
        else text(L"Installing " + std::to_wstring(cur) + L" of " + std::to_wstring(g_upd_names.size()) + L"  ·  " + name, x + 18, y + 12, kCW - 36, 24, F_BODY_B, C_TEXT);
        const float frac = total ? std::min(1.f, (float)((double)done / (double)total)) : 0;
        rrect(x + 18, y + 44, kCW - 36, 10, 5, C_CTRL);
        if (frac > 0.01f) rrect(x + 18, y + 44, (kCW - 36) * frac, 10, 5, C_ACCENT);
        const double secs = (GetTickCount64() - (merging ? (ULONGLONG)g_upd_merge_started : g_upd_started)) / 1000.0;
        wchar_t b[128];
        if (secs > 3 && done > 0) swprintf(b, 128, L"%s of %s  ·  about %.0f min left", show_size(done).c_str(), show_size(total).c_str(), ((double)total - (double)done) / ((double)done / secs) / 60 + 0.5);
        else swprintf(b, 128, L"%s of %s", show_size(done).c_str(), show_size(total).c_str());
        text(b, x + 18, y + 66, kCW - 180, 28, F_SMALL, C_MUTED);
        pkg::Progress* pr = g_upd_pr;
        if (pr->cancel) text(L"Stopping...", x + kCW - 130, y + 64, 112, 34, F_SMALL, C_MUTED);
        else button(L"Cancel", x + kCW - 118, y + 64, 100, 34, [pr] { pr->cancel = true; });
        y += 112 + 18;
    } else if (!g_upd_result.empty()) {
        float h = text_height(g_upd_result, kCW - 56, F_BODY) + 2;
        rrect(x, y, kCW, h + 24, 12, C_CARD);
        circle(x + 23, y + 12 + h / 2, 5, g_upd_result_ok ? C_GREEN : C_AMBER);
        text(g_upd_result, x + 38, y + 12, kCW - 56, h, F_BODY, C_TEXT, DT_LEFT | DT_WORDBREAK);
        y += h + 24 + 18;
    }

    // the key
    pkg::u8 key[16];
    const int key_state = pkg::read_key(keys_file(), key);
    if (key_state != 2) {
        const wstring msg = key_state == 0 ? L"Sony's update pkgs are encrypted, and this launcher doesn't include the key. Create ps3_keys.txt next to GT6.exe, with a line \"PKG_KEY = \" and the 32-digit key from the PS3 homebrew tools you already use, then press Rescan."
                          : key_state == 1 ? L"Add a line \"PKG_KEY = \" to ps3_keys.txt, next to GT6.exe, with the 32-digit key from the PS3 homebrew tools you already use, then press Rescan."
                                           : L"The PKG_KEY line in ps3_keys.txt, next to GT6.exe, should be 32 hex digits. Fix it, then press Rescan.";
        float h = text_height(msg, kCW - 56, F_BODY) + 2;
        rrect(x, y, kCW, h + 24, 12, C_CARD);
        circle(x + 23, y + 12 + 9, 5, C_AMBER);
        text(msg, x + 38, y + 12, kCW - 56, h, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
        y += h + 24 + 18;
    }

    y = draw_setup(x, y);

    // the folder
    draw_section(L"Your update files", x, y);
    y += 26;
    rrect(x, y, kCW, 58, 10, C_CARD);
    text(L"Folder holding the update .pkg files", x + 14, y + 5, kCW - 200, 20, F_SMALL, C_MUTED);
    text(updates_dir(), x + 14, y + 26, kCW - 230, 24, F_BODY, C_TEXT);
    button(L"Browse", x + kCW - 200, y + 14, 88, 30, [] {
        BROWSEINFOW bi{};
        bi.hwndOwner = g_main;
        bi.lpszTitle = L"Folder holding the update .pkg files";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
        if (PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi)) {
            wchar_t b[MAX_PATH];
            if (SHGetPathFromIDListW(id, b)) {
                g_cfg[L"updates_dir"] = b;
                save_now();
                upd_scan();
            }
            CoTaskMemFree(id);
        }
    });
    button(L"Rescan", x + kCW - 104, y + 14, 88, 30, [] { upd_scan(); });
    y += 58 + 8;
    rrect(x, y, kCW, 58, 10, C_CARD);
    text(L"Installs to (set by the Game data and saves folder under Locations)",x + 14, y + 5, kCW - 130, 20, F_SMALL, C_MUTED);
    const wstring install_to = g_cfg[L"hdd0"] + pkg::kGameDir;
    text(install_to, x + 14, y + 26, kCW - 130, 24, F_BODY, C_TEXT);
    button(L"Open", x + kCW - 104, y + 14, 88, 30, [install_to] {
        wstring dir = install_to;
        while (!dir_exists(dir) && dir.size() > 3) dir = folder_of(dir);
        ShellExecuteW(g_main, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    });
    y += 58 + 14;

    // what's there
    const UpdPlan plan = upd_plan(own);
    std::set<const pkg::Info*> planned(plan.install.begin(), plan.install.end());
    // Stopped after a pkg's last file, with none left to run: the version already tells the rest.
    if (!busy && !g_upd_scanning && plan.install.empty() && own >= 0 && install_unfinished()) DeleteFileW((g_cfg[L"hdd0"] + pkg::kGameDir + kInstallMarker).c_str());
    if (g_upd_scanning) {
        text(L"Reading the pkg files...", x, y, kCW, 24, F_BODY, C_MUTED);
        y += 32;
    } else if (g_upd_list.empty()) {
        text(L"No .pkg files in this folder.", x, y, kCW, 24, F_BODY, C_MUTED);
        y += 32;
    } else {
        // pkgs already in (an older launcher, or a stop part way) but not unpacked yet: the game would do it on Play
        if (plan.install.empty() && !busy && own >= 0 && upd_unpack_pending()) {
            button(L"Unpack the updates", x, y, 180, 40, [] { upd_start_job({}, true, 0); }, true);
            text(L"Otherwise the game does it the first time you press Play, which takes several minutes", x + 194, y, kCW - 194, 40, F_BODY, C_MUTED);
            y += 52;
        }
        if (!plan.install.empty() && !busy) {
            const unsigned long long bytes = plan.bytes;
            const size_t n = plan.install.size();
            button(L"Install " + std::to_wstring(n) + (n == 1 ? L" update" : L" updates"), x, y, 180, 40, [bytes, n] {
                ask(L"Install the updates?",
                    std::to_wstring(n) + L" update(s), about " + show_size(bytes) + L" on disk, go into the build's own game folder. Your saves aren't touched. You can cancel and carry on later.",
                    L"Install", L"Cancel", [] { upd_install_chain(); });
            }, true);
            text(L"About " + show_size(plan.bytes) + L" on disk", x + 194, y, kCW - 194, 40, F_BODY, C_MUTED);
            y += 52;
        }
        if (!plan.blocked.empty()) {
            y += upd_card_text(plan.blocked, x, y, kCW, C_AMBER) + 10;
        }
        for (const pkg::Info& in : g_upd_list) {
            rrect(x, y, kCW, 34, 8, C_CARD);
            wstring left, state;
            COLORREF c = C_MUTED;
            if (!in.error.empty()) {
                left = in.name;
                state = in.error;
                c = C_AMBER;
            } else if (in.is_update()) {
                left = L"Update " + pkg::show_version(in.version) + L"  ·  " + show_size(in.bytes);
                if (planned.count(&in)) state = L"Ready to install", c = C_TEXT;
                else if (own >= in.version) state = L"Installed", c = C_GREEN;
                else if (in.version > kGameVersion) state = L"Newer than this build uses";
                else state = L"Waiting for an earlier update";
            } else {
                left = in.name;
                state = L"Not an update: use Install a DLC pkg";
            }
            text(left, x + 14, y, kCW * 0.5f, 34, F_BODY, C_TEXT);
            text(state, x + kCW * 0.5f, y, kCW * 0.5f - 14, 34, F_SMALL, c, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            y += 38;
        }
        y += 6;
    }

    // DLC
    y += 12;
    draw_section(L"DLC", x, y);
    y += 26;
    draw_dlc_row(x, y);
    y += 58 + 10;
    if (!busy) button(L"Install a DLC pkg...", x, y, 180, 36, [] { upd_install_dlc(); });
    y += 36 + 24;
    g_page_h[P_FILES] = y + g_scroll[P_FILES];
}
