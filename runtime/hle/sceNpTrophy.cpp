// sceNpTrophy, offline: one context and handle, registration reports a completed install, and
// unlocks are only logged (no trophy files are written).
#include "core/hle.h"
#include "core/ppu_thread.h"

namespace {
enum : u32 { ST_PROCESSING_SETUP = 5, ST_PROCESSING_PROGRESS = 6, ST_PROCESSING_FINALIZE = 7, ST_PROCESSING_COMPLETE = 8 };
}

HLE(sceNpTrophy, sceNpTrophyInit) { RET(0); }
HLE(sceNpTrophy, sceNpTrophyTerm) { RET(0); }
HLE(sceNpTrophy, sceNpTrophyCreateContext) {
    if (ARG32(0)) vm_w32(ARG32(0), 1);
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophyDestroyContext) { RET(0); }
HLE(sceNpTrophy, sceNpTrophyCreateHandle) {
    if (ARG32(0)) vm_w32(ARG32(0), 1);
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophyDestroyHandle) { RET(0); }
HLE(sceNpTrophy, sceNpTrophyAbortHandle) { RET(0); }

// (context, handle, status callback, arg, options): callback(context, status, completed, total, arg)
HLE(sceNpTrophy, sceNpTrophyRegisterContext) {
    u32 ctx = ARG32(0), cb = ARG32(2), arg = ARG32(3);
    if (cb) {
        const u32 seq[][3] = {{ST_PROCESSING_SETUP, 0, 1}, {ST_PROCESSING_PROGRESS, 1, 1},
                              {ST_PROCESSING_FINALIZE, 1, 1}, {ST_PROCESSING_COMPLETE, 1, 1}};
        for (auto& s : seq) {
            s32 r = (s32)ppu_call_opd(c, cb, {ctx, s[0], s[1], s[2], arg});
            if (r < 0) RET(0x8002290C);  // SCE_NP_TROPHY_ERROR_ABORT
        }
    }
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophyGetRequiredDiskSpace) {
    if (ARG32(2)) vm_w64(ARG32(2), 0);
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophySetSoundLevel) { RET(0); }
HLE(sceNpTrophy, sceNpTrophyGetGameInfo) {
    // details {u32 num trophies/platinum/gold/silver/bronze, char title[128], char description[1024], pad[4]}
    if (ARG32(2)) {
        memset(vm_ptr(ARG32(2)), 0, 20 + 128 + 1024 + 4);
        vm_wstr(ARG32(2) + 20, "Gran Turismo 6", 128);
    }
    if (ARG32(3)) memset(vm_ptr(ARG32(3)), 0, 20);  // data: unlocked counts
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophyGetTrophyUnlockState) {
    if (ARG32(2)) memset(vm_ptr(ARG32(2)), 0, 16);  // 128 flag bits
    if (ARG32(3)) vm_w32(ARG32(3), 0);
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophyUnlockTrophy) {
    LOGI("trophy %d unlocked", (s32)ARG32(2));
    if (ARG32(3)) vm_w32(ARG32(3), (u32)-1);  // no platinum
    RET(0);
}
HLE(sceNpTrophy, sceNpTrophyGetGameProgress) {
    if (ARG32(2)) vm_w32(ARG32(2), 0);
    RET(0);
}
