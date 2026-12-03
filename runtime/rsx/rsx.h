// RSX (GPU) front end: GCM memory mapping, control registers, labels/reports, the FIFO
// command processor, flips and vblank. Drawing is delegated to a renderer back end.
#pragma once
#include "core/common.h"

namespace rsx {

constexpr u32 LOCAL_BASE = 0xC0000000;
constexpr u32 LOCAL_SIZE = 0x10000000;
constexpr u32 LOCAL_USER_SIZE = 0x0F900000;  // what cellGcmGetConfiguration reports
constexpr u32 CTX_BASE = 0x40000000;
constexpr u32 CTRL_ADDR = 0x40100040;    // CellGcmControl {put, get, ref}
constexpr u32 LABEL_ADDR = 0x40300000;   // 256 labels x 16 bytes
constexpr u32 OFFSET_TABLE_ADDR = 0x40400000;
constexpr u32 REPORT_LOCAL = LOCAL_BASE + 0x0FE00000;  // local report area (2048 x 16 bytes)

enum : u32 { LOCATION_LOCAL = 0, LOCATION_MAIN = 1 };

struct DisplayBuffer {
    u32 offset = 0, pitch = 0, width = 0, height = 0;
};

struct Gcm {
    bool inited = false;
    u32 io_addr = 0, io_size = 0;
    u32 context_addr = 0;     // CellGcmContextData
    u16 io_to_ea[4096];       // MB granularity, 0xFFFF = unmapped
    u16 ea_to_io[4096];
    DisplayBuffer display[8];
    u32 flip_mode = 2;        // CELL_GCM_DISPLAY_VSYNC
    std::atomic<u32> flip_status{0};
    std::atomic<u32> current_buffer{0};
    std::atomic<u64> vblank_count{0};
    std::atomic<u64> last_flip_time{0};
    u32 flip_handler = 0, vblank_handler = 0, user_handler = 0, queue_handler = 0;
    std::atomic<u64> flips{0}, methods{0}, draws{0};  // statistics
    std::atomic<u64> first_text_us{0};  // host time of the first glyph pass (debug: GT6_AUTOPAD_FROM)
    u64 readback_us = 0;  // host time the last copy into main memory was read back (FIFO thread only)
    // debug (GT6_COMPOSITE_TIMING): host times of the SPUs' first read of the 3D frame copy and
    // their last write into the display buffers since the last report
    std::atomic<u64> comp_first_get{~0ull}, comp_last_put{0}, comp_first_notify{~0ull};
    u32 resolution_id = 2, width = 1280, height = 720;
};
extern Gcm g_gcm;

void init(u32 cmd_size, u32 io_size, u32 io_addr);
bool map_io(u32 ea, u32 io, u32 size);
bool unmap_io_by_ea(u32 ea);
bool unmap_io_by_offset(u32 io);
s32 address_to_offset(u32 ea, u32* offset);
u32 io_to_ea(u32 io);           // 0 if unmapped
u32 offset_to_ea(u32 offset, u32 location);
u64 timestamp_ns();

// Called by the FIFO processor for every method write.
void method(u32 reg, u32 arg);
// Write a GET_REPORT result into guest memory (FIFO thread).
void land_report(u32 ea, u64 ts, u32 value);
// cellGcmSetFlipImmediate: show display buffer `buffer` now (presented by the FIFO thread).
void flip_immediate(u32 buffer);
// Log the most recent FIFO commands (stall diagnostics).
void debug_dump_trace();
void debug_acquire_stats();  // FIFO semaphore-acquire wait times since the last call
void flip_trace(char type, u32 v);  // diagnostics: GT6_FLIPTRACE (see rsx.cpp)
bool flip_trace_on();
void debug_flip_gaps();      // how many vblanks apart the flips since the last call were
u32 debug_method_ea();       // guest address of the FIFO word holding the method argument being run
// An SPU DMA wrote into the label area: wakes a FIFO waiting on a semaphore there.
void label_written();

// Window / presentation thread (runs on the host main thread).
void display_loop();

}  // namespace rsx
