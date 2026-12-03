// Lists DirectInput game controllers and prints every axis move and button press with the name the
// wheel_* ini keys use ("0EB7:183B:x", "0483:0526:b3"). Runs for the given seconds (default 60).
// Build: clang++ -std=c++20 -static wheel_probe.cpp -o wheel_probe.exe -ldinput8 -ldxguid -lole32 -luser32
#include <windows.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct Dev {
    unsigned short vid, pid;
    IDirectInputDevice8W* di;
    DIJOYSTATE2 last;
    bool have;
    DWORD max_force;
};
static std::vector<Dev> g_devs;
static IDirectInput8W* g_di;
static HWND g_hwnd;

static BOOL CALLBACK enum_cb(const DIDEVICEINSTANCEW* inst, void*) {
    IDirectInputDevice8W* di = nullptr;
    if (FAILED(g_di->CreateDevice(inst->guidInstance, &di, nullptr))) return DIENUM_CONTINUE;
    di->SetDataFormat(&c_dfDIJoystick2);
    di->SetCooperativeLevel(g_hwnd, DISCL_BACKGROUND | DISCL_NONEXCLUSIVE);
    DIPROPRANGE range{};
    range.diph.dwSize = sizeof(range);
    range.diph.dwHeaderSize = sizeof(DIPROPHEADER);
    range.diph.dwHow = DIPH_DEVICE;
    range.lMin = 0;
    range.lMax = 65535;
    di->SetProperty(DIPROP_RANGE, &range.diph);
    DIDEVCAPS caps{};
    caps.dwSize = sizeof(caps);
    di->GetCapabilities(&caps);
    Dev d{};
    d.vid = LOWORD(inst->guidProduct.Data1);
    d.pid = HIWORD(inst->guidProduct.Data1);
    d.di = di;
    g_devs.push_back(d);
    printf("%04X:%04X %ls: %lu axes, %lu buttons, %lu hats%s\n", d.vid, d.pid, inst->tszProductName, caps.dwAxes, caps.dwButtons,
           caps.dwPOVs, (caps.dwFlags & DIDC_FORCEFEEDBACK) ? ", force feedback" : "");
    return DIENUM_CONTINUE;
}

int main(int argc, char** argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 60;
    setvbuf(stdout, nullptr, _IONBF, 0);
    WNDCLASSW wc{};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WheelProbe";
    RegisterClassW(&wc);
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
    if (FAILED(DirectInput8Create(wc.hInstance, DIRECTINPUT_VERSION, IID_IDirectInput8W, (void**)&g_di, nullptr))) return 1;
    g_di->EnumDevices(DI8DEVCLASS_GAMECTRL, enum_cb, nullptr, DIEDFL_ATTACHEDONLY);
    if (argc > 3 && !strcmp(argv[2], "pulse")) {
        // "wheel_probe 0 pulse <percent>": 0.4 s of gentle force each way on the first device with force
        // feedback (0EB7:0006), printing which way its x axis moved. Tells the sign the runtime needs.
        int percent = atoi(argv[3]);
        if (percent < 1 || percent > 10) return 2;
        for (Dev& d : g_devs) {
            DIDEVCAPS caps{};
            caps.dwSize = sizeof(caps);
            d.di->GetCapabilities(&caps);
            if (!(caps.dwFlags & DIDC_FORCEFEEDBACK) || caps.dwButtons < 100) continue;
            d.di->Unacquire();
            d.di->SetCooperativeLevel(g_hwnd, DISCL_BACKGROUND | DISCL_EXCLUSIVE);
            DIPROPDWORD ac{};
            ac.diph.dwSize = sizeof(ac);
            ac.diph.dwHeaderSize = sizeof(DIPROPHEADER);
            ac.diph.dwHow = DIPH_DEVICE;
            ac.dwData = DIPROPAUTOCENTER_OFF;
            d.di->SetProperty(DIPROP_AUTOCENTER, &ac.diph);
            d.di->Acquire();
            DWORD axis = DIJOFS_X;
            LONG dir = 1;
            DICONSTANTFORCE cf{};
            DIEFFECT e{};
            e.dwSize = sizeof(e);
            e.dwFlags = DIEFF_CARTESIAN | DIEFF_OBJECTOFFSETS;
            e.dwDuration = INFINITE;
            e.dwGain = DI_FFNOMINALMAX;
            e.dwTriggerButton = DIEB_NOTRIGGER;
            e.cAxes = 1;
            e.rgdwAxes = &axis;
            e.rglDirection = &dir;
            e.cbTypeSpecificParams = sizeof(cf);
            e.lpvTypeSpecificParams = &cf;
            IDirectInputEffect* fx = nullptr;
            HRESULT hr = d.di->CreateEffect(GUID_ConstantForce, &e, &fx, nullptr);
            if (FAILED(hr)) {
                printf("no effect: %08lx\n", (unsigned long)hr);
                return 3;
            }
            auto x_now = [&] {
                DIJOYSTATE2 s{};
                for (int i = 0; i < 5; i++) {
                    d.di->Poll();
                    d.di->GetDeviceState(sizeof(s), &s);
                    Sleep(4);
                }
                return (long)s.lX;
            };
            for (int sign : {1, -1}) {
                long before = x_now();
                cf.lMagnitude = sign * percent * DI_FFNOMINALMAX / 100;
                fx->SetParameters(&e, DIEP_TYPESPECIFICPARAMS);
                fx->Start(1, 0);
                Sleep(400);
                long after = x_now();
                fx->Stop();
                printf("magnitude %+ld: x %ld -> %ld (%+ld)\n", cf.lMagnitude, before, after, after - before);
                Sleep(1500);
            }
            fx->Release();
            d.di->Unacquire();
            return 0;
        }
        printf("no force feedback device\n");
        return 3;
    }
    static const char* const names[8] = {"x", "y", "z", "rx", "ry", "rz", "s0", "s1"};
    ULONGLONG end = GetTickCount64() + seconds * 1000ULL;
    while (GetTickCount64() < end) {
        for (Dev& d : g_devs) {
            DIJOYSTATE2 s;
            if (d.di->Poll() == DIERR_NOTACQUIRED || FAILED(d.di->GetDeviceState(sizeof(s), &s))) {
                d.di->Acquire();
                continue;
            }
            const LONG now[8] = {s.lX, s.lY, s.lZ, s.lRx, s.lRy, s.lRz, s.rglSlider[0], s.rglSlider[1]};
            const LONG was[8] = {d.last.lX, d.last.lY, d.last.lZ, d.last.lRx, d.last.lRy, d.last.lRz, d.last.rglSlider[0], d.last.rglSlider[1]};
            if (!d.have) {
                printf("%04X:%04X at rest:", d.vid, d.pid);
                for (int i = 0; i < 8; i++) printf(" %s=%ld", names[i], now[i]);
                printf("\n");
            } else {
                for (int i = 0; i < 8; i++)
                    if (labs(now[i] - was[i]) > 800) {
                        printf("[%d] ", (int)(&d - &g_devs[0])); printf("%04X:%04X:%s %ld\n", d.vid, d.pid, names[i], now[i]);
                        continue;
                    }
                for (int i = 0; i < 128; i++)
                    if ((s.rgbButtons[i] ^ d.last.rgbButtons[i]) & 0x80)
                        printf("[%d] %04X:%04X:b%d %s\n", (int)(&d - &g_devs[0]), d.vid, d.pid, i, (s.rgbButtons[i] & 0x80) ? "down" : "up");
                for (int i = 0; i < 4; i++)
                    if (s.rgdwPOV[i] != d.last.rgdwPOV[i]) printf("[%d] %04X:%04X:hat%d %ld\n", (int)(&d - &g_devs[0]), d.vid, d.pid, i, (long)s.rgdwPOV[i]);
            }
            // only move the "last value" for an axis that was reported, so slow moves still print
            DIJOYSTATE2 keep = s;
            if (d.have) {
                LONG* k[8] = {&keep.lX, &keep.lY, &keep.lZ, &keep.lRx, &keep.lRy, &keep.lRz, &keep.rglSlider[0], &keep.rglSlider[1]};
                for (int i = 0; i < 8; i++)
                    if (labs(now[i] - was[i]) <= 800) *k[i] = was[i];
            }
            d.last = keep;
            d.have = true;
        }
        Sleep(4);
    }
    return 0;
}
