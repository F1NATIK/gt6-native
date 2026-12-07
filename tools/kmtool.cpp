// Test helper for the Daily Spin's km: prints a save's lifetime A-spec km, or sets it (on a COPY of a save).
//   kmtool <save dir>            prints km
//   kmtool <save dir> set <km>   writes km into that save
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "../launcher/pkg_install.inc"
#include "../launcher/self_decrypt.inc"
#include "../launcher/garage_core.inc"
using namespace garage;
int main(int argc, char** argv) {
    if (argc < 2) return printf("kmtool <save dir> [set <km>]\n"), 1;
    std::wstring dir(argv[1], argv[1] + strlen(argv[1])), err;
    Save s;
    if (!s.load(dir, &err)) return wprintf(L"load failed: %ls\n", err.c_str()), 1;
    printf("km %.3f\n", s.driven_km());
    if (argc >= 4 && !strcmp(argv[2], "set")) {
        if (!s.set_driven_km(atof(argv[3]), &err) || !s.write(&err)) return wprintf(L"set failed: %ls\n", err.c_str()), 1;
        Save t;
        if (!t.load(dir, &err)) return wprintf(L"reload failed: %ls\n", err.c_str()), 1;
        printf("now km %.3f\n", t.driven_km());
    }
    return 0;
}
