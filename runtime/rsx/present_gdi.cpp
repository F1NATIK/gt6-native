// Game window. The renderer (on the RSX thread) draws into it; this thread only pumps messages.
#include <windows.h>

#include <algorithm>
#include <vector>

#include "core/hud.h"
#include "core/settings.h"
#include "core/triple.h"
#include "rsx/renderer.h"
#include "rsx/rsx.h"

namespace {
std::atomic<HWND> g_hwnd{nullptr};
std::atomic<u64> g_presented{0};

// Display n (1-based, EnumDisplayMonitors order, as the launcher lists them); 0 or out of range: primary.
RECT monitor_rect(int n) {
    std::vector<RECT> list;
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR m, HDC, LPRECT, LPARAM p) -> BOOL {
            MONITORINFO mi{sizeof(mi)};
            GetMonitorInfoW(m, &mi);
            ((std::vector<RECT>*)p)->push_back(mi.rcMonitor);
            return TRUE;
        },
        (LPARAM)&list);
    if (n >= 1 && n <= (int)list.size()) return list[n - 1];
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
    return mi.rcMonitor;
}

}  // namespace
void present_monitor_size(int n, int* w, int* h) {  // see core/camera_view.cpp
    const RECT r = monitor_rect(n);
    *w = r.right - r.left;
    *h = r.bottom - r.top;
}
namespace {

LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CLOSE:
        ExitProcess(0);
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(h, &ps);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_SETCURSOR:  // launcher setting: no pointer over the picture
        if (g_settings.hide_cursor && LOWORD(lp) == HTCLIENT && !hud_editing()) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;
    case WM_MOUSEWHEEL:  // resizes a HUD piece while they're being moved (F6)
        if (hud_editing()) {
            hud_wheel(GET_WHEEL_DELTA_WPARAM(wp));
            return 0;
        }
        break;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
}  // namespace

HWND rsx_window() {
    while (!g_hwnd.load()) Sleep(1);
    return g_hwnd.load();
}
void rsx_count_present() { g_presented++; }

namespace rsx {
void display_loop() {
    profile_register_thread("display");
    WNDCLASSW wc{};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"GT6Native";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    // launcher settings: size, borderless full screen, which display
    const Settings& set = g_settings;
    RECT mon = monitor_rect(set.monitor);
    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    int x = CW_USEDEFAULT, y = CW_USEDEFAULT, w, ht;
    if (set.hidden_window) {
        style = WS_OVERLAPPEDWINDOW;
        w = ht = 64;
    } else if (triple_panorama() || triple_true()) {  // one borderless window across three screens (core/triple.cpp)
        const TripleRect r = triple_window();
        style = WS_POPUP | WS_VISIBLE;
        x = r.x;
        y = r.y;
        w = r.w;
        ht = r.h;
    } else if (set.window_mode == 1) {
        style = WS_POPUP | WS_VISIBLE;
        x = mon.left;
        y = mon.top;
        w = mon.right - mon.left;
        ht = mon.bottom - mon.top;
    } else {
        RECT r{0, 0, set.window_width, set.window_height};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        w = r.right - r.left;
        ht = r.bottom - r.top;
        if (set.monitor > 0) {  // centred on the chosen display
            x = mon.left + std::max(0, (int)(mon.right - mon.left - w) / 2);
            y = mon.top + std::max(0, (int)(mon.bottom - mon.top - ht) / 2);
        }
    }
    HWND h = CreateWindowW(L"GT6Native", L"Gran Turismo 6 (native)", style, x, y, w, ht, nullptr, nullptr,
                           wc.hInstance, nullptr);
    g_hwnd = h;
    u64 last_frames = 0, last_t = host_time_us();
    MSG msg;
    for (;;) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        u64 now = host_time_us();
        if (now - last_t > 1000000) {
            u64 f = g_presented.load();
            wchar_t title[160];
            swprintf(title, 160, L"Gran Turismo 6 (native) - %ls - %llu fps, vblank %llu", renderer_name(), (unsigned long long)(f - last_frames),
                     (unsigned long long)g_gcm.vblank_count.load());
            SetWindowTextW(h, title);
            last_frames = f;
            last_t = now;
        }
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);
    }
}
}  // namespace rsx
