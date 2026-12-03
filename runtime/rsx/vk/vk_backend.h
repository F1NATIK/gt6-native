// The Vulkan back end's entry points (rsx/renderer.h's functions; renderer_dispatch.cpp chooses the back end).
#pragma once
#include "core/common.h"

bool vk_renderer_start();  // false: this PC cannot run it (OpenGL takes over)
bool vk_renderer_method(u32 reg, u32 arg);
void vk_renderer_sync();
void vk_renderer_complete_readbacks();
void vk_renderer_flip(u32 id);
void vk_renderer_invalidate(u32 addr, u32 size);
void vk_renderer_zpass_enable(bool on);
void vk_renderer_zpass_clear();
void vk_renderer_zpass_report(u32 ea, u64 timestamp);
void vk_renderer_fixed_report(u32 ea, u64 timestamp, u32 value);
void vk_renderer_complete_reports();
void vk_renderer_poll_reports(u32 calls = 1);
void vk_renderer_method_run(u32 reg, const u8* be_words, u32 n);
void vk_renderer_scaled_image();
void vk_renderer_debug_stats();
// GT6_RENDERER=both: OpenGL runs the game, Vulkan draws everything too and is compared with it
void vk_tee_start();
void vk_shader_test(const char* manifest);
void vk_tee_compare(u64 flip);
void vk_tee_after_draw();
