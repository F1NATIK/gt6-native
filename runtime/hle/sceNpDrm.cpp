// sceNpDrm: licence checks for NPDRM data files the player supplies (GT6's DLC vouchers, USRDIR/vou/vouNN.edat).
// Keys and licences come from the player (lv2/npdrm.h); plain, already decrypted files pass without either.
#include "core/hle.h"
#include "core/ppu_thread.h"
#include "lv2/npdrm.h"
#include "lv2/vfs.h"

static s32 drm_is_available(u32 klic_addr, u32 path_addr) {
    if (!path_addr) return (s32)npdrm::SCE_NP_DRM_ERROR_INVALID_PARAM;
    std::string path = vm_str(path_addr, 0x100);
    u8 klic[16] = {};
    if (klic_addr) memcpy(klic, vm_ptr(klic_addr), 16);
    u32 fd = 0;
    s32 e = vfs::open(path, vfs::O_RDONLY, &fd);
    if (e) {
        LOGI("sceNpDrmIsAvailable(%s) -> %x (file not found)", path.c_str(), e);
        return e;
    }
    vfs::Stat st;
    vfs::fstat(fd, &st);
    std::vector<u8> f(st.size);
    u64 got = 0;
    if (st.size) vfs::pread(fd, f.data(), st.size, 0, &got);
    vfs::close(fd);
    f.resize(got);
    npdrm::Info info = npdrm::inspect(f);
    if (!info.npd) {
        LOGI("sceNpDrmIsAvailable(%s) -> 0 (plain file)", path.c_str());
        return 0;
    }
    std::string why;
    s32 r = npdrm::check_license(f, klic, &why);
    if (r) LOGW("DLC %s (%s) is locked: %s", info.content_id.c_str(), path.c_str(), why.c_str());
    else LOGI("sceNpDrmIsAvailable(%s) -> 0 (%s, licence type %d)", path.c_str(), info.content_id.c_str(), info.license);
    return r;
}

HLE(sceNp, sceNpDrmIsAvailable) { RET(drm_is_available(ARG32(0), ARG32(1))); }
HLE(sceNp, sceNpDrmIsAvailable2) { RET(drm_is_available(ARG32(0), ARG32(1))); }
