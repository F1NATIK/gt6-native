// Guest address space: one 4 GB host reservation, committed per allocation.
// Layout follows the PS3 user process map:
//   0x00010000 main (ELF image, small allocations)   0x20000000 user memory, 64K pages
//   0x30000000 user memory, 1M pages                 0x40000000 RSX context (control regs, labels)
//   0x50000000 mmapper address space
//   0xC0000000 RSX local memory (256 MB)             0xD0000000 thread stacks
//   0xE0000000 SPU (raw SPU / SPU thread local stores)
#pragma once
#include "core/common.h"

namespace vm {

enum Area { MAIN, USER64K, USER1M, MMAP, VIDEO, STACK, SPU, RSXCTX, AREA_COUNT };

bool init();
// Rows [first, last) of an image at addr (pitch bytes per row) written since the last call for that
// range (page granular); false if nothing was written.
bool written_rows(u32 addr, u32 size, u32 pitch, u32* first, u32* last);
void forget_writes(u32 addr, u32 size);  // after the host itself wrote what the GPU already has
// Whether any page of the range was written since its write watch was last reset (no reset).
bool any_written(u32 addr, u32 size);
// A second reader of the same record, when two renderers run side by side (GT6_RENDERER=both): the first uses the
// functions above and goes first, this one sees all it saw.
void watch2_enable();
bool watch2_written_rows(u32 addr, u32 size, u32 pitch, u32* first, u32* last);
bool watch2_any_written(u32 addr, u32 size);
void watch2_forget(u32 addr, u32 size);
bool commit(u32 addr, u32 size);
bool decommit(u32 addr, u32 size);
bool is_committed(u32 addr, u32 size = 1);

// Allocate `size` bytes (rounded to the area page size) aligned to `align`; 0 on failure.
u32 alloc(Area area, u32 size, u32 align = 0x10000, bool commit_now = true);
u32 alloc_fixed(Area area, u32 addr, u32 size, bool commit_now = true);
bool dealloc(u32 addr);
u32 block_size(u32 addr);  // size of the allocation starting at addr, 0 if none

// User memory accounting (sys_memory_*): the PS3 gives games 213 MB.
constexpr u32 USER_MEMORY_TOTAL = 0x0D500000;
u32 user_used();
bool user_charge(u32 bytes);
void user_release(u32 bytes);

}  // namespace vm
