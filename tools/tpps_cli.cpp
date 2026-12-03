// Runs the launcher's update merge (launcher/tpps_install.inc) on a game data folder, for testing and timing.
// tpps_cli <EMAIN-1.22.elf> <disc .iso or folder> <hdd0> [threads]
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#include "../launcher/pkg_install.inc"
#include "../launcher/self_decrypt.inc"
#include "../launcher/gt6_deflate.inc"
#include "../launcher/bzip2_decode.inc"
#include "../launcher/tpps_install.inc"

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return fprintf(stderr, "tpps_cli <elf> <disc> <hdd0> [threads]\n"), 2;
    // argv[1]: the decrypted EMAIN-1.22.elf, or -self:<ps3_keys.txt> to decrypt the update's EMAIN.SELF as the launcher does
    const DWORD t0 = GetTickCount();
    tpps::Bytes elf;
    const std::wstring usrdir = std::wstring(argv[3]) + L"\\game\\BCES01893\\USRDIR";
    if (!wcsncmp(argv[1], L"-self:", 6)) {
        if (!tpps::program_from_self(usrdir, argv[1] + 6, 9209104, &elf)) return fprintf(stderr, "can't decrypt EMAIN.SELF\n"), 1;
        printf("decrypted EMAIN.SELF in %.1f s\n", (GetTickCount() - t0) / 1000.0);
    } else if (!tpps::read_all(argv[1], &elf)) {
        return fprintf(stderr, "can't read the elf\n"), 1;
    }
    tpps::Key key = tpps::key_for(elf, argv[2]);
    if (!key.ok) return fprintf(stderr, "no key found\n"), 1;
    const int threads = argc > 4 ? _wtoi(argv[4]) : (int)std::max(1u, std::thread::hardware_concurrency());
    std::atomic<tpps::u64> done{0}, total{0};
    std::atomic<bool> cancel{false};
    tpps::Stats st;
    std::string err;
    std::atomic<bool> running{true};
    std::thread meter([&] {
        while (running) {
            Sleep(5000);
            if (running) printf("  %.1f s: %.0f of %.0f MB\n", (GetTickCount() - t0) / 1000.0, done / 1e6, total / 1e6), fflush(stdout);
        }
    });
    const bool ok = tpps::install(usrdir, argv[2], key, threads, &done, &total, &cancel, &st, &err);
    running = false;
    meter.join();
    printf("%s in %.1f s on %d threads: %d moved, %d patched (%d with a base from the disc), %d already in, %.0f MB made%s%s\n",
           ok ? "done" : "FAILED", (GetTickCount() - t0) / 1000.0, threads, (int)st.moved, (int)st.patched, (int)st.from_disc,
           (int)st.skipped, st.bytes / 1e6, ok ? "" : ": ", err.c_str());
    return ok ? 0 : 1;
}
