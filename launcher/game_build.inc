// Build GT6.exe on the Game files page: makes the game itself from the player's own files, in a copy of the source
// (the folder holding this launcher's build\ folder, with recomp\ and tools\build_game.ps1 in it). The script does
// the work: firmware modules, analysis, translation, patches, compile. It reports on its stdout:
//   "step <n> <of> <what>", "compile <done> <total>", "log <line>", "error <why>", "done <path>".
namespace gamebuild {

HANDLE g_proc;                // the script while it runs
std::atomic<bool> g_running{false};
std::atomic<bool> g_cancel{false};
std::atomic<unsigned> g_done{0}, g_total{0};
std::atomic<int> g_step{0}, g_steps{7};
std::mutex g_mu;
wstring g_what;               // the current step, from the script
wstring g_result;             // after a run: what happened
bool g_result_ok;
ULONGLONG g_started;

wstring source_root() { return folder_of(folder_of(g_cfg[L"gt6_exe"])); }
bool source_here() {
    const wstring r = source_root();
    return file_exists(r + L"\\tools\\build_game.ps1") && file_exists(r + L"\\recomp\\ppu_gen.py") && dir_exists(r + L"\\runtime");
}
bool tools_here() {
    const wstring r = source_root();
    return file_exists(r + L"\\toolchain\\llvm-mingw\\bin\\clang++.exe") && file_exists(r + L"\\toolchain\\llvm-mingw\\python\\bin\\python3.exe") &&
           file_exists(r + L"\\toolchain\\ninja.exe");
}

struct Outcome {
    bool ok = false;
    wstring text;
};

void finish(Outcome* o) { PostMessageW(g_main, WM_GAMEBUILD_DONE, 0, (LPARAM)o); }

// Beside the window. The decrypted firmware modules come from Set up game files; an install from before this launcher
// has only the .bin images, so the setup runs once more first (it writes nothing until each file matches its fingerprint).
void run(wstring root, wstring files, wstring keys, wstring hdd0, wstring hdd0_read, wstring pup, wstring setup_dir) {
    auto* o = new Outcome;
    if (!file_exists(files + L"\\libsre.prx") || !file_exists(files + L"\\libfiber.prx") || !file_exists(files + L"\\EMAIN-1.22.elf")) {
        {
            std::lock_guard<std::mutex> l(g_mu);
            g_what = L"Making the game program and firmware modules from your files";
        }
        g_step = 0;
        PostMessageW(g_main, WM_GAMEBUILD_PROGRESS, 0, 0);
        std::atomic<int> sub{0};
        SetupOutcome s = setup_run(keys, hdd0, hdd0_read, pup, setup_dir, sub);
        if (!s.error.empty()) {
            o->text = s.error;
            return finish(o);
        }
        files = setup_dir;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) {
        o->text = L"Couldn't start the build.";
        return finish(o);
    }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    wstring cmd = L"powershell.exe -NoProfile -ExecutionPolicy Bypass -File \"" + root + L"\\tools\\build_game.ps1\" -Files \"" + files + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdError = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    PROCESS_INFORMATION pi{};
    // (a job object, so Cancel also stops the compilers the script started)
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof(lim));
    if (!CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS, nullptr, root.c_str(), &si, &pi)) {
        CloseHandle(rd);
        CloseHandle(wr);
        if (job) CloseHandle(job);
        o->text = L"Couldn't start PowerShell for the build.";
        return finish(o);
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(wr);
    CloseHandle(pi.hThread);
    g_proc = pi.hProcess;
    std::string pending, error, last_log;
    wstring done_path;
    char buf[1024];
    DWORD got;
    while (ReadFile(rd, buf, sizeof(buf), &got, nullptr) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string line = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            unsigned a, b;
            int n, of;
            char rest[512] = {};
            if (sscanf(line.c_str(), "compile %u %u", &a, &b) == 2) {
                g_done = a;
                g_total = b;
            } else if (sscanf(line.c_str(), "step %d %d %511[^\n]", &n, &of, rest) >= 2) {
                g_step = n;
                g_steps = of;
                std::lock_guard<std::mutex> l(g_mu);
                g_what = pkg::wide(rest);
            } else if (line.rfind("error ", 0) == 0) {
                error = line.substr(6);
            } else if (line.rfind("done ", 0) == 0) {
                done_path = pkg::wide(line.substr(5));
            } else if (!line.empty()) {
                last_log = line.rfind("log ", 0) == 0 ? line.substr(4) : line;
            }
            PostMessageW(g_main, WM_GAMEBUILD_PROGRESS, 0, 0);
        }
    }
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    if (job) CloseHandle(job);  // (stops anything left of the build)
    const double mins = (GetTickCount64() - g_started) / 60000.0;
    o->ok = code == 0 && !done_path.empty();
    if (g_cancel) o->text = L"Cancelled. Press Build GT6.exe again to start over.";
    else if (o->ok) {
        wchar_t b[160];
        swprintf(b, 160, L"Done in %.0f minutes. GT6.exe is ready: press Play.", std::max(1.0, mins));
        o->text = b;
    } else
        o->text = !error.empty() ? pkg::wide(error) : !last_log.empty() ? L"It stopped: " + pkg::wide(last_log) : L"It stopped early (exit " + std::to_wstring(code) + L").";
    finish(o);
}

void start() {
    if (g_running) return;
    if (g_game) {
        ask(L"The game is running", L"Close the game first, then build GT6.exe.", L"OK", L"", nullptr);
        return;
    }
    if (g_proc) CloseHandle(g_proc), g_proc = nullptr;
    save_now();
    g_running = true;
    g_cancel = false;
    g_done = g_total = 0;
    g_step = 0;
    g_result.clear();
    g_started = GetTickCount64();
    {
        std::lock_guard<std::mutex> l(g_mu);
        g_what = L"Starting...";
    }
    std::thread(run, source_root(), g_cfg[L"modules"], keys_file(), g_cfg[L"hdd0"], g_cfg[L"hdd0_read"], pup_path(), setup_out_dir()).detach();
    InvalidateRect(g_main, nullptr, FALSE);
}
void done(Outcome* o) {
    g_running = false;
    if (g_proc) CloseHandle(g_proc), g_proc = nullptr;
    g_result = o->text;
    g_result_ok = o->ok;
    if (o->ok) {
        const wstring exe = source_root() + L"\\build\\GT6.exe";
        g_cfg[L"gt6_exe"] = exe;
        save_now();
    }
    delete o;
    setup_check();
}
void cancel() {
    g_cancel = true;
    if (g_proc) TerminateProcess(g_proc, 1);
}

// The GT6.exe section of the Install tab; returns the y below it. Shown when this launcher sits in a copy of the source.
float draw(float x, float y) {
    if (!source_here()) return y;
    const bool built = file_exists(g_cfg[L"gt6_exe"]);
    draw_section(L"GT6.exe", x, y);
    y += 26;
    if (g_running) {
        const int st = g_step, of = std::max(1, (int)g_steps);
        const unsigned done = g_done, total = g_total;
        wstring what;
        {
            std::lock_guard<std::mutex> l(g_mu);
            what = g_what;
        }
        // (the compile is most of the time: steps 1-5 share the first 20% of the bar)
        double frac = st >= 6 ? 0.2 + 0.8 * (total ? (double)done / total : 0) : 0.2 * std::max(0, st - 1) / 5.0;
        rrect(x, y, kCW, 120, 12, C_CARD);
        text(st ? L"Step " + std::to_wstring(st) + L" of " + std::to_wstring(of) : wstring(L"Getting ready"), x + 18, y + 10, 200, 22, F_SMALL, C_MUTED);
        text(what, x + 18, y + 32, kCW - 36, 26, F_BODY_B, C_TEXT);
        rrect(x + 18, y + 66, kCW - 36, 10, 5, C_CTRL);
        if (frac > 0.005) rrect(x + 18, y + 66, (kCW - 36) * (float)std::min(1.0, frac), 10, 5, C_ACCENT);
        const double secs = (GetTickCount64() - g_started) / 1000.0;
        wstring line2 = oneclick::show_secs(secs);
        if (st >= 6 && total) line2 += L"  ·  " + std::to_wstring(done) + L" of " + std::to_wstring(total) + L" files compiled";
        text(line2, x + 18, y + 84, kCW - 180, 26, F_SMALL, C_MUTED);
        if (g_cancel) text(L"Stopping...", x + kCW - 130, y + 80, 112, 32, F_SMALL, C_MUTED);
        else button(L"Cancel", x + kCW - 118, y + 78, 100, 32, [] { cancel(); });
        return y + 120 + 18;
    }
    const bool tools = tools_here();
    wstring side;
    if (!tools) side = L"The build tools aren't in this folder's toolchain\\ yet. BUILDING.md lists what goes there.";
    else if (built) side = L"Ready. Build it again after changing the source.";
    else side = L"Not built yet. This makes the game from your own files: a few minutes on a fast PC, most of it compiling.";
    if (tools) button(L"Build GT6.exe", x, y, 260, 52, [] {
        wstring busy = board_busy();
        if (!busy.empty()) {
            ask(L"The PC is busy", L"Another job is timing or building right now, and the build would slow it down.\n\n" + busy, L"Build anyway", L"Cancel", [] { start(); });
            return;
        }
        start();
    }, !built);
    text(side, tools ? x + 280 : x + 2, y, tools ? kCW - 280 : kCW - 4, 52, F_BODY, built || !tools ? C_MUTED : C_AMBER, DT_LEFT | DT_WORDBREAK | DT_VCENTER);
    y += 52 + 16;
    if (!g_result.empty()) {
        const float rh = text_height(g_result, kCW - 56, F_BODY) + 2;
        rrect(x, y, kCW, rh + 24, 12, C_CARD);
        circle(x + 23, y + 12 + 10, 5, g_result_ok ? C_GREEN : C_AMBER);
        text(g_result, x + 38, y + 12, kCW - 56, rh, F_BODY, C_TEXT, DT_LEFT | DT_WORDBREAK);
        y += rh + 24 + 16;
    }
    return y + 2;
}

}  // namespace gamebuild
