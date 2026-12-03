// rsx/renderer.h's functions are this file's names for the OpenGL back end (renderer_dispatch.cpp chooses the back
// end). Include before rsx/renderer.h.
#pragma once
#define renderer_init gl_renderer_init
#define renderer_method gl_renderer_method
#define renderer_sync gl_renderer_sync
#define renderer_complete_readbacks gl_renderer_complete_readbacks
#define renderer_flip gl_renderer_flip
#define renderer_invalidate gl_renderer_invalidate
#define renderer_zpass_enable gl_renderer_zpass_enable
#define renderer_zpass_clear gl_renderer_zpass_clear
#define renderer_zpass_report gl_renderer_zpass_report
#define renderer_fixed_report gl_renderer_fixed_report
#define renderer_complete_reports gl_renderer_complete_reports
#define renderer_poll_reports gl_renderer_poll_reports
#define renderer_scaled_image gl_renderer_scaled_image
#define renderer_debug_stats gl_renderer_debug_stats
