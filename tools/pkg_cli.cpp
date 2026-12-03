// Test tool: installs update pkgs into a scratch dev_hdd0 with the launcher's own pkg code. Never prints key values.
// pkg_cli <keys file> <hdd0> <pkg>...   (pkgs in the order given)
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#include "../launcher/pkg_install.inc"

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        fwprintf(stderr, L"usage: pkg_cli <keys file> <hdd0> <pkg>...\n");
        return 2;
    }
    pkg::u8 key[16];
    const bool have = pkg::read_key(argv[1], key) == 2;
    const ULONGLONG t0 = GetTickCount64();
    for (int i = 3; i < argc; i++) {
        pkg::Progress pr;
        std::wstring err;
        const ULONGLONG t = GetTickCount64();
        if (!pkg::install(argv[i], have ? key : nullptr, argv[2], true, pr, &err)) {
            fwprintf(stderr, L"%s: %s\n", argv[i], err.c_str());
            return 1;
        }
        wprintf(L"%.1f s  %s\n", (GetTickCount64() - t) / 1000.0, argv[i]);
    }
    wprintf(L"all %.1f s\n", (GetTickCount64() - t0) / 1000.0);
    return 0;
}
