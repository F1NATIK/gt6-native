// cellSpurs: the SPURS attribute setup. The rest of libsre stays translated.
//
// A SPURS instance created "exit if no work" stops its SPU thread group whenever it runs out of
// work, and its PPU handler thread starts the group again when work arrives. That hand-over is
// sometimes missed at boot for GT6's one-SPU audio instance: its handler keeps finding nothing to
// run while the audio thread waits for a task that never starts, and the game hangs on a black
// screen. With the flag off the kernels stay resident and wait for work themselves (blocked on a
// lock-line event, no busy loop), which also spares restarting the group many times a second.
#include "core/hle.h"
#include "core/memory.h"

namespace {
const s32 ERR_NULL = (s32)0x80410711, ERR_ALIGN = (s32)0x80410710, ERR_INVAL = (s32)0x80410702;
}  // namespace

// _cellSpursAttributeInitialize(attr, revision, sdkVersion, nSpus, spuPriority, ppuPriority, exitIfNoWork)
// CellSpursAttribute (512 bytes): revision 0x0, sdkVersion 0x4, nSpus 0x8, spuPriority 0xC,
// ppuPriority 0x10, exitIfNoWork (byte) 0x14, the rest zero.
HLE_OVERRIDE(cellSpurs, _cellSpursAttributeInitialize) {
    u32 attr = ARG32(0), revision = ARG32(1), sdk = ARG32(2), nspus = ARG32(3);
    s32 spu_prio = (s32)ARG32(4), ppu_prio = (s32)ARG32(5);
    bool exit_if_no_work = ARG32(6) & 0xFF;
    if (!attr) RET(ERR_NULL);
    if (attr & 7) RET(ERR_ALIGN);
    if (!nspus || nspus > 6) RET(ERR_INVAL);
    for (u32 i = 0; i < 512; i += 4) vm_w32(attr + i, 0);
    vm_w32(attr + 0x0, revision);
    vm_w32(attr + 0x4, sdk);
    vm_w32(attr + 0x8, nspus);
    vm_w32(attr + 0xC, (u32)spu_prio);
    vm_w32(attr + 0x10, (u32)ppu_prio);
    vm_w8(attr + 0x14, 0);  // exitIfNoWork: always off (see above)
    LOGI("SPURS attribute %08x: %u SPUs, priorities %d/%d, exit if no work %d (kept resident)", attr, nspus, spu_prio,
         ppu_prio, exit_if_no_work);
    RET(0);
}
