// Firmware (PRX) function emulation: implementations register by library + name,
// and the import table translated from EMAIN is matched to them by NID at startup.
#pragma once
#include "core/common.h"

typedef void (*hle_fn)(PPUContext& c, u8* m);

struct HleRegistrar {
    HleRegistrar(const char* lib, const char* name, hle_fn fn, bool override_lle = false);
};

// Define an HLE function: HLE(cellGcmSys, cellGcmInit) { ... uses c, m, ARG(n), RET(v) ... }
#define HLE(LIB, NAME)                                                       \
    static void hle_##LIB##_##NAME(PPUContext& c, u8* m);                    \
    static HleRegistrar hle_reg_##LIB##_##NAME(#LIB, #NAME, hle_##LIB##_##NAME); \
    static void hle_##LIB##_##NAME(PPUContext& c, u8* m)

// Like HLE, but also replaces the export of a translated firmware module (which normally wins).
#define HLE_OVERRIDE(LIB, NAME)                                                    \
    static void hle_##LIB##_##NAME(PPUContext& c, u8* m);                          \
    static HleRegistrar hle_reg_##LIB##_##NAME(#LIB, #NAME, hle_##LIB##_##NAME, true); \
    static void hle_##LIB##_##NAME(PPUContext& c, u8* m)

// Register names of functions that are deliberately stubbed (return CELL_OK) so logs show names.
#define HLE_STUB(LIB, NAME) HLE(LIB, NAME) { (void)m; LOGT("stub " #LIB "::" #NAME); RET(0); }

u32 nid_of(const char* name);
void hle_init();
const char* hle_name(u32 import_index);
void hle_dump_calls();  // log every import called so far with its call count

// Call a guest function through its OPD (function descriptor) from runtime code.
u64 ppu_call_opd(PPUContext& c, u32 opd, const u64* args, int nargs);
inline u64 ppu_call_opd(PPUContext& c, u32 opd, std::initializer_list<u64> a) {
    return ppu_call_opd(c, opd, a.begin(), (int)a.size());
}
