// The Set up game files step on the launcher's Game files page: makes the game program and firmware modules GT6.exe loads from the player's own
// update files and PS3UPDAT.PUP (self_decrypt.inc does the work). The build holds only these fingerprints, never the files.
// If GT6.exe is recompiled from different inputs, update them.
struct BuildFile {
    const wchar_t* name;
    const char* sha256;
    const char* inside_pup;  // path ending in the firmware; null for the game program
    unsigned base;           // load address of a module
};
const BuildFile kBuildFiles[] = {
    {L"EMAIN-1.22.elf", "d65b7e9c68b6eda6cb838d9d36de268d8ce248bdd4bc41e4c9f58b01b5ee19fd", nullptr, 0},
    {L"libsre.bin", "1d345e170c67b73d74a1b421e0301267b816d05fa78d48af92a2a29e1394c798", "sys/external/libsre.sprx", 0x0e000000},
    {L"libfiber.bin", "1d0841aed9f531d65a48b5bfe3ede52c7bfb52f96d5f1c059ba9f87b7893868d", "sys/external/libfiber.sprx", 0x0e100000},
};
const wchar_t* const kFirmwareVersion = L"4.93";
const size_t kMainSelfSize = 9209104;  // the 1.22 EMAIN.SELF; an older one can sit at USRDIR\EMAIN.SELF
typedef std::array<self::u8, 16> u8_key;

struct SetupCheck {
    bool ok[3] = {};
};
SetupCheck g_setup;  // what's in place now
bool g_setup_checked, g_setup_checking;
std::atomic<bool> g_setup_busy{false};
std::atomic<int> g_setup_step{0};
wstring g_setup_result;
bool g_setup_result_ok;

wstring keys_file();
wstring pup_path() {
    const wstring& set = g_cfg[L"pup"];
    if (!set.empty()) return set;
    return folder_of(folder_of(g_cfg[L"iso"])) + L"\\Firmware\\PS3UPDAT.PUP";
}
wstring setup_out_dir() { return folder_of(g_cfg[L"gt6_exe"]) + L"\\game_files"; }

bool file_has_sha(const wstring& path, const char* sha) {
    self::Bytes d;
    return self::read_file(path, &d, 1ull << 31) && self::sha256_hex(d) == sha;
}
void setup_check() {
    if (g_setup_checking) return;
    g_setup_checking = g_setup_checked = true;
    std::thread([elf = g_cfg[L"elf"], modules = g_cfg[L"modules"], wnd = g_main] {
        auto* r = new SetupCheck;
        r->ok[0] = file_has_sha(elf, kBuildFiles[0].sha256);
        r->ok[1] = file_has_sha(modules + L"\\" + kBuildFiles[1].name, kBuildFiles[1].sha256);
        r->ok[2] = file_has_sha(modules + L"\\" + kBuildFiles[2].name, kBuildFiles[2].sha256);
        PostMessageW(wnd, WM_SETUP_CHECKED, 0, (LPARAM)r);
    }).detach();
}

bool write_verified(const wstring& dir, const wchar_t* name, const self::Bytes& d) {
    pkg::make_dirs(dir);
    const wstring target = dir + L"\\" + name, tmp = target + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    const bool wrote = fwrite(d.data(), 1, d.size(), f) == d.size();
    fclose(f);
    if (wrote && MoveFileExW(tmp.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    DeleteFileW(tmp.c_str());
    return false;
}
wstring missing_keys_text(const std::set<std::string>& m) {
    wstring s = L"ps3_keys.txt is missing:";
    bool first = true;
    for (auto& n : m) {
        s += (first ? L" " : L", ") + pkg::wide(n);
        first = false;
    }
    return s + L". Each line is a name, then =, then the hex digits.";
}
struct SetupOutcome {
    wstring error;  // empty when all went well
    wstring elf, modules;
};
// Runs beside the window. Nothing is written until a file matches its fingerprint.
SetupOutcome setup_run(wstring keys_path, wstring hdd0, wstring hdd0_read, wstring pup, wstring out_dir, std::atomic<int>& step) {
    SetupOutcome o;
    self::Keys keys(keys_path);
    std::set<std::string> missing;
    std::string err;
    // the game program
    step = 1;
    self::Bytes in, loader, loader_elf, elf;
    // The game unpacks TPPS-01.22 on its first boot and moves this program up a folder, so look in both places.
    const wstring usrdir = wstring(pkg::kGameDir) + L"\\USRDIR\\";
    bool have_main = false;
    for (const wstring& root : {hdd0, hdd0_read})
        for (const wchar_t* rel : {L"TPPS-01.22\\EMAIN.SELF", L"EMAIN.SELF"})
            if (!have_main && !root.empty() && self::read_file(root + usrdir + rel, &in, 1ull << 30) && in.size() == kMainSelfSize) have_main = true;
    bool have_loader = false;
    for (const wstring& root : {hdd0, hdd0_read})
        if (!have_loader && !root.empty()) have_loader = self::read_file(root + usrdir + L"EBOOT.BIN", &loader, 1ull << 28);
    if (!have_main || !have_loader) {
        o.error = L"The 1.22 game program isn't there yet. Install the updates first.";
        return o;
    }
    // The loader opens with the standard key and holds the game's own licence key, which opens the game program.
    u8_key klic{};
    bool elf_ok = self::self_to_elf(loader, keys, &missing, &loader_elf, &err);
    if (elf_ok) {
        elf_ok = self::find_klic(loader_elf, in, keys, &missing, klic.data());
        if (!elf_ok && missing.empty()) {
            o.error = L"Couldn't find the game's licence key in EBOOT.BIN. Check it came from BCES01893 update 1.22.";
            return o;
        }
    }
    if (elf_ok) elf_ok = self::self_to_elf(in, keys, &missing, &elf, &err, klic.data());
    // Report every missing key at once, so the player only edits the file one time.
    if (!elf_ok && missing.empty()) {
        o.error = L"The 1.22 EMAIN.SELF " + pkg::wide(err) + L".";
        return o;
    }
    if (elf_ok && self::sha256_hex(elf) != kBuildFiles[0].sha256) {
        o.error = L"The decrypted game program isn't the exact 1.22 PAL file this build needs. Check it came from BCES01893 update 1.22.";
        return o;
    }
    // the firmware modules
    step = 2;
    std::map<std::string, self::Bytes> wanted;
    for (const BuildFile& b : kBuildFiles)
        if (b.inside_pup) wanted[b.inside_pup];
    std::string version;
    if (!file_exists(pup)) {
        o.error = L"Sony's firmware file wasn't found. Download PS3UPDAT.PUP (version " + wstring(kFirmwareVersion) + L") from PlayStation's PS3 system software page and choose it here.";
        return o;
    }
    const bool pup_ok = self::pup_extract(pup, keys, &missing, &wanted, &version, &err);
    if (!missing.empty()) {
        o.error = missing_keys_text(missing);
        return o;
    }
    if (!pup_ok) {
        o.error = L"The firmware file " + pkg::wide(err) + L".";
        return o;
    }
    std::vector<std::pair<const BuildFile*, self::Bytes>> images;
    std::vector<std::pair<wstring, self::Bytes>> prxs;  // the decrypted modules too: Build GT6.exe translates them (build_game.ps1)
    for (const BuildFile& b : kBuildFiles) {
        if (!b.inside_pup) continue;
        self::Bytes prx, img;
        if (!self::self_to_elf(wanted[b.inside_pup], keys, &missing, &prx, &err) && missing.empty()) {
            o.error = L"A firmware module " + pkg::wide(err) + L".";
            return o;
        }
        if (!missing.empty()) continue;
        if (!self::prx_to_image(prx, b.base, &img, &err)) {
            o.error = L"A firmware module " + pkg::wide(err) + L".";
            return o;
        }
        if (self::sha256_hex(img) != b.sha256) {
            o.error = L"This firmware file is version " + pkg::wide(version) + L", and its modules aren't the ones this build was made from (version " + kFirmwareVersion + L").";
            return o;
        }
        images.emplace_back(&b, std::move(img));
        wstring prx_name = b.name;
        prx_name.replace(prx_name.size() - 4, 4, L".prx");
        prxs.emplace_back(prx_name, std::move(prx));
    }
    if (!missing.empty()) {
        o.error = missing_keys_text(missing);
        return o;
    }
    // all good: put them in place
    step = 3;
    if (!write_verified(out_dir, kBuildFiles[0].name, elf)) {
        o.error = L"Couldn't write to " + out_dir + L".";
        return o;
    }
    for (auto& i : images)
        if (!write_verified(out_dir, i.first->name, i.second)) {
            o.error = L"Couldn't write to " + out_dir + L".";
            return o;
        }
    for (auto& p : prxs)
        if (!write_verified(out_dir, p.first.c_str(), p.second)) {
            o.error = L"Couldn't write to " + out_dir + L".";
            return o;
        }
    o.elf = out_dir + L"\\" + kBuildFiles[0].name;
    o.modules = out_dir;
    return o;
}
void setup_start() {
    if (g_setup_busy || g_upd_busy) return;
    g_setup_busy = true;
    g_setup_result.clear();
    std::thread([keys = keys_file(), hdd0 = g_cfg[L"hdd0"], read = g_cfg[L"hdd0_read"], pup = pup_path(), dir = setup_out_dir(), wnd = g_main] {
        auto* o = new SetupOutcome(setup_run(keys, hdd0, read, pup, dir, g_setup_step));
        PostMessageW(wnd, WM_SETUP_DONE, 0, (LPARAM)o);
    }).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}
void setup_done(SetupOutcome* o) {
    g_setup_busy = false;
    g_setup_step = 0;
    g_setup_result_ok = o->error.empty();
    g_setup_result = g_setup_result_ok ? L"Done. The game program and firmware modules are ready." : o->error;
    if (g_setup_result_ok) {
        for (int i = 0; i < kNumPaths; i++) {
            const wstring v = !wcscmp(kPaths[i].key, L"elf") ? o->elf : !wcscmp(kPaths[i].key, L"modules") ? o->modules : wstring();
            if (v.empty()) continue;
            g_cfg[kPaths[i].key] = v;
            if (g_edits[i]) SetWindowTextW(g_edits[i], v.c_str());
        }
        save_now();
    }
    delete o;
    setup_check();
}

float draw_setup(float x, float y) {
    if (!g_setup_checked) setup_check();
    draw_section(L"Game program and firmware", x, y);
    y += 26;
    const bool all_ok = g_setup.ok[0] && g_setup.ok[1] && g_setup.ok[2];
    const wchar_t* const labels[3] = {L"Game program (EMAIN 1.22)", L"Firmware module libsre", L"Firmware module libfiber"};
    rrect(x, y, kCW, 28 * 3 + 12, 10, C_CARD);
    for (int i = 0; i < 3; i++) {
        const float ry = y + 6 + 28 * i;
        text(labels[i], x + 14, ry, kCW * 0.6f, 28, F_BODY, C_TEXT);
        const bool ok = g_setup.ok[i];
        const COLORREF c = g_setup_checking ? C_MUTED : ok ? C_GREEN : C_AMBER;
        circle(x + kCW - 118, ry + 14, 4, c);
        text(g_setup_checking ? L"Checking" : ok ? L"Ready" : L"Not set up", x + kCW - 108, ry, 94, 28, F_SMALL, ok ? C_MUTED : c);
    }
    y += 28 * 3 + 12 + 8;
    if (all_ok && !g_setup_busy && g_setup_result.empty()) return y + 12;  // nothing to set up: the firmware file isn't needed
    rrect(x, y, kCW, 58, 10, C_CARD);
    text(L"Sony's firmware file (PS3UPDAT.PUP, version " + wstring(kFirmwareVersion) + L")", x + 14, y + 5, kCW - 130, 20, F_SMALL, C_MUTED);
    text(pup_path(), x + 14, y + 26, kCW - 130, 24, F_BODY, file_exists(pup_path()) ? C_TEXT : C_AMBER);
    button(L"Browse", x + kCW - 104, y + 14, 88, 30, [] {
        wchar_t b[MAX_PATH] = {};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = g_main;
        ofn.lpstrFilter = L"PS3 firmware\0*.PUP\0";
        ofn.lpstrFile = b;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        if (GetOpenFileNameW(&ofn)) {
            g_cfg[L"pup"] = b;
            save_now();
            InvalidateRect(g_main, nullptr, FALSE);
        }
    });
    y += 58 + 8;
    if (g_setup_busy) {
        const int s = g_setup_step;
        text(s <= 1 ? L"Decrypting the game program..." : s == 2 ? L"Reading the firmware..." : L"Saving...", x, y, kCW, 36, F_BODY, C_MUTED);
        y += 44;
    } else if (!all_ok && !g_setup_checking) {
        button(L"Set up game files", x, y, 180, 36, [] { setup_start(); }, true);
        y += 44;
    }
    if (!g_setup_result.empty() && !g_setup_busy) {
        const float h = text_height(g_setup_result, kCW, F_BODY) + 2;
        text(g_setup_result, x, y, kCW, h, F_BODY, g_setup_result_ok ? C_GREEN : C_AMBER, DT_LEFT | DT_WORDBREAK);
        y += h + 10;
    }
    return y + 12;
}
