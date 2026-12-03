// cellSysutil (system callbacks, system parameters, video/audio output, dialogs),
// cellGame (boot/content paths) and cellSysmodule (firmware module loading).
#include <deque>
#include <windows.h>

#include "core/hle.h"
#include "core/ppu_thread.h"
#include "core/settings.h"
#include "lv2/vfs.h"
#include "rsx/rsx.h"

// ---- sysutil callbacks ------------------------------------------------------------
struct SysutilCb {
    u32 func = 0, userdata = 0;
};
static SysutilCb g_cbs[4];
static std::mutex g_cb_mtx;
static std::deque<std::pair<u64, u64>> g_events;  // (status, param)
struct PendingCall {
    u32 opd;
    u64 args[4];
    int n;
};
static std::deque<PendingCall> g_calls;  // utility callbacks delivered from cellSysutilCheckCallback

void sysutil_post_event(u64 status, u64 param) {
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    g_events.push_back({status, param});
}

// Utilities (music player, dialogs, ...) report asynchronous results by calling the game's
// function on the thread that polls cellSysutilCheckCallback.
void sysutil_post_call(u32 opd, std::initializer_list<u64> args) {
    PendingCall pc{opd, {}, 0};
    for (u64 a : args)
        if (pc.n < 4) pc.args[pc.n++] = a;
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    g_calls.push_back(pc);
}

HLE(cellSysutil, cellSysutilRegisterCallback) {
    u32 slot = ARG32(0);
    if (slot >= 4) RET(0x8002b101);
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    g_cbs[slot] = {ARG32(1), ARG32(2)};
    RET(0);
}
HLE(cellSysutil, cellSysutilUnregisterCallback) {
    u32 slot = ARG32(0);
    if (slot >= 4) RET(0x8002b101);
    std::lock_guard<std::mutex> lk(g_cb_mtx);
    g_cbs[slot] = {};
    RET(0);
}
HLE(cellSysutil, cellSysutilCheckCallback) {
    for (;;) {
        std::pair<u64, u64> ev;
        SysutilCb cbs[4];
        {
            std::lock_guard<std::mutex> lk(g_cb_mtx);
            if (g_events.empty()) break;
            ev = g_events.front();
            g_events.pop_front();
            memcpy(cbs, g_cbs, sizeof(cbs));
        }
        for (auto& cb : cbs)
            if (cb.func) ppu_call_opd(c, cb.func, {ev.first, ev.second, cb.userdata});
    }
    for (;;) {
        PendingCall pc;
        {
            std::lock_guard<std::mutex> lk(g_cb_mtx);
            if (g_calls.empty()) break;
            pc = g_calls.front();
            g_calls.pop_front();
        }
        ppu_call_opd(c, pc.opd, pc.args, pc.n);
    }
    RET(0);
}

// ---- cellMusic (custom soundtracks): a player with nothing selected ---------------------------
enum : u64 { MUSIC_EV_INITIALIZE = 1, MUSIC_EV_FINALIZE = 2, MUSIC_EV_SELECT = 3, MUSIC_EV_PLAYBACK = 4,
             MUSIC_EV_VOLUME = 5, MUSIC_EV_CONTEXT = 6 };
static u32 g_music_cb, g_music_ud;
static void music_result(u64 ev, u32 result) {
    if (g_music_cb) sysutil_post_call(g_music_cb, {ev, result, g_music_ud});
}
HLE(cellMusicUtility, cellMusicInitialize2) {
    // (mode, spu priority, callback, userdata)
    g_music_cb = ARG32(2);
    g_music_ud = ARG32(3);
    music_result(MUSIC_EV_INITIALIZE, 0);
    RET(0);
}
HLE(cellMusicUtility, cellMusicFinalize2) {
    music_result(MUSIC_EV_FINALIZE, 0);
    RET(0);
}
HLE(cellMusicUtility, cellMusicGetPlaybackStatus2) {
    if (ARG32(0)) vm_w32(ARG32(0), 0);  // CELL_MUSIC2_PB_STATUS_STOP
    RET(0);
}
HLE(cellMusicUtility, cellMusicSetPlaybackCommand2) {
    music_result(MUSIC_EV_PLAYBACK, 0);
    RET(0);
}
HLE(cellMusicUtility, cellMusicSetVolume2) {
    music_result(MUSIC_EV_VOLUME, 0);
    RET(0);
}
HLE(cellMusicUtility, cellMusicSetSelectionContext2) {
    music_result(MUSIC_EV_CONTEXT, 0);
    RET(0);
}
HLE(cellMusicUtility, cellMusicSelectContents2) {
    music_result(MUSIC_EV_SELECT, 1);  // CELL_MUSIC2_CANCELED: the user picked nothing
    RET(0);
}

HLE(cellSysutil, cellSysutilGetSystemParamInt) {
    u32 id = ARG32(0), out = ARG32(1);
    s32 v = 0;
    switch (id) {
    case 0x0111: v = g_settings.language; break;      // LANG (1 English)
    case 0x0112: v = g_settings.enter_button; break;  // ENTER_BUTTON_ASSIGN (1 cross)
    case 0x0114: v = 1; break;   // DATE_FORMAT: DDMMYYYY
    case 0x0115: v = 0; break;   // TIME_FORMAT: 24h
    case 0x0116: v = 0; break;   // TIMEZONE (minutes)
    case 0x0117: v = 0; break;   // SUMMERTIME
    case 0x0121: v = 0; break;   // GAME_PARENTAL_LEVEL: off
    case 0x0123: v = 0; break;
    case 0x0141: v = 0; break;   // CURRENT_USER_HAS_NP_ACCOUNT
    case 0x0151: v = 0; break;   // CAMERA_PLFREQ
    case 0x0152: v = 1; break;   // PAD_RUMBLE on
    case 0x0153: v = 0; break;   // KEYBOARD_TYPE
    case 0x0156: v = 0; break;   // PAD_AUTOOFF
    default:
        LOGW("cellSysutilGetSystemParamInt(0x%x): unknown id", id);
    }
    vm_w32(out, (u32)v);
    RET(0);
}
HLE(cellSysutil, cellSysutilGetSystemParamString) {
    u32 id = ARG32(0), buf = ARG32(1), size = ARG32(2);
    std::string s = (id == 0x0113 || id == 0x0131) ? "Player" : "";
    if (size) vm_wstr(buf, s, size);
    RET(0);
}

// ---- video out ----------------------------------------------------------------------
static void resolution_of(u32 id, u32* w, u32* h) {
    switch (id) {
    case 1: *w = 1920; *h = 1080; break;
    case 2: *w = 1280; *h = 720; break;
    case 4: *w = 720; *h = 480; break;
    case 5: *w = 720; *h = 576; break;
    default: *w = 1280; *h = 720;
    }
}
HLE(cellSysutil, cellVideoOutGetState) {
    u32 st = ARG32(2);
    if (ARG32(0) != 0) {  // secondary output: disabled
        memset(vm_ptr(st), 0, 16);
        RET(0);
    }
    memset(vm_ptr(st), 0, 16);
    vm_w8(st + 0, 2);  // CELL_VIDEO_OUT_OUTPUT_STATE_ENABLED
    vm_w8(st + 1, 1);  // RGB
    vm_w8(st + 8, (u8)rsx::g_gcm.resolution_id);
    vm_w8(st + 9, 0);  // progressive
    vm_w8(st + 10, 0);
    vm_w8(st + 11, 2);  // 16:9
    vm_w16(st + 14, 1);  // 59.94 Hz
    RET(0);
}
HLE(cellSysutil, cellVideoOutGetResolution) {
    u32 w, h;
    resolution_of(ARG32(0), &w, &h);
    vm_w16(ARG32(1), (u16)w);
    vm_w16(ARG32(1) + 2, (u16)h);
    RET(0);
}
HLE(cellSysutil, cellVideoOutGetResolutionAvailability) {
    u32 id = ARG32(1);
    RET(id == 1 || id == 2 || id == 4 || id == 5 ? 1 : 0);
}
HLE(cellSysutil, cellVideoOutConfigure) {
    u32 cfg = ARG32(1);
    u32 id = vm_r8(cfg);
    rsx::g_gcm.resolution_id = id;
    resolution_of(id, &rsx::g_gcm.width, &rsx::g_gcm.height);
    LOGI("cellVideoOutConfigure(resolution %u -> %ux%u, format %u, pitch %u)", id, rsx::g_gcm.width,
         rsx::g_gcm.height, vm_r8(cfg + 1), vm_r32(cfg + 12));
    RET(0);
}
HLE(cellSysutil, cellVideoOutGetConfiguration) {
    u32 cfg = ARG32(1);
    memset(vm_ptr(cfg), 0, 16);
    vm_w8(cfg, (u8)rsx::g_gcm.resolution_id);
    vm_w8(cfg + 1, 0);  // X8R8G8B8
    vm_w8(cfg + 2, 2);
    vm_w32(cfg + 12, rsx::g_gcm.width * 4);
    if (ARG32(2)) memset(vm_ptr(ARG32(2)), 0, 4);
    RET(0);
}
HLE(cellSysutil, cellVideoOutGetNumberOfDevice) { RET(ARG32(0) == 0 ? 1 : 0); }
HLE(cellSysutil, cellVideoOutGetDeviceInfo) {
    u32 info = ARG32(2);
    memset(vm_ptr(info), 0, 0x100);
    vm_w8(info + 0, 0x01);  // portType HDMI
    vm_w8(info + 1, 1);     // colorSpace RGB
    vm_w16(info + 2, 0);    // latency
    vm_w8(info + 4, 2);     // availableModeCount
    vm_w8(info + 5, 2);     // state enabled
    vm_w8(info + 6, 1);     // rgbOutputRange full
    // availableModes[] (8 bytes each) after the 12-byte header and the 20-byte colorInfo
    u32 modes = info + 0x20;
    const u8 ids[2] = {1, 2};
    for (int i = 0; i < 2; i++) {
        vm_w8(modes + i * 8 + 0, ids[i]);
        vm_w8(modes + i * 8 + 1, 0);
        vm_w8(modes + i * 8 + 2, 0);
        vm_w8(modes + i * 8 + 3, 2);
        vm_w16(modes + i * 8 + 6, 1);
    }
    RET(0);
}
HLE(cellSysutil, cellVideoOutGetConvertCursorColorInfo) { RET(0); }
HLE(cellSysutil, cellVideoOutRegisterCallback) { RET(0); }
HLE(cellSysutil, cellVideoOutUnregisterCallback) { RET(0); }
HLE(cellSysutil, cellVideoOutGetGamma) {
    float g = 1.0f;
    u32 b;
    memcpy(&b, &g, 4);
    vm_w32(ARG32(1), b);
    RET(0);
}
HLE(cellSysutil, cellVideoOutSetGamma) { RET(0); }
HLE(cellSysutilAvconfExt, cellVideoOutGetScreenSize) { RET(0x8002b22d); }  // CELL_VIDEO_OUT_ERROR_VALUE_IS_NOT_SET

// ---- audio out ------------------------------------------------------------------------
HLE(cellSysutil, cellAudioOutGetState) {
    u32 st = ARG32(2);
    memset(vm_ptr(st), 0, 16);
    vm_w8(st + 0, ARG32(0) == 0 ? 2 : 0);
    vm_w8(st + 1, 0);       // LPCM
    vm_w32(st + 8, 0);      // downMixer
    vm_w8(st + 12, 0);      // soundMode.type LPCM
    vm_w8(st + 13, 2);      // channels
    vm_w8(st + 14, 0x04);   // 48 kHz
    vm_w32(st + 16, 0x1);   // layout 2ch
    RET(0);
}
HLE(cellSysutil, cellAudioOutGetSoundAvailability) {
    u32 type = ARG32(1);
    RET(type == 0 ? 2 : 0);  // LPCM stereo
}
HLE(cellSysutil, cellAudioOutGetSoundAvailability2) {
    u32 type = ARG32(1);
    RET(type == 0 ? 2 : 0);
}
HLE(cellSysutil, cellAudioOutConfigure) { RET(0); }
HLE(cellSysutil, cellAudioOutGetNumberOfDevice) { RET(ARG32(0) == 0 ? 1 : 0); }
HLE(cellSysutil, cellAudioOutGetDeviceInfo) {
    memset(vm_ptr(ARG32(2)), 0, 0x40);
    vm_w8(ARG32(2) + 0, 0x01);
    vm_w8(ARG32(2) + 1, 1);
    RET(0);
}
HLE(cellSysutil, cellAudioOutGetConfiguration) {
    memset(vm_ptr(ARG32(1)), 0, 16);
    vm_w8(ARG32(1), 2);
    RET(0);
}
HLE(cellSysutil, cellAudioOutSetCopyControl) { RET(0); }
HLE(cellSysutil, cellAudioOutRegisterCallback) { RET(0); }
HLE(cellSysutil, cellAudioOutUnregisterCallback) { RET(0); }

// ---- misc sysutil ------------------------------------------------------------------------
HLE(cellSysutil, cellSysCacheMount) {
    u32 p = ARG32(0);
    std::string id = vm_str(p, 32);
    std::string path = "/dev_hdd1/caches/" + (id.empty() ? std::string("default") : id);
    vfs::mkdir("/dev_hdd1/caches");
    vfs::mkdir(path);
    vm_wstr(p + 32, path, 1024);
    LOGI("cellSysCacheMount(%s) -> %s", id.c_str(), path.c_str());
    RET(1);  // CELL_SYSCACHE_RET_OK_RELAYED
}
HLE(cellSysutil, cellSysCacheClear) { RET(0); }
HLE(cellSysutil, cellSysutilGetBgmPlaybackStatus) {
    memset(vm_ptr(ARG32(0)), 0, 32);
    RET(0);
}
HLE(cellSysutil, cellSysutilGetBgmPlaybackStatus2) {
    memset(vm_ptr(ARG32(0)), 0, 8);
    RET(0);
}
HLE_STUB(cellSysutil, cellSysutilEnableBgmPlayback)
HLE_STUB(cellSysutil, cellSysutilDisableBgmPlayback)
HLE_STUB(cellSysutil, cellSysutilEnableBgmPlaybackEx)
HLE_STUB(cellSysutil, cellSysutilDisableBgmPlaybackEx)
HLE_STUB(cellSysutil, cellSysutilSetBgmPlaybackExtraParam)
HLE_STUB(cellSysutil, cellSaveDataEnableOverlay)
HLE_STUB(cellSysutil, cellScreenShotEnable)
HLE_STUB(cellSysutil, cellScreenShotDisable)
HLE_STUB(cellSysutil, cellScreenShotSetParameter)
HLE_STUB(cellSysutil, cellScreenShotSetOverlayImage)
HLE(cellSysutil, cellSysutilGetLicenseArea) { RET(2); }  // SCEE

static u32 g_dialog_cb, g_dialog_ud;
static CallbackThread* g_dialog_thread;
HLE(cellSysutil, cellMsgDialogOpen2) {
    std::string msg = vm_str(ARG32(1));
    LOGW("cellMsgDialogOpen2(type %x): %s", ARG32(0), msg.c_str());
    g_dialog_cb = ARG32(2);
    g_dialog_ud = ARG32(3);
    // Answer immediately with YES/OK so boot flows continue.
    if (g_dialog_cb) {
        if (!g_dialog_thread) g_dialog_thread = callback_thread_create("msgdialog", 1000);
        u32 type = ARG32(0);
        u32 button = (type & 0x70) == 0x10 ? 1 /*YES*/ : 1 /*OK*/;
        callback_thread_post(g_dialog_thread, g_dialog_cb, {button, g_dialog_ud});
    }
    RET(0);
}
HLE(cellSysutil, cellMsgDialogOpenErrorCode) {
    LOGW("cellMsgDialogOpenErrorCode(%08x)", ARG32(0));
    if (ARG32(1)) {
        if (!g_dialog_thread) g_dialog_thread = callback_thread_create("msgdialog", 1000);
        callback_thread_post(g_dialog_thread, ARG32(1), {1, ARG32(2)});
    }
    RET(0);
}
HLE_STUB(cellSysutil, cellMsgDialogClose)
HLE_STUB(cellSysutil, cellMsgDialogAbort)
HLE_STUB(cellSysutil, cellMsgDialogProgressBarSetMsg)
HLE_STUB(cellSysutil, cellMsgDialogProgressBarReset)
HLE_STUB(cellSysutil, cellMsgDialogProgressBarInc)
HLE_STUB(cellSysutil, cellMsgDialogSetMsg)

// ---- cellGame ---------------------------------------------------------------------------------
// cellGameContentPermit hands out the directory of the most recent check: the disc after
// cellGameBootCheck, the HDD game data directory after cellGameDataCheck (GT6 keeps its
// installed update data and save copies there).
static std::string g_content_dir = "/dev_bdvd/PS3_GAME";

HLE(cellGame, cellGameBootCheck) {
    g_content_dir = "/dev_bdvd/PS3_GAME";
    vm_w32(ARG32(0), 1);  // CELL_GAME_GAMETYPE_DISC
    vm_w32(ARG32(1), 0);
    if (ARG32(2)) {
        vm_w32(ARG32(2) + 0, 40u << 20);   // hddFreeSizeKB
        vm_w32(ARG32(2) + 4, 0xFFFFFFFF);  // sizeKB not calculated
        vm_w32(ARG32(2) + 8, 0);
    }
    if (ARG32(3)) vm_wstr(ARG32(3), "", 32);
    RET(0);
}
HLE(cellGame, cellGamePatchCheck) {
    if (ARG32(0)) {
        vm_w32(ARG32(0) + 0, 40u << 20);
        vm_w32(ARG32(0) + 4, 0xFFFFFFFF);
        vm_w32(ARG32(0) + 8, 0);
    }
    RET(0);
}
HLE(cellGame, cellGameDataCheck) {
    u32 type = ARG32(0);
    std::string dir = vm_str(ARG32(1));
    if (ARG32(2)) {
        vm_w32(ARG32(2) + 0, 40u << 20);
        vm_w32(ARG32(2) + 4, 0xFFFFFFFF);
        vm_w32(ARG32(2) + 8, 0);
    }
    if (type == 1) {  // CELL_GAME_GAMETYPE_DISC
        g_content_dir = "/dev_bdvd/PS3_GAME";
        RET(0);
    }
    vfs::Stat st;
    bool exists = vfs::stat("/dev_hdd0/game/" + dir, &st) == 0;
    LOGI("cellGameDataCheck(%u, %s) -> %s", type, dir.c_str(), exists ? "exists" : "none");
    g_content_dir = "/dev_hdd0/game/" + dir;
    RET(exists ? 0 : 2);  // CELL_GAME_RET_NONE
}
HLE(cellGame, cellGameContentPermit) {
    vm_wstr(ARG32(0), g_content_dir, 128);
    vm_wstr(ARG32(1), g_content_dir + "/USRDIR", 128);
    LOGI("cellGameContentPermit -> %s", g_content_dir.c_str());
    RET(0);
}
HLE(cellGame, cellGameGetParamString) {
    u32 id = ARG32(0), buf = ARG32(1), size = ARG32(2);
    std::string s;
    switch (id) {
    case 100: s = "BCES01893"; break;   // TITLE_ID
    case 101: s = "01.00"; break;       // VERSION
    case 102: s = "GRAN TURISMO 6"; break;
    case 105: s = "04.4000"; break;     // PS3_SYSTEM_VER
    case 106: s = "01.22"; break;       // APP_VER
    default: s = "Gran Turismo\xe2\x84\xa2" "6";
    }
    if (size) vm_wstr(buf, s, size);
    RET(0);
}
HLE(cellGame, cellGameGetParamInt) {
    u32 id = ARG32(0);
    s32 v = 0;
    if (id == 102) v = 0;       // PARENTAL_LEVEL
    else if (id == 103) v = 0x3F;  // RESOLUTION: 480/576/720/1080
    else if (id == 104) v = 0x17;  // SOUND_FORMAT
    vm_w32(ARG32(1), (u32)v);
    RET(0);
}
HLE(cellGame, cellGameGetSizeKB) {
    vm_w32(ARG32(0), 0);
    RET(0);
}
HLE(cellGame, cellGameGetDiscContentInfoUpdatePath) {
    vm_wstr(ARG32(0), "/dev_hdd0/game/BCES01893", 128);
    RET(0);
}
HLE(cellGame, cellGameSetParamString) { RET(0); }
HLE(cellGame, cellGameCreateGameData) {
    vm_wstr(ARG32(1), "/dev_hdd0/game/" + vm_str(ARG32(0) + 0x20), 128);
    vm_wstr(ARG32(2), "/dev_hdd0/game/" + vm_str(ARG32(0) + 0x20) + "/USRDIR", 128);
    RET(0);
}
HLE(cellGame, cellGameContentErrorDialog) {
    LOGW("cellGameContentErrorDialog(%u, %u)", ARG32(0), ARG32(1));
    RET(0);
}

// ---- cellSysmodule ---------------------------------------------------------------------------
HLE(cellSysmodule, cellSysmoduleLoadModule) {
    LOGI("cellSysmoduleLoadModule(0x%04x) lr=%08x", ARG32(0), (u32)c.lr);
    RET(0);
}
HLE(cellSysmodule, cellSysmoduleUnloadModule) {
    LOGI("cellSysmoduleUnloadModule(0x%04x)", ARG32(0));
    RET(0);
}
HLE(cellSysmodule, cellSysmoduleIsLoaded) { RET(0); }
HLE(cellSysmodule, cellSysmoduleInitialize) { RET(0); }
HLE(cellSysmodule, cellSysmoduleFinalize) { RET(0); }
HLE(cellSysmodule, cellSysmoduleSetMemcontainer) { RET(0); }
