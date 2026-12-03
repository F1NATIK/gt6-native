// cellUsbd: with no wheel set up there are no devices. With one, GT6's own Logitech driver finds one
// emulated G27 (046D:C29B) here; input/wheel_input.cpp supplies its reports.
#include <windows.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

#include "core/hle.h"
#include "core/ppu_thread.h"
#include "input/wheel_input.h"
#include "lv2/syscalls.h"

namespace {

const u16 kVid = 0x046d, kPid = 0xc29b;
const u32 kDevId = 1;
enum { PIPE_CONTROL = 1, PIPE_IN = 2, PIPE_OUT = 3 };
const u8 kEpIn = 0x81, kEpOut = 0x01;
const u32 kReportLen = 11;
const u32 kReportEveryMs = 4;

// Device, configuration, interface, HID, two interrupt endpoints: the shape of a real G27
const u8 kDesc[] = {
    18, 1, 0x00, 0x02, 0, 0, 0, 16, kVid & 0xff, kVid >> 8, kPid & 0xff, kPid >> 8, 0x32, 0x12, 1, 2, 0, 1,
    9, 2, 41, 0, 1, 1, 0, 0x80, 40,
    9, 4, 0, 0, 2, 3, 0, 0, 0,
    9, 0x21, 0x11, 0x01, 0x21, 1, 0x22, 133, 0,
    7, 5, kEpIn, 3, 16, 0, 2,
    7, 5, kEpOut, 3, 16, 0, 2};

struct Ldd {
    u32 ops;  // CellUsbdLddOps: name, probe, attach, detach (function descriptors)
    u16 vid, lo, hi;
};
std::vector<Ldd> g_ldds;
std::mutex g_mtx;
u32 g_desc_guest, g_private;
CallbackThread* g_cb;
u32 g_attach_ops;  // the Logitech driver, waiting for the emulated wheel to appear

struct Pending {
    u32 buf = 0, cb = 0, arg = 0;
    bool active = false;
} g_in;

DWORD WINAPI pump_thread(void*) {
    Sleep(1000);  // the game is still registering its drivers
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        for (const Ldd& l : g_ldds)
            if (l.vid == kVid && kPid >= l.lo && kPid <= l.hi) g_attach_ops = l.ops;
    }
    if (!g_attach_ops) {
        LOGW("usbd: no driver for the emulated wheel was registered");
        return 0;
    }
    // With a wheel attached the game steers with it alone, so a wheelbase that's switched off would leave a pad unable
    // to steer: the wheel appears only once its steering device is connected.
    if (!wheel_input_steering_connected()) {
        LOGI("usbd: waiting for the steering wheel to be switched on");
        while (!wheel_input_steering_connected()) Sleep(500);
    }
    LOGI("usbd: emulated G27 attached");
    callback_thread_post(g_cb, vm_r32(g_attach_ops + 4), {kDevId});  // probe
    callback_thread_post(g_cb, vm_r32(g_attach_ops + 8), {kDevId});  // attach
    for (;;) {
        Sleep(kReportEveryMs);
        Pending p;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            if (!g_in.active) continue;
            p = g_in;
            g_in.active = false;
        }
        u8 report[kReportLen];
        wheel_input_report(report);
        memcpy(vm_ptr(p.buf), report, kReportLen);
        callback_thread_post(g_cb, p.cb, {0, kReportLen, p.arg});
    }
    return 0;
}

}  // namespace

HLE(cellUsbd, cellUsbdInit) {
    if (wheel_input_enabled() && !g_cb) {
        g_desc_guest = guest_malloc(sizeof(kDesc));
        memcpy(vm_ptr(g_desc_guest), kDesc, sizeof(kDesc));
        g_cb = callback_thread_create("usbd", 500);
        wheel_input_start();
        CloseHandle(CreateThread(nullptr, 0, pump_thread, nullptr, 0, nullptr));
    }
    RET(0);
}
HLE_STUB(cellUsbd, cellUsbdEnd)
HLE_STUB(cellUsbd, cellUsbdSetThreadPriority)
HLE_STUB(cellUsbd, cellUsbdSetThreadPriority2)
HLE_STUB(cellUsbd, cellUsbdRegisterLdd)
HLE_STUB(cellUsbd, cellUsbdUnregisterLdd)
HLE_STUB(cellUsbd, cellUsbdUnregisterExtraLdd)
HLE(cellUsbd, cellUsbdRegisterExtraLdd) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_ldds.push_back({ARG32(0), (u16)ARG32(1), (u16)ARG32(2), (u16)ARG32(2)});
    RET(0);
}
HLE(cellUsbd, cellUsbdRegisterExtraLdd2) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_ldds.push_back({ARG32(0), (u16)ARG32(1), (u16)ARG32(2), (u16)ARG32(3)});
    RET(0);
}
HLE(cellUsbd, cellUsbdScanStaticDescriptor) {
    u32 prev = ARG32(1), type = ARG32(2);
    u32 off = 0;
    if (ARG32(0) != kDevId || !g_desc_guest) RET(0);
    if (prev) off = (prev - g_desc_guest) + kDesc[prev - g_desc_guest];
    while (off < sizeof(kDesc)) {
        if (kDesc[off + 1] == type) RET(g_desc_guest + off);
        off += kDesc[off];
    }
    RET(0);
}
HLE(cellUsbd, cellUsbdOpenPipe) {
    if (ARG32(0) != kDevId) RET(0x80110002);
    u32 ep = ARG32(1);
    if (!ep) RET(PIPE_CONTROL);
    RET(vm_r8(ep + 2) & 0x80 ? PIPE_IN : PIPE_OUT);
}
HLE_STUB(cellUsbd, cellUsbdClosePipe)
HLE(cellUsbd, cellUsbdSetPrivateData) {
    g_private = ARG32(1);
    RET(0);
}
HLE(cellUsbd, cellUsbdGetPrivateData) { RET(g_private); }
HLE(cellUsbd, cellUsbdGetDeviceLocation) {
    memset(vm_ptr(ARG32(1)), 0, 6);
    RET(0);
}
HLE(cellUsbd, cellUsbdControlTransfer) {
    u32 req = ARG32(1), buf = ARG32(2), cb = ARG32(3), arg = ARG32(4);
    u8 type = vm_r8(req), request = vm_r8(req + 1);
    u16 value = vm_r16(req + 2), length = vm_r16(req + 6);
    u32 count = 0;
    if ((type & 0x80) && buf && length) {  // nothing the game asks this wheel needs real data so far
        memset(vm_ptr(buf), 0, length);
        count = length;
    }
    LOGI("usbd: control type %02x request %02x value %04x length %u", type, request, value, length);
    if (cb && g_cb) callback_thread_post(g_cb, cb, {0, count, arg});
    RET(0);
}
HLE(cellUsbd, cellUsbdInterruptTransfer) {
    u32 pipe = ARG32(0), buf = ARG32(1), size = ARG32(2), cb = ARG32(3), arg = ARG32(4);
    if (pipe == PIPE_IN) {
        std::lock_guard<std::mutex> lk(g_mtx);
        g_in.buf = buf;
        g_in.cb = cb;
        g_in.arg = arg;
        g_in.active = true;
        RET(0);
    }
    if (pipe == PIPE_OUT) {
        wheel_input_output(vm_ptr(buf), size);
        if (cb && g_cb) callback_thread_post(g_cb, cb, {0, size, arg});
        RET(0);
    }
    RET(0x80110002);
}
