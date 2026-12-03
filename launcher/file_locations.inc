// The Locations section of the launcher's Game files page, simple view: what the game uses, whether each one is there, and
// Find my files, which looks for anything missing and fills it in. Every path can still be typed under Edit paths by hand.
// Included by gt6_launcher.cpp after game_setup.inc (it reads g_setup).

namespace finder {

std::atomic<bool> g_busy{false};
bool g_ran;          // the launcher runs it once by itself when something is missing
wstring g_result;    // what the last search did
bool g_result_ok;

struct Found {
    wstring v[kNumPaths];  // a path for each row that was missing and has been found, else empty
};

int row_of(const wchar_t* key) {
    for (int i = 0; i < kNumPaths; i++)
        if (!wcscmp(kPaths[i].key, key)) return i;
    return 0;
}

// The PAL disc this build is made from. A disc image has "PlayStation3" and its product code at 0x800.
bool is_gt6_iso(const wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char b[0x40] = {};
    bool ok = !_fseeki64(f, 0x800, SEEK_SET) && fread(b, 1, sizeof(b), f) == sizeof(b);
    fclose(f);
    return ok && !memcmp(b, "PlayStation3", 12) && !memcmp(b + 0x10, "BCES-01893", 10);
}
bool is_gt6_disc_folder(const wstring& dir) {
    if (!file_exists(dir + L"\\PS3_DISC.SFB")) return false;
    FILE* f = _wfopen((dir + L"\\PS3_GAME\\PARAM.SFO").c_str(), L"rb");
    if (!f) return false;
    char b[4096];
    const size_t n = fread(b, 1, sizeof(b), f);
    fclose(f);
    const char* id = "BCES01893";
    return std::search(b, b + n, id, id + 9) != b + n;
}

struct Walk {
    ULONGLONG deadline;
    int visited = 0;
    wstring disc;
};
bool skip_dir(const wchar_t* n) {
    static const wchar_t* const skip[] = {L"Windows", L"Program Files", L"Program Files (x86)", L"ProgramData", L"$Recycle.Bin", L"System Volume Information",
                                          L"Recovery", L"$WinREAgent", L"AppData", L"node_modules", L".git", L"toolchain", L"third_party", L"generated",
                                          L"shader_cache", L"dev_flash", L"dev_hdd0", L"obj"};
    for (const wchar_t* s : skip)
        if (!_wcsicmp(n, s)) return true;
    return false;
}
// Looks depth folders down. Junctions are skipped, so a work copy's links into another folder aren't searched twice.
void walk(const wstring& dir, int depth, Walk& w) {
    if (!w.disc.empty() || GetTickCount64() > w.deadline || ++w.visited > 300000) return;
    if (is_gt6_disc_folder(dir)) {
        w.disc = dir;
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<wstring> subs;
    do {
        const wchar_t* n = fd.cFileName;
        if (!wcscmp(n, L".") || !wcscmp(n, L"..")) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (depth > 0 && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !skip_dir(n)) subs.push_back(dir + L"\\" + n);
            continue;
        }
        const size_t len = wcslen(n);
        const unsigned long long size = ((unsigned long long)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        if (len > 4 && !_wcsicmp(n + len - 4, L".iso") && size > (1ull << 30) && is_gt6_iso(dir + L"\\" + n)) {
            w.disc = dir + L"\\" + n;
            break;
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (const wstring& s : subs) walk(s, depth - 1, w);
}
wstring known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

Found run(std::map<wstring, wstring> cfg, wstring launcher_dir) {
    Found r;
    auto missing = [&](const wchar_t* key) {
        const PathRow& p = kPaths[row_of(key)];
        return !path_found(p, cfg[key]);
    };
    auto take = [&](const wchar_t* key, const wstring& v) {
        r.v[row_of(key)] = v;
        cfg[key] = v;
    };
    // the game build: next to this launcher
    if (missing(L"gt6_exe") && file_exists(launcher_dir + L"\\GT6.exe")) take(L"gt6_exe", launcher_dir + L"\\GT6.exe");
    const wstring exe_dir = folder_of(cfg[L"gt6_exe"]), top = folder_of(exe_dir);
    // the game program and firmware: Set up game files puts them in game_files, a developer copy keeps them under work
    if (missing(L"elf"))
        for (const wstring& c : {exe_dir + L"\\game_files\\EMAIN-1.22.elf", top + L"\\work\\self\\EMAIN-1.22.elf"})
            if (file_exists(c)) {
                take(L"elf", c);
                break;
            }
    if (missing(L"modules"))
        for (const wstring& c : {exe_dir + L"\\game_files", top + L"\\work\\firmware"})
            if (file_exists(c + L"\\libsre.bin") && file_exists(c + L"\\libfiber.bin")) {
                take(L"modules", c);
                break;
            }
    // saves: the game makes the folder on its first run, so only an empty setting needs a place
    if (cfg[L"hdd0"].empty()) take(L"hdd0", dir_exists(top + L"\\run") ? top + L"\\run\\dev_hdd0" : exe_dir + L"\\dev_hdd0");
    // the disc: near where it was, then the usual places, then each drive
    if (missing(L"iso")) {
        Walk w;
        w.deadline = GetTickCount64() + 30000;
        std::vector<std::pair<wstring, int>> roots;
        wstring was = folder_of(cfg[L"iso"]);
        for (int up = 0; up < 3 && !was.empty(); up++, was = folder_of(was))
            if (dir_exists(was)) {
                roots.push_back({was, 3});
                break;
            }
        roots.push_back({known_folder(FOLDERID_Downloads), 5});
        roots.push_back({known_folder(FOLDERID_Desktop), 4});
        roots.push_back({known_folder(FOLDERID_Documents), 4});
        roots.push_back({top, 3});
        roots.push_back({known_folder(FOLDERID_Profile), 3});
        wchar_t drives[256];
        DWORD n = GetLogicalDriveStringsW(255, drives);
        for (const wchar_t* d = drives; n && *d; d += wcslen(d) + 1)
            if (GetDriveTypeW(d) == DRIVE_FIXED) roots.push_back({wstring(d, 2), 4});
        std::set<wstring> seen;
        for (auto& [dir, depth] : roots) {
            if (dir.empty() || !seen.insert(dir).second) continue;
            walk(dir, depth, w);
            if (!w.disc.empty()) break;
        }
        if (!w.disc.empty()) take(L"iso", w.disc);
    }
    return r;
}

void start(bool by_hand) {
    if (g_busy) return;
    g_busy = true;
    g_ran = true;
    if (by_hand) g_result.clear();
    std::thread([cfg = g_cfg, dir = g_dir, wnd = g_main] {
        auto* f = new Found(run(cfg, dir));
        PostMessageW(wnd, WM_FIND_DONE, 0, (LPARAM)f);
    }).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}

// Back on the window's thread: fill in what was found, and only where it's still missing.
void done(Found* f) {
    g_busy = false;
    wstring names;
    int n = 0;
    for (int i = 0; i < kNumPaths; i++) {
        if (f->v[i].empty() || (path_found(kPaths[i], g_cfg[kPaths[i].key]) && !g_cfg[kPaths[i].key].empty())) continue;
        g_cfg[kPaths[i].key] = f->v[i];
        if (g_edits[i]) SetWindowTextW(g_edits[i], f->v[i].c_str());
        static const wchar_t* const said[kNumPaths] = {L"the game build", L"the game disc", L"", L"a saves folder", L"the game program", L"the firmware modules"};
        if (*said[i]) names += (n++ ? L", " : L"") + wstring(said[i]);
    }
    delete f;
    // what Find can still help with: the game program has its own button on the Setup tab
    const int left = !path_found(kPaths[row_of(L"gt6_exe")], g_cfg[L"gt6_exe"]) + !path_found(kPaths[row_of(L"iso")], g_cfg[L"iso"]);
    if (n) {
        save_now();
        setup_check();
        upd_scan();  // the updates folder and key file sit next to the disc's folder
    }
    g_result_ok = !left;
    if (n) g_result = L"Found " + names + L".";
    else if (left) g_result = L"Nothing new was found. Use Change to pick it yourself.";
    else g_result = L"Nothing else to find: the disc and game build are already in place.";
    if (n && left) g_result += L" Still missing: " + std::to_wstring(left) + L".";
    InvalidateRect(g_main, nullptr, FALSE);
}

}  // namespace finder

// Opens the folder holding a path; a file is shown selected.
void show_in_explorer(const wstring& p) {
    if (dir_exists(p)) {
        ShellExecuteW(g_main, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (file_exists(p)) {
        const wstring args = L"/select,\"" + p + L"\"";
        ShellExecuteW(g_main, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    } else {
        wstring d = folder_of(p);
        while (!d.empty() && !dir_exists(d)) d = folder_of(d);
        if (!d.empty()) ShellExecuteW(g_main, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
}

// One thing the game uses: its name, where it is, and whether it's there.
struct LocRow {
    const wchar_t* title;
    wstring path;
    const wchar_t* state;
    COLORREF dot;
    wstring note;  // a line under the path when there's something to say
};
float draw_loc_row(const LocRow& r, float x, float y, const std::function<void(float, float)>& buttons) {
    const float h = r.note.empty() ? 66 : 86;
    rrect(x, y, kCW, h, 10, C_CARD);
    text(r.title, x + 16, y + 10, 260, 22, F_BODY_B, C_TEXT);
    circle(x + 286, y + 21, 4.5f, r.dot);
    text(r.state, x + 296, y + 10, 150, 22, F_SMALL, r.dot == C_AMBER ? C_AMBER : C_MUTED);
    text(r.path.empty() ? wstring(L"Not chosen") : r.path, x + 16, y + 36, kCW - 230, 20, F_SMALL, C_DIM, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_PATH_ELLIPSIS);
    if (!r.note.empty()) text(r.note, x + 16, y + 58, kCW - 230, 20, F_SMALL, r.dot == C_AMBER ? C_AMBER : C_MUTED);
    buttons(x + kCW - 204, y + (h - 32) / 2);
    return h;
}

void browse_path(int idx);  // gt6_launcher.cpp

void draw_locations(float x, float y) {
    using namespace finder;
    const int I_EXE = row_of(L"gt6_exe"), I_ISO = row_of(L"iso"), I_READ = row_of(L"hdd0_read"), I_HDD = row_of(L"hdd0"), I_ELF = row_of(L"elf");
    if (!g_setup_checked) setup_check();
    const wstring& iso = g_cfg[L"iso"];
    const bool exe_ok = file_exists(g_cfg[L"gt6_exe"]);
    const bool disc_ok = path_found(kPaths[I_ISO], iso);
    const bool files_there = file_exists(g_cfg[L"elf"]) && dir_exists(g_cfg[L"modules"]);
    const bool prog_ok = files_there && (g_setup_checking || (g_setup.ok[0] && g_setup.ok[1] && g_setup.ok[2]));
    const wstring problem = version_problem();
    const int missing = !exe_ok + !disc_ok + !prog_ok;
    const bool busy = g_busy;

    // where things stand
    wstring head, sub;
    COLORREF dot = C_GREEN;
    if (busy) {
        head = L"Looking for your game files...", sub = L"Checking Downloads, Documents, the Desktop and your drives. It takes up to half a minute.", dot = C_MUTED;
    } else if (missing) {
        head = missing == 1 ? L"1 thing to sort out" : std::to_wstring(missing) + L" things to sort out", dot = C_AMBER;
        sub = !exe_ok      ? L"GT6.exe isn't where the launcher expects it. Keep this launcher in the same folder as GT6.exe."
              : !disc_ok   ? L"Press Find my files, or use Change to pick your Gran Turismo 6 disc image."
                           : L"The game program and firmware are made from your own update files on the Setup tab.";
    } else if (!problem.empty()) {
        head = L"Files found, but updates are needed", sub = L"Install the game updates on the Setup tab.", dot = C_AMBER;
    } else {
        head = L"Everything is in place", sub = L"The game has all it needs. Press Play on the Home page.";
    }
    const float sh = text_height(sub, kCW - 220, F_BODY) + 2;
    const float ch = std::max(76.f, 44 + sh + 12);
    rrect(x, y, kCW, ch, 12, C_CARD);
    circle(x + 23, y + 26, 5, dot);
    text(head, x + 38, y + 12, kCW - 240, 28, F_VALUE, C_TEXT);
    text(sub, x + 18, y + 44, kCW - 220, sh, F_BODY, C_MUTED, DT_LEFT | DT_WORDBREAK);
    if (!busy) {
        if (missing || problem.empty()) button(L"Find my files", x + kCW - 164, y + (ch - 38) / 2, 146, 38, [] { start(true); }, !exe_ok || !disc_ok);
        else button(L"Go to Setup", x + kCW - 164, y + (ch - 38) / 2, 146, 38, [] { g_files_section = 0; update_edits_visible(); InvalidateRect(g_main, nullptr, FALSE); }, true);
    }
    y += ch + 10;
    if (!g_result.empty() && !busy) {
        text(g_result, x + 4, y, kCW - 8, 22, F_SMALL, g_result_ok ? C_GREEN : C_AMBER);
        y += 26;
    }
    y += 8;

    draw_section(L"What the game uses", x, y);
    y += 26;
    auto change_open = [](int idx) {
        return [idx](float bx, float by) {
            button(L"Change", bx, by, 96, 32, [idx] { browse_path(idx); });
            button(L"Open", bx + 104, by, 96, 32, [idx] { show_in_explorer(g_cfg[kPaths[idx].key]); });
        };
    };
    if (!exe_ok) {
        y += draw_loc_row({L"Game build (GT6.exe)", g_cfg[L"gt6_exe"], L"Missing", C_AMBER}, x, y, change_open(I_EXE)) + 8;
    }
    y += draw_loc_row({L"Game disc", iso, disc_ok ? L"Found" : L"Missing", disc_ok ? C_GREEN : C_AMBER,
                       disc_ok ? L"" : L"Your Gran Turismo 6 disc (BCES01893): an .iso, or a folder with PS3_DISC.SFB"},
                      x, y, change_open(I_ISO)) + 8;
    {
        const wstring& elf = g_cfg[L"elf"];
        const wstring& mods = g_cfg[L"modules"];
        const wstring where = elf.empty() && mods.empty() ? L"Not made yet"
                              : !_wcsicmp(folder_of(elf).c_str(), mods.c_str()) ? mods
                                                                                : folder_of(elf) + L"  and  " + mods;
        const wchar_t* state = g_setup_checking && files_there ? L"Checking" : prog_ok ? L"Ready" : files_there ? L"Wrong version" : L"Not set up";
        LocRow r{L"Game program and firmware", where, state, g_setup_checking && files_there ? C_MUTED : prog_ok ? C_GREEN : C_AMBER,
                 prog_ok ? L"" : L"Made from your own update files: press Set up game files on the Setup tab"};
        y += draw_loc_row(r, x, y, [prog_ok, I_ELF](float bx, float by) {
                 if (prog_ok) {
                     button(L"Open", bx + 104, by, 96, 32, [I_ELF] { show_in_explorer(g_cfg[kPaths[I_ELF].key]); });
                 } else {
                     button(L"Go to Setup", bx + 64, by, 136, 32, [] {
                         g_files_section = 0;
                         update_edits_visible();
                         InvalidateRect(g_main, nullptr, FALSE);
                     }, true);
                 }
             }) + 8;
    }
    {
        const bool there = dir_exists(g_cfg[L"hdd0"]);
        y += draw_loc_row({L"Saves and game data", g_cfg[L"hdd0"], there ? L"Found" : L"Made on first Play", there ? C_GREEN : C_DIM}, x, y, change_open(I_HDD)) + 8;
    }
    {
        const wstring& ro = g_cfg[L"hdd0_read"];
        const bool off = ro.empty() || ro == L"none";
        const bool there = !off && dir_exists(ro);
        LocRow r{L"RPCS3 game data (optional)", off ? wstring(L"Not used") : ro, off ? L"Off" : there ? L"On" : L"Missing", off ? C_DIM : there ? C_GREEN : C_AMBER,
                 off ? L"" : L"Read only, from an RPCS3 install. Not needed once the updates are installed here."};
        y += draw_loc_row(r, x, y, [off, I_READ](float bx, float by) {
                 button(off ? L"Choose" : L"Change", bx, by, 96, 32, [I_READ] { browse_path(I_READ); });
                 if (!off) button(L"Turn off", bx + 104, by, 96, 32, [] { rpcs3_folder_off(); });
             }) + 8;
    }
    g_page_h[P_FILES] = y + 24 + g_scroll[P_FILES];
}
