// Shared declarations for the Vulkan RSX back end. It follows the OpenGL back end function by function
// (gl_renderer.cpp, gl_draw.cpp, gl_texture.cpp): the GL output is the reference, and the shaders are the GLSL
// gl_vp.cpp and gl_fp.cpp generate, with the few changes Vulkan's rules need (vk_shaders.cpp).
#pragma once
#include <unordered_map>

#include "core/common.h"
#define VK_USE_PLATFORM_WIN32_KHR
#include "volk.h"
#include "rsx/gl/gl_renderer.h"  // the shader translators
#include "core/triple.h"  // (triple_slots below)

namespace vkr {

// ---- memory (vk_core.cpp) -------------------------------------------------------------------------
struct Block;
struct Alloc {
    Block* block = nullptr;
    VkDeviceSize off = 0, size = 0;
    u8* ptr = nullptr;              // host address when the memory is mapped
    VkBuffer buffer = VK_NULL_HANDLE;  // buffers: the block's one VkBuffer, used at off
};
enum MemKind {
    VMEM_IMAGE,      // device local, for images
    VMEM_VRAM_BUF,   // device local and host visible (written once by the CPU, read by the GPU)
    VMEM_UPLOAD,     // system memory, for uploads
    VMEM_READBACK,   // system memory, cached
    VMEM_KINDS
};
Alloc mem_alloc_buffer(MemKind kind, VkDeviceSize size, VkDeviceSize align);
Alloc mem_alloc_image(VkImage img);
void mem_free(const Alloc& a);  // at once: the caller knows the GPU is done with it (see defer)

// A ring of mapped buffer memory, reclaimed as submissions finish.
struct Ring {
    Alloc mem;
    u64 size = 0, head = 0, tail = 0;
    u64 marked = 0;  // head at the last mark
    struct Mark {
        u64 value, head;
    };
    std::vector<Mark> marks;
    void init(MemKind kind, u64 bytes, u64 margin);
    u64 alloc(u64 n, u64 align);  // byte offset within the buffer
    u8* at(u64 off) const { return mem.ptr + (off - mem.off); }  // (off as alloc returned it: within the buffer)
    VkBuffer buffer() const { return mem.buffer; }
    u64 base() const { return mem.off; }
};
extern Ring g_ring_stream;  // vertices, indices: device local
extern Ring g_ring_ubo;
extern u32 g_ubo_align;
extern Ring g_ring_upload;  // texels

// ---- images (vk_core.cpp) -------------------------------------------------------------------------
struct Image {
    VkImage img = VK_NULL_HANDLE;
    Alloc mem;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    VkImageAspectFlags aspect = 0;
    VkImageType type = VK_IMAGE_TYPE_2D;
    bool cube = false;
    u32 w = 0, h = 0, d = 1, mips = 1, layers = 1;
    u32 samples = 1;  // a multisampled render target (MSAA, see vk_renderer.cpp) when above 1
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_NONE;
    VkAccessFlags2 access = VK_ACCESS_2_NONE;
    std::unordered_map<u64, VkImageView> views;  // by component mapping and aspect
    // what was written since the last copy for draws that sample their own target (feedback_copy): empty when x0 >= x1
    s32 fb_x0 = 0, fb_y0 = 0, fb_x1 = 1 << 30, fb_y1 = 1 << 30;
    // the same since a depth image was last converted for reading as colour (depth_to_color)
    s32 cv_x0 = 0, cv_y0 = 0, cv_x1 = 1 << 30, cv_y1 = 1 << 30;
};
inline void rect_add(s32& ax0, s32& ay0, s32& ax1, s32& ay1, s32 x0, s32 y0, s32 x1, s32 y1) {
    if (ax0 >= ax1) {
        ax0 = x0, ay0 = y0, ax1 = x1, ay1 = y1;
        return;
    }
    ax0 = std::min(ax0, x0), ay0 = std::min(ay0, y0), ax1 = std::max(ax1, x1), ay1 = std::max(ay1, y1);
}
inline void image_written(Image* im, s32 x0, s32 y0, s32 x1, s32 y1) {
    rect_add(im->fb_x0, im->fb_y0, im->fb_x1, im->fb_y1, x0, y0, x1, y1);
    rect_add(im->cv_x0, im->cv_y0, im->cv_x1, im->cv_y1, x0, y0, x1, y1);
}
inline void image_written_all(Image* im) {
    im->fb_x0 = 0, im->fb_y0 = 0, im->fb_x1 = 1 << 30, im->fb_y1 = 1 << 30;
    im->cv_x0 = 0, im->cv_y0 = 0, im->cv_x1 = 1 << 30, im->cv_y1 = 1 << 30;
}
enum ImageUse { IMG_TEXTURE, IMG_COLOR_TARGET, IMG_DEPTH_TARGET, IMG_STORAGE };
Image* image_create(VkFormat fmt, u32 w, u32 h, u32 d, u32 mips, bool cube, ImageUse use, const char* what);
Image* image_create_1d(VkFormat fmt, u32 w, const char* what);
Image* image_create_ms(VkFormat fmt, u32 w, u32 h, u32 samples, ImageUse use, const char* what);  // a multisampled 2D target
// Called before an image is read as a texture or a copy's source (MSAA resolves there; see vk_renderer.cpp).
extern void (*g_before_image_read)(Image* im);
void image_destroy(Image* im);  // when the GPU has finished with it
// Components: VkComponentSwizzle r, g, b, a in a byte each.
constexpr u32 kIdentity = 0;
VkImageView image_view(Image* im, u32 components, VkImageAspectFlags aspect = 0);
// Moves the image to a layout for an access (ends the render pass when a barrier is needed).
void image_use(Image* im, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access);
void image_use_transfer_src(Image* im);
void image_use_transfer_dst(Image* im);
void image_use_sampled(Image* im);
// Copy between images of the same bytes per texel, one rectangle of one level and layer (both aspects if depth).
void image_copy(Image* src, u32 sx, u32 sy, Image* dst, u32 dx, u32 dy, u32 w, u32 h, u32 dst_mip = 0, u32 dst_layer = 0);

// ---- device, commands, submission (vk_core.cpp) -----------------------------------------------------
extern VkDevice g_dev;
extern VkPhysicalDevice g_phys;
extern VkQueue g_queue;
extern VkPipelineLayout g_layout;
extern VkDescriptorSet g_ubo_set;
extern bool g_ready;
extern bool g_cap_border_swizzle, g_cap_border_from_image, g_cap_border_no_format, g_cap_non_seamless, g_cap_list_restart, g_cap_bresenham, g_cap_provoking_last;
extern bool g_tee;  // GT6_RENDERER=both: OpenGL runs the game and shows it, this back end only compares (no window, no guest writes)
bool core_init();  // false: this PC cannot run the Vulkan back end
VkCommandBuffer cmd();  // the command buffer being recorded
u64 current_value();    // the timeline value the commands being recorded complete at
u64 submit(VkSemaphore wait = VK_NULL_HANDLE, VkSemaphore signal = VK_NULL_HANDLE);  // returns its value
void flush_commands();  // submit if anything is recorded
void wait_value(u64 value);
bool value_done(u64 value);
void poll_completed();
void defer(void (*fn)(void*, void*), void* a, void* b = nullptr);  // runs once the commands so far have completed
u64 submitted_value();
// Reset the state filters below: a new command buffer starts with nothing set.
extern u64 g_cmd_serial;

// ---- render targets (vk_core.cpp) -------------------------------------------------------------------
struct Targets {
    Image* color[4] = {};
    int n = 0;
    Image* depth = nullptr;  // depth/stencil
    Image* mv = nullptr;     // motion vectors (upscaling): colour attachment kMvAttachment, location 4 in the fragment programs
    bool operator==(const Targets& o) const;
    bool operator!=(const Targets& o) const { return !(*this == o); }
};
void set_targets(const Targets& t);       // takes effect at the next begin_rendering
const Targets& current_targets();
void begin_rendering();                   // starts the pass for the targets, if not running
void end_rendering();
bool in_rendering();
extern void (*g_on_render_begin)();       // occlusion counting starts with a pass
extern void (*g_on_render_end)();
extern bool g_render_internal;            // the renderer's own draws: not counted

constexpr u32 kMvAttachment = 4;
constexpr u32 kMvPipeline = 0x100;  // in PipelineKey::topo: the form with the motion vector attachment

// ---- upscaling (vk_upscale.cpp) ---------------------------------------------------------------------
bool upscale_wanted();  // the launcher asks for it and the DLL is there; decides the shaders, so it never changes in a run
bool upscale_on();      // and it has not failed
void upscale_device_ready(VkInstance inst);
void upscale_give_up();
void dlss_required_extensions(std::vector<const char*>* instance, std::vector<const char*>* device);
float upscale_render_scale();  // the 3D frame's internal scale
void upscale_jitter(float* x, float* y);  // the next frame's offset, in the target's pixels
void upscale_next_jitter();
float upscale_mip_bias();  // what texture sampling adds, as AMD's guide has it
bool upscale_dispatch(Image* color, Image* depth, Image* mv, Image* out, float jitter_x, float jitter_y, bool reset, float ms);

// ---- presentation (vk_core.cpp) ---------------------------------------------------------------------
struct SwapFrame {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    u32 index = 0, w = 0, h = 0;
    u32 format = 0;  // VkFormat
    int hdr = 0;     // 0 SDR, 1 HDR10 (PQ, BT.2020), 2 scRGB (linear, 1.0 = 80 nits)
};
float display_peak_nits();  // what Windows reports for the window's display, 0 if it doesn't say
bool display_is_hdr();      // whether Windows has that display in HDR
extern bool g_hdr_setup;    // the setup screens are running: no HDR metadata, and no shaders added to the game's disk cache
bool swap_acquire(SwapFrame* f);  // false: no window image right now (minimized, monitor off)
void swap_present(const SwapFrame& f);
bool swap_shot_due();  // GT6_TRIPLE_SHOT (vk_core.cpp), measuring only
void swap_shot_record(VkCommandBuffer c, const SwapFrame& f);
void swap_shot_write();

// ---- shaders and pipelines (vk_shaders.cpp) ----------------------------------------------------------
struct PipelineKey {
    u64 ph = 0;        // program hash
    u32 fmt[4] = {};   // colour attachment formats (0: none)
    u32 ds = 0;        // depth attachment format
    u32 topo = 0;      // 0 points, 1 lines, 2 triangles; kMvPipeline; the sample count << 12 for multisampled targets (MSAA)
    bool operator==(const PipelineKey& o) const {
        return ph == o.ph && ds == o.ds && topo == o.topo && !memcmp(fmt, o.fmt, sizeof(fmt));
    }
};
void shaders_init();
void glslang_start();  // for internal_pipeline alone, without shaders_init
// The SPIR-V of GLSL for this stage (cached on disk by the GLSL's hash).
const std::vector<u32>* glsl_to_spirv(const std::string& glsl, bool fragment, std::string* error);
std::string vk_vertex_glsl(std::string gl_src, u32 inputs_read);
std::string vk_fragment_glsl(std::string gl_src);
// A program: its Vulkan GLSL, as generated from the microcode when it was first used.
struct ProgramInfo {
    std::string vs, fs;
    u32 vp_outputs = 0, vp_inputs = 0;
    bool failed = false;
};
// Note a program's microcode for later runs, and get the pipeline for it in this form. Blocks until it
// exists; a form known from earlier runs is normally already built by the background threads.
VkPipeline pipeline_get(const PipelineKey& key, const ProgramInfo& p);
void pipeline_record(u64 ph, u32 vp_start, u32 vp_words, const u32* vp, u32 fp_size, const u8* fp, const glr::FpKey& key, u32 vp_outputs,
                     u32 vp_inputs);
VkPipeline internal_pipeline(const char* vs, const char* fs, u32 color_fmt, u32 color_count, u32 ds_fmt, u32 samples = 1);
void shaders_debug_stats();
void shader_test(const char* manifest_path);
bool precompile();  // --precompile; false: this PC cannot run Vulkan

// ---- surfaces (vk_renderer.cpp) -----------------------------------------------------------------------
struct Surface {
    u32 addr = 0, fmt = 0, w = 0, h = 0, pitch = 0;
    bool depth = false;
    bool dirty_gpu = false;
    Image* tex = nullptr;
    u64 gen = 0;
    Image* color_view = nullptr;  // depth surfaces sampled as 32-bit colour
    u32 view_w = 0, view_h = 0, conv_w = 0, conv_h = 0;
    u64 view_gen = ~0ull;
    u64 checked_epoch = 0;
    u64 composed_gen = ~0ull;
    float scale = 1.0f;         // its image holds w x h guest pixels at this internal resolution
    u64 bound = 0;  // when it was last a render target
    std::vector<u64> row_hash;  // what each row holds in guest memory (see sync_surface_from_memory)
    bool recomposed = false;    // row_hash was dropped because the SPUs recompose it, not because it is new
    std::vector<u32> shadow;    // display buffers: its memory when last looked at (see compose_rect)
};
struct State {
    u32 surface_w = 0, surface_h = 0;
    int color_targets = 0;
    u32 depth_fmt = 0;
    Surface* depth_surface = nullptr;
    float scale = 1.0f;  // internal-resolution scale of the bound targets
};
extern State g_state;
u32 reg(u32 method);
f32 regf(u32 method);
u32 surface_bpp(u32 fmt, bool depth);
VkFormat surface_format(u32 fmt, bool depth);
using glr::res_px;
// True triple screens (core/triple.cpp): 3 when the bound targets are the 3D frame held three times as wide (the
// game's view, then the left and right screens'), else 1.
inline u32 triple_slots(const Targets& t) {
    if (!::triple_true() || g_state.surface_w != 1280 || g_state.surface_h != 720) return 1;
    const Image* im = t.n ? t.color[0] : t.depth;
    return im && im->w >= 3 * res_px(g_state.scale, 1280) ? 3 : 1;
}
// scale 0: as surface_scale in vk_renderer.cpp decides (color targets)
Surface* get_surface(u32 addr, u32 fmt, bool depth, u32 w, u32 h, u32 pitch, float scale = 0);
// Image pixels, both rectangles; colour only.
void blit_image(Image* src, s32 sx0, s32 sy0, s32 sx1, s32 sy1, Image* dst, s32 dx0, s32 dy0, s32 dx1, s32 dy1, bool linear, u32 dst_mip = 0, u32 dst_layer = 0);
Surface* find_surface(u32 addr);
Surface* find_surface_at(u32 addr, u32* x, u32* y);
Surface* find_surface_for(u32 addr, u32 bpp, bool depth);
void sync_surface_from_memory(Surface* s, bool always = false);
void compose_subsurfaces(Surface* s);
bool bind_render_targets();
void invalidate_range(u32 addr, u32 size);
void complete_readbacks();
bool readback_overlaps(u32 ea, u32 size);
void count_draw();
void zq_pause(bool pause);

// ---- draws (vk_draw.cpp) ------------------------------------------------------------------------------
void draw_init();
bool draw_method(u32 reg, u32 arg);
void draw_method_run(u32 reg, const u8* be_words, u32 n);
void draw_new_commands();  // forget the state set on the previous command buffer
void draw_debug_stats();
// The renderer's own passes changed these: set them again before the next draw.
void draw_state_lost();
void tee_describe_draw(const char* name);
// All dynamic state for the renderer's own draws. Colour mask: R 1, G 2, B 4, A 8.
void draw_internal_state(u32 w, u32 h, u32 color_mask);
void draw_clear_state(u32 x, u32 y, u32 w, u32 h, u32 surface_w, u32 surface_h, u32 color_mask, bool depth, u32 stencil_mask, u32 stencil_value);
void forget_feedback(Image* src);  // the image is going away
bool draw_logging();
void draw_mv_next_frame(bool* few_matched);  // the frame's draws become the ones the next frame's motion is measured from
bool res_frame_jitter(float* ndc_x, float* ndc_y);  // (vk_renderer.cpp) the 3D frame is being upscaled: its offset in clip space

// ---- textures (vk_texture.cpp) --------------------------------------------------------------------------
struct BoundTexture {
    Image* image = nullptr;
    VkImageView view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkImageLayout layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    u32 components = kIdentity;
    VkImageAspectFlags aspect = 0;
};
// dim: what the program's sampler is (FpKey: 0 2D, 1 cube, 2 3D, 3 1D); shadow: it compares.
BoundTexture texture_bind(int unit, u32 dim, bool shadow);
BoundTexture texture_dummy(u32 dim, bool shadow);
VkSampler nearest_sampler();
extern float g_tex_scale[16][4];
extern float g_tex_clamp[16][4];
void texture_invalidate(u32 addr, u32 size);
void texture_new_frame();
void textures_prepare(u32 units);
extern u64 g_tex_hashed, g_tex_uploaded;

}  // namespace vkr
