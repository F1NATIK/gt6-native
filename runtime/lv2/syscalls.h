// Kernel services shared between the syscall table and HLE libraries.
#pragma once
#include "core/common.h"

namespace vfs { struct Stat; }

void lv2_register_syscall(u32 n, const char* name, void (*fn)(PPUContext&, u8*));
// Define a system call handler in any translation unit: LV2_SYSCALL(130, sys_event_queue_receive) { ... }
#define LV2_SYSCALL(N, NAME)                                          \
    static void sc_##NAME(PPUContext& c, u8* m);                      \
    static struct sc_reg_##NAME {                                     \
        sc_reg_##NAME() { lv2_register_syscall(N, #NAME, sc_##NAME); } \
    } sc_reg_inst_##NAME;                                             \
    static void sc_##NAME(PPUContext& c, u8* m)

s32 lv2_memory_allocate(u32 size, u64 flags, u32* addr);
s32 lv2_memory_free(u32 addr);
s32 lv2_mmapper_allocate_address(u64 size, u64 flags, u64 align, u32* addr);
s32 lv2_mmapper_allocate_shared(u64 size, u32* mem_id);
s32 lv2_mmapper_free_shared(u32 id);
s32 lv2_mmapper_map(u32 addr, u32 id, u64 flags);
s32 lv2_mmapper_unmap(u32 addr, u32* id_out);
void write_fs_stat(u32 addr, const vfs::Stat& st);

// Small guest heap (liblv2 malloc) usable by runtime code.
u32 guest_malloc(u32 size, u32 align = 16);
void guest_free(u32 addr);
