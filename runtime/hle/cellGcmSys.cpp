// cellGcmSys: RSX setup, memory mapping, display buffers and flip control.
#include <windows.h>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "rsx/rsx.h"

using rsx::g_gcm;

static const u32 FRAGMENT = 32 * 1024;
static u32 g_cmd_size, g_display_info;

// Fragment (begin, end) following the one that contains `cur` (all guest addresses).
static void next_fragment(u32 cur, u32* begin, u32* end) {
    u32 io = g_gcm.io_addr;
    u32 count = std::max<u32>(1, g_cmd_size / FRAGMENT);
    u32 idx = (cur - io) / FRAGMENT;
    idx = (idx + 1) % count;
    *begin = idx == 0 ? io + 4096 : io + idx * FRAGMENT;
    *end = io + (idx + 1) * FRAGMENT - 4;
}

// libgcm's command-buffer-full callback: flush, chain to the next fragment, wait until the RSX left it.
static void gcm_callback(PPUContext& c, u8* m) {
    (void)m;
    u32 ctx = ARG32(0);
    u32 cur = vm_r32(ctx + 8);
    u32 off;
    rsx::address_to_offset(cur, &off);
    vm_w32(rsx::CTRL_ADDR, off);  // put
    u32 nb, ne;
    next_fragment(cur, &nb, &ne);
    u32 nb_off;
    rsx::address_to_offset(nb, &nb_off);
    vm_w32(cur, 0x20000000 | nb_off);  // old-style jump
    vm_w32(ctx + 0, nb);
    vm_w32(ctx + 4, ne);
    vm_w32(ctx + 8, nb);
    u32 ne_off = nb_off + (ne - nb) + 4;
    for (;;) {
        u32 get = vm_r32(rsx::CTRL_ADDR + 4);
        if (get < nb_off || get >= ne_off) break;
        SwitchToThread();
    }
    RET(0);
}

HLE(cellGcmSys, _cellGcmInitBody) {
    u32 ctx_pp = ARG32(0), cmd_size = ARG32(1), io_size = ARG32(2), io_addr = ARG32(3);
    LOGI("_cellGcmInitBody(cmd %x, io %x at %08x)", cmd_size, io_size, io_addr);
    g_cmd_size = cmd_size;
    rsx::init(cmd_size, io_size, io_addr);
    u32 ctx = g_gcm.context_addr;
    vm_w32(ctx + 0, io_addr + 4096);
    vm_w32(ctx + 4, io_addr + FRAGMENT - 4);
    vm_w32(ctx + 8, io_addr + 4096);
    vm_w32(ctx + 12, ppu_register_host_fn(gcm_callback));
    vm_w32(io_addr, 0x00001000 | 1);  // jump over the reserved first 4 KB
    vm_w32(ctx_pp, ctx);
    g_display_info = rsx::CTX_BASE + 0x2000;
    RET(0);
}
HLE(cellGcmSys, cellGcmCallback) { gcm_callback(c, m); }
HLE(cellGcmSys, cellGcmGetConfiguration) {
    u32 a = ARG32(0);
    vm_w32(a + 0, rsx::LOCAL_BASE);
    vm_w32(a + 4, g_gcm.io_addr);
    vm_w32(a + 8, rsx::LOCAL_USER_SIZE);
    vm_w32(a + 12, g_gcm.io_size);
    vm_w32(a + 16, 650000000);
    vm_w32(a + 20, 500000000);
    RET(0);
}
HLE(cellGcmSys, cellGcmGetLabelAddress) { RET(rsx::LABEL_ADDR + 16 * (ARG32(0) & 0xFF)); }
HLE(cellGcmSys, cellGcmGetOffsetTable) {
    vm_w32(ARG32(0), rsx::OFFSET_TABLE_ADDR);
    vm_w32(ARG32(0) + 4, rsx::OFFSET_TABLE_ADDR + 0x2000);
    RET(0);
}
HLE(cellGcmSys, cellGcmGetControlRegister) { RET(rsx::CTRL_ADDR); }
HLE(cellGcmSys, cellGcmSetFlipMode) {
    g_gcm.flip_mode = ARG32(0);
    RET(0);
}
HLE(cellGcmSys, cellGcmSetDisplayBuffer) {
    u32 id = ARG32(0);
    if (id >= 8) RET(0x80210002);
    auto& b = g_gcm.display[id];
    b.offset = ARG32(1);
    b.pitch = ARG32(2);
    b.width = ARG32(3);
    b.height = ARG32(4);
    vm_w32(g_display_info + id * 12 + 0, b.offset);
    vm_w32(g_display_info + id * 12 + 4, b.pitch);
    vm_w32(g_display_info + id * 12 + 8, (b.width << 16) | b.height);
    LOGI("cellGcmSetDisplayBuffer(%u, offset %x, pitch %u, %ux%u)", id, b.offset, b.pitch, b.width, b.height);
    RET(0);
}
HLE(cellGcmSys, cellGcmGetDisplayInfo) { RET(g_display_info); }
HLE(cellGcmSys, cellGcmGetCurrentDisplayBufferId) {
    vm_w8(ARG32(0), (u8)g_gcm.current_buffer.load());
    RET(0);
}
HLE(cellGcmSys, cellGcmGetFlipStatus) { RET(g_gcm.flip_status.load()); }
HLE(cellGcmSys, cellGcmResetFlipStatus) {
    g_gcm.flip_status = 1;
    RET(0);
}
HLE(cellGcmSys, cellGcmSetFlipHandler) {
    g_gcm.flip_handler = ARG32(0);
    LOGI("cellGcmSetFlipHandler(%08x)", ARG32(0));
    RET(0);
}
HLE(cellGcmSys, cellGcmSetVBlankHandler) {
    g_gcm.vblank_handler = ARG32(0);
    LOGI("cellGcmSetVBlankHandler(%08x)", ARG32(0));
    RET(0);
}
HLE(cellGcmSys, cellGcmSetUserHandler) {
    g_gcm.user_handler = ARG32(0);
    LOGI("cellGcmSetUserHandler(%08x)", ARG32(0));
    RET(0);
}
HLE(cellGcmSys, cellGcmSetQueueHandler) {
    g_gcm.queue_handler = ARG32(0);
    LOGI("cellGcmSetQueueHandler(%08x)", ARG32(0));
    RET(0);
}
HLE(cellGcmSys, cellGcmSetGraphicsHandler) { RET(0); }
HLE(cellGcmSys, cellGcmSetSecondVHandler) { RET(0); }
HLE(cellGcmSys, cellGcmSetSecondVFrequency) { RET(0); }
HLE(cellGcmSys, cellGcmSetVBlankFrequency) { RET(0); }
HLE(cellGcmSys, cellGcmGetLastFlipTime) { c.r[3] = g_gcm.last_flip_time.load() / 1000; }
HLE(cellGcmSys, cellGcmGetLastSecondVTime) { c.r[3] = host_time_us(); }
HLE(cellGcmSys, cellGcmGetVBlankCount) { RET((u32)g_gcm.vblank_count.load()); }
HLE(cellGcmSys, cellGcmGetCurrentField) { RET(0); }
HLE(cellGcmSys, cellGcmSetDebugOutputLevel) { RET(0); }
HLE(cellGcmSys, cellGcmAddressToOffset) {
    u32 off = 0;
    s32 r = rsx::address_to_offset(ARG32(0), &off);
    if (!r) vm_w32(ARG32(1), off);
    RET(r);
}
HLE(cellGcmSys, cellGcmIoOffsetToAddress) {
    u32 ea = rsx::io_to_ea(ARG32(0));
    if (!ea) RET(0x802100FF);
    vm_w32(ARG32(1), ea);
    RET(0);
}
HLE(cellGcmSys, cellGcmMapMainMemory) {
    u32 ea = ARG32(0), size = ARG32(1);
    if ((ea | size) & 0xFFFFF) RET(0x80210004);
    u32 need = size >> 20;
    for (u32 io = 0; io + need <= 4096; io++) {
        bool free = true;
        for (u32 k = 0; k < need && free; k++) free = g_gcm.io_to_ea[io + k] == 0xFFFF;
        if (free) {
            rsx::map_io(ea, io << 20, size);
            vm_w32(ARG32(2), io << 20);
            LOGI("cellGcmMapMainMemory(%08x, %x) -> io %08x", ea, size, io << 20);
            RET(0);
        }
    }
    RET(0x80210003);
}
HLE(cellGcmSys, cellGcmMapEaIoAddress) {
    LOGI("cellGcmMapEaIoAddress(%08x, io %08x, %x)", ARG32(0), ARG32(1), ARG32(2));
    RET(rsx::map_io(ARG32(0), ARG32(1), ARG32(2)) ? 0 : 0x80210002);
}
HLE(cellGcmSys, cellGcmMapEaIoAddressWithFlags) {
    LOGI("cellGcmMapEaIoAddressWithFlags(%08x, io %08x, %x, %x)", ARG32(0), ARG32(1), ARG32(2), ARG32(3));
    RET(rsx::map_io(ARG32(0), ARG32(1), ARG32(2)) ? 0 : 0x80210002);
}
HLE(cellGcmSys, cellGcmUnmapEaIoAddress) {
    LOGI("cellGcmUnmapEaIoAddress(%08x)", ARG32(0));
    RET(rsx::unmap_io_by_ea(ARG32(0)) ? 0 : 0x80210002);
}
HLE(cellGcmSys, cellGcmUnmapIoAddress) {
    LOGI("cellGcmUnmapIoAddress(io %08x)", ARG32(0));
    RET(rsx::unmap_io_by_offset(ARG32(0)) ? 0 : 0x80210002);
}
HLE(cellGcmSys, cellGcmMapLocalMemory) {
    vm_w32(ARG32(0), rsx::LOCAL_BASE);
    vm_w32(ARG32(1), rsx::LOCAL_USER_SIZE);
    RET(0);
}
HLE(cellGcmSys, cellGcmGetMaxIoMapSize) { RET(0x10000000 - g_gcm.io_size); }
HLE(cellGcmSys, cellGcmReserveIoMapSize) { RET(0); }
HLE(cellGcmSys, cellGcmSortRemapEaIoAddress) { RET(0); }
HLE(cellGcmSys, cellGcmGetTiledPitchSize) {
    static const u32 pitches[] = {0x200, 0x300, 0x400, 0x500, 0x600, 0x700, 0x800, 0xA00, 0xC00, 0xD00, 0xE00,
                                  0x1000, 0x1400, 0x1800, 0x1A00, 0x1C00, 0x2000, 0x2800, 0x3000, 0x3400, 0x3800,
                                  0x4000, 0x5000, 0x6000, 0x6800, 0x7000, 0x8000, 0xA000, 0xC000, 0xD000, 0xE000,
                                  0x10000};
    u32 s = ARG32(0);
    for (u32 p : pitches)
        if (p >= s) RET(p);
    RET(0);
}
// Tiles and zcull: the renderer reads these when it resolves surfaces.
struct TileInfo { u32 location, offset, size, pitch, comp, base, bank; bool bound; };
TileInfo g_tiles[15];
HLE(cellGcmSys, cellGcmSetTileInfo) {
    u32 i = ARG32(0);
    if (i >= 15) RET(0x80210002);
    g_tiles[i] = {ARG32(1), ARG32(2), ARG32(3), ARG32(4), ARG32(5), ARG32(6), ARG32(7), g_tiles[i].bound};
    RET(0);
}
HLE(cellGcmSys, cellGcmSetTile) {
    u32 i = ARG32(0);
    if (i >= 15) RET(0x80210002);
    g_tiles[i] = {ARG32(1), ARG32(2), ARG32(3), ARG32(4), ARG32(5), ARG32(6), ARG32(7), true};
    RET(0);
}
HLE(cellGcmSys, cellGcmBindTile) {
    if (ARG32(0) >= 15) RET(0x80210002);
    g_tiles[ARG32(0)].bound = true;
    RET(0);
}
HLE(cellGcmSys, cellGcmUnbindTile) {
    if (ARG32(0) >= 15) RET(0x80210002);
    g_tiles[ARG32(0)].bound = false;
    RET(0);
}
HLE(cellGcmSys, cellGcmSetInvalidateTile) { RET(0); }
HLE_STUB(cellGcmSys, cellGcmSetZcull)
HLE_STUB(cellGcmSys, cellGcmBindZcull)
HLE_STUB(cellGcmSys, cellGcmUnbindZcull)
HLE(cellGcmSys, cellGcmGetTimeStamp) { c.r[3] = vm_r64(rsx::REPORT_LOCAL + 16 * ARG32(0)); }
HLE(cellGcmSys, cellGcmGetTimeStampLocation) {
    u32 ea = ARG32(1) == rsx::LOCATION_LOCAL ? rsx::REPORT_LOCAL + 16 * ARG32(0) : rsx::io_to_ea(0x0E000000 + 16 * ARG32(0));
    c.r[3] = ea ? vm_r64(ea) : 0;
}
HLE(cellGcmSys, cellGcmGetReportDataAddressLocation) {
    RET(ARG32(1) == rsx::LOCATION_LOCAL ? rsx::REPORT_LOCAL + 16 * ARG32(0) : rsx::io_to_ea(0x0E000000 + 16 * ARG32(0)));
}
HLE(cellGcmSys, cellGcmGetReportDataAddress) { RET(rsx::REPORT_LOCAL + 16 * ARG32(0)); }
HLE(cellGcmSys, cellGcmGetReportDataLocation) {
    u32 ea = ARG32(1) == rsx::LOCATION_LOCAL ? rsx::REPORT_LOCAL + 16 * ARG32(0) : rsx::io_to_ea(0x0E000000 + 16 * ARG32(0));
    RET(ea ? vm_r32(ea + 8) : 0);
}
HLE(cellGcmSys, cellGcmGetNotifyDataAddress) { RET(rsx::CTX_BASE + 0x3000 + 32 * ARG32(0)); }
HLE(cellGcmSys, cellGcmSetDefaultFifoSize) { RET(0); }
HLE(cellGcmSys, cellGcmInitDefaultFifoMode) { RET(0); }
HLE(cellGcmSys, cellGcmSetDefaultCommandBuffer) {
    u32 ctx = g_gcm.context_addr;
    vm_w32(ctx + 0, g_gcm.io_addr + 4096);
    vm_w32(ctx + 4, g_gcm.io_addr + FRAGMENT - 4);
    vm_w32(ctx + 8, g_gcm.io_addr + 4096);
    RET(0);
}
HLE(cellGcmSys, cellGcmGetDefaultCommandWordSize) { RET(g_cmd_size / 4); }
HLE(cellGcmSys, cellGcmGetDefaultSegmentWordSize) { RET(FRAGMENT / 4); }

// Command helpers that write into a context (cellGcmSetFlipCommand & co.)
static void ctx_emit(PPUContext& c, u32 ctx, std::initializer_list<u32> words) {
    u32 cur = vm_r32(ctx + 8), end = vm_r32(ctx + 4);
    if (cur + 4 * words.size() > end) {
        ppu_call_opd(c, vm_r32(ctx + 12), {ctx, (u64)words.size()});
        cur = vm_r32(ctx + 8);
    }
    for (u32 w : words) {
        vm_w32(cur, w);
        cur += 4;
    }
    vm_w32(ctx + 8, cur);
}
HLE(cellGcmSys, _cellGcmSetFlipCommand) {
    ctx_emit(c, ARG32(0), {(1u << 18) | 0xFEAC, ARG32(1)});
    RET(0);
}
HLE(cellGcmSys, _cellGcmSetFlipCommandWithWaitLabel) {
    ctx_emit(c, ARG32(0), {(1u << 18) | 0x0064, ARG32(2) * 16, (1u << 18) | 0x0068, ARG32(3), (1u << 18) | 0xFEAC, ARG32(1)});
    RET(0);
}
// Prepare only: the RSX reports the buffer as queued and the game flips it with cellGcmSetFlipImmediate.
HLE(cellGcmSys, cellGcmSetPrepareFlip) {
    if (ARG32(1) > 7) RET(0x802100FF);
    ctx_emit(c, ARG32(0), {(1u << 18) | 0xE944, ARG32(1)});
    RET(ARG32(1));
}
HLE(cellGcmSys, cellGcmSetFlipImmediate) {
    if (ARG32(0) > 7) RET(0x802100FF);
    rsx::flip_immediate(ARG32(0));
    RET(0);
}
HLE(cellGcmSys, cellGcmSetFlip) {
    ctx_emit(c, ARG32(0), {(1u << 18) | 0xFEAC, ARG32(1)});
    RET(0);
}
HLE(cellGcmSys, cellGcmSetWaitFlip) { RET(0); }
HLE(cellGcmSys, cellGcmFlush) {
    u32 off;
    rsx::address_to_offset(vm_r32(ARG32(0) + 8), &off);
    vm_w32(rsx::CTRL_ADDR, off);
    RET(0);
}
HLE_STUB(cellGcmSys, cellGcmInitCursor)
HLE_STUB(cellGcmSys, cellGcmSetCursorEnable)
HLE_STUB(cellGcmSys, cellGcmSetCursorDisable)
HLE_STUB(cellGcmSys, cellGcmSetCursorImageOffset)
HLE_STUB(cellGcmSys, cellGcmSetCursorPosition)
HLE_STUB(cellGcmSys, cellGcmUpdateCursor)
HLE_STUB(cellGcmSys, cellGcmDumpGraphicsError)
