// NPDRM data files (EDATA / SDATA, magic "NPD\0"): licence checks and decryption for DLC the player owns.
//
// No PS3 keys are built in. The player supplies them in a text file (ps3_keys.txt next to gt6-launcher.ini,
// or the path in GT6_PS3_KEYS), one "NAME = hex" per line. Licences are the player's own .rap files, looked up
// like RPCS3 does: /dev_hdd0/home/00000001/exdata/<content id>.rap (the run tree first, then the RPCS3 tree).
// A DLC file that is already decrypted (no "NPD\0" header) is used as it is, with no keys or licence.
//
// GT6 opens its DLC vouchers (USRDIR/vou/vouNN.edat) with sceNpDrmIsAvailable(klicensee, path) and then
// cellFsOpen(path, ..., arg = {u64 2}, 8). Compressed EDATA is not handled (GT6's vouchers are not compressed).
#pragma once
#include "core/common.h"

namespace npdrm {

enum : u32 {
    SCE_NP_DRM_ERROR_INVALID_PARAM = 0x80029502,
    SCE_NP_DRM_ERROR_NO_ENTITLEMENT = 0x80029513,
    SCE_NP_DRM_ERROR_BAD_FORMAT = 0x80029515,
    SCE_NP_DRM_ERROR_LICENSE_NOT_FOUND = 0x80029521,
    CELL_EFSSPECIFIC = 0x80010038,
};

struct Info {
    bool npd = false;  // false: plain (already decrypted) file
    s32 version = 0, license = 0;
    u32 flags = 0;
    std::string content_id;
};
Info inspect(const std::vector<u8>& file);

// Path of the player's key file, and whether every key a licence type needs is in it ("" = fine, else what is missing).
std::string keys_path();
std::string keys_missing(const Info& info);

// Check that the player can open this file: key file complete, .rap present (type 2) or klicensee fits (type 3).
// Registers the klicensee for decrypt(). Returns 0 or an SCE_NP_DRM error, with a reason for the log.
s32 check_license(const std::vector<u8>& file, const u8 klic[16], std::string* why);

// Decrypt a whole file. Plain files come back unchanged.
bool decrypt(const std::vector<u8>& file, std::vector<u8>& out, std::string* err);

}  // namespace npdrm
