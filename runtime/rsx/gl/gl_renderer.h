// Shared declarations for the OpenGL RSX back end.
#pragma once
#include <cmath>
#include <vector>

#include "core/common.h"
#include "core/settings.h"
#include "rsx/gl/gl.h"

namespace glr {

// A guest pixel position or size in the pixels of a texture drawn at this internal-resolution scale.
inline s32 res_px(float scale, s64 v) { return (s32)std::floor((float)v * scale + 0.5f); }

struct Surface {
    u32 addr = 0, fmt = 0, w = 0, h = 0, pitch = 0;
    bool depth = false;
    bool dirty_gpu = false;  // GPU has written it since the last memory sync
    GLuint tex = 0;
    u64 gen = 0;  // bumped whenever the GPU writes it
    // depth surfaces sampled as 32-bit color: the depth packed into the RSX D24S8 byte layout
    GLuint color_view = 0;
    u32 view_w = 0, view_h = 0;
    u32 conv_w = 0, conv_h = 0;  // the part converted for view_gen
    u64 view_gen = ~0ull;
    u64 checked_epoch = 0;  // last render-target epoch its memory was checked for CPU/SPU writes
    u64 composed_gen = ~0ull;  // gen last copied into the surface whose memory contains this one
    u32 remap = 0xAAE4;        // the component remap its GL swizzle is set to
    float scale = 1.0f;        // its texture holds w x h guest pixels at this internal resolution
    u64 bound = 0;             // when it was last a render target
    std::vector<u64> row_hash;  // what each row holds in guest memory (see sync_surface_from_memory)
    bool recomposed = false;    // row_hash was dropped because the SPUs recompose it, not because it is new
    std::vector<u32> shadow;    // display buffers: its memory when last looked at (see compose_rect)
};

extern bool g_parallel_compile;  // GL_KHR_parallel_shader_compile (non-blocking shader builds)
bool create_shared_context(HDC* dc, HGLRC* rc);

struct State {
    u32 surface_w = 0, surface_h = 0;
    int color_targets = 0;
    u32 depth_fmt = 0;
    Surface* depth_surface = nullptr;  // bound depth/stencil target
    float scale = 1.0f;                // internal-resolution scale of the bound targets
};
extern State g_state;

u32 reg(u32 method);
f32 regf(u32 method);
u32 surface_bpp(u32 fmt, bool depth);
// scale 0: as surface_scale in gl_renderer.cpp decides (color targets)
Surface* get_surface(u32 addr, u32 fmt, bool depth, u32 w, u32 h, u32 pitch, float scale = 0);
// A filtered copy between textures of different scales (glCopyImageSubData needs equal sizes).
void scaled_blit(GLuint src, s32 sx0, s32 sy0, s32 sx1, s32 sy1, GLuint dst, GLenum dst_target, u32 level, s32 dx0,
                 s32 dy0, s32 dx1, s32 dy1);
Surface* find_surface(u32 addr);
Surface* find_surface_at(u32 addr, u32* x, u32* y);  // the color surface whose memory holds addr
GLenum surface_gl_format(const Surface* s);
bool texture_is_attached(GLuint tex);  // the draw FBO has it attached
// The surface at addr whose pixels are bpp bytes (others of other formats drawn there are parked).
Surface* find_surface_for(u32 addr, u32 bpp, bool depth);
// Upload what the CPU/SPUs wrote to its memory (checked once per render pass unless always).
void sync_surface_from_memory(Surface* s, bool always = false);
void compose_subsurfaces(Surface* s);       // copy in targets drawn inside its memory
void ms_before_read(const Surface* s);      // MSAA: the multisampled picture into its texture before it is read
bool bind_render_targets();
void invalidate_range(u32 addr, u32 size);
// Land the pending GPU->main memory copies in guest memory (before anything could read them).
void complete_readbacks();
bool readbacks_pending();
void count_draw();

// gl_draw.cpp
void draw_init();
bool draw_method(u32 reg, u32 arg);
extern GLuint g_bound_program;  // what glUseProgram last set on the FIFO context
bool draw_logging();  // debug: inside the frame GT6_DRAWLOG logs
extern bool g_drawlog_request;  // debug: GT6_DRAWLOG_WHEN asks for the next frame to be logged
bool draw_logging_or_next();  // debug: that frame or the one after it
// Debug (GT6_FP_PROBE): the current program writes a probe value (set by get_program); its own
// attachment is bound to 1280x720 targets while such programs draw
extern bool g_cur_prog_probe;
bool probe_attached();
}  // namespace glr
int zq_debug_split(bool after);  // debug (GT6_ZPASS_LOG): samples one draw passed (gl_renderer.cpp)
void zq_pause(bool pause);       // around the renderer's own draws, which the guest's count must not see
namespace glr {
// gl_texture.cpp
GLuint texture_bind(int unit, bool vertex_texture, int* dim_out, bool* shadow_out);
// Per unit: the part of the bound GL texture the guest texture covers (render targets can be bigger).
extern float g_tex_scale[16][4];
// Per unit: limits (min u v, max u v) of its normalized coordinates (clamping textures in bigger targets).
extern float g_tex_clamp[16][4];
void precompile_programs();  // --precompile: builds what has no usable binary on disk
void texture_invalidate(u32 addr, u32 size);
void texture_new_frame();
// Before binding render targets: build color views of depth surfaces the draw samples as color
// (units: the texture units to look at).
void textures_prepare(u32 units);
extern u64 g_depth_view_flip;
u64 mem_hash(const u8* p, size_t n);  // content hash, only compared with itself within a run

// shader translation (gl_vp.cpp / gl_fp.cpp)
struct VpInfo {
    u32 outputs_written = 0;  // bitmask of output registers
    u32 inputs_read = 0;      // bitmask of vertex attributes the program reads
};
std::string vp_to_glsl(const u32* ucode, u32 start, VpInfo* info);
struct FpKey {
    u32 addr = 0;
    u32 control = 0;     // SET_SHADER_CONTROL
    u32 tex_dims = 0;    // 2 bits per texture: 0 = 2D, 1 = cube, 2 = 3D, 3 = 1D
    u32 tex_shadow = 0;  // bit per texture: depth compare
    u32 tex_unnorm = 0;  // bit per texture: coordinates in texels (CELL_GCM_TEXTURE_UN)
    u32 sprite = 0;      // SET_POINT_SPRITE_CONTROL while drawing points (0: not point sprites)
    const char* probe = nullptr;  // debug (GT6_FP_PROBE): GLSL expression written to out0 instead
};
std::string fp_to_glsl(const u8* ucode, const FpKey& key, u32* size_out);
bool fp_is_junk(const u8* ucode, u32 size);  // a recorded program that is other data: the shader caches leave it out
std::string scalarize_regs(const std::string& src, const std::string& marker, const char* names);
// Instructions only (constants are uniforms); units_out: texture units the program samples.
u64 fp_ucode_hash(const u8* ucode, u64 seed, u32* size_out, u32* units_out = nullptr);
u32 fp_constants(const u8* ucode, float (*out)[4], u32 max);  // the inline constants, in program order
// debug counters (draw path timing, texture traffic), reported by renderer_debug_stats
extern u64 g_tex_hashed, g_tex_uploaded, g_tex_watch_ticks, g_tex_watch_calls;
void draw_debug_stats();
// debug output (gl_debug.cpp): GT6_DUMP_DIR + name; PNG files from RGBA or GL's BGRA readbacks
std::string dump_path(const std::string& name);
void write_png(const std::string& path, u32 w, u32 h, const u8* rgba, bool keep_alpha);
void write_png_bgra(const std::string& stem, u32 w, u32 h, const u8* bgra, bool alpha);

}  // namespace glr
