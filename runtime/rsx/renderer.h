// Renderer back end interface used by the RSX front end.
#pragma once
#include "core/common.h"

void renderer_init();
const wchar_t* renderer_name();  // the one in use, for the window title
// Handle a 3D/2D method write; return false if the method is not (yet) understood.
bool renderer_method(u32 reg, u32 arg);
// A run of n transform program words (reg 0x0B80..0x0BFC) or vertex constants (0x1F00..0x1F7C) straight from the
// command buffer (big-endian, in registers reg, reg + 4, ...): what n renderer_method calls would do. GT6 sends its
// vertex programs and their constants again for nearly every draw, which is over half of all method writes.
// Only while renderer_method_runs() says so (the back end takes them: Vulkan on its own).
bool renderer_method_runs();
void renderer_method_run(u32 reg, const u8* be_words, u32 n);
void renderer_poll_reports_n(u32 calls);  // renderer_poll_reports, as if called that many times
// Flush pending GPU work so CPU-visible results (labels, reports, surfaces) are current.
void renderer_sync();
// Land copies into main memory still being read back: before any point the CPU/SPUs may look
// (labels, semaphores, reports, flips, an idle FIFO).
void renderer_complete_readbacks();
// Present display buffer `id` (blocks until the frame is handed to the window).
void renderer_flip(u32 id);
// Guest memory at [addr, addr + size) was written outside the renderer (cached textures are stale).
void renderer_invalidate(u32 addr, u32 size);
// ZPASS_PIXEL_CNT (occlusion) reports: counting on/off, counter reset, a report of the count so far
// (written to guest memory once the GPU has it), and writing every report still pending.
void renderer_zpass_enable(bool on);
void renderer_zpass_clear();
void renderer_zpass_report(u32 ea, u64 timestamp);
void renderer_fixed_report(u32 ea, u64 timestamp, u32 value);  // another report type, in order with those
void renderer_complete_reports();
void renderer_poll_reports();  // writes the reports the GPU has finished
// NV3089 scaled image copy into the NV3062 destination (all parameters are in the method registers).
void renderer_scaled_image();
// Log draw-path timing and texture traffic since the last call (diagnostics).
void renderer_debug_stats();
