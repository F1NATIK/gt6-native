// Vulkan device, memory, command submission, render passes and the window's swapchain.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>

#include "core/settings.h"
#include "rsx/vk/vk_renderer.h"
#include <dxgi1_6.h>

HWND rsx_window();

int autopad_live_shot();  // hle/cellPad.cpp (GT6_AUTOPAD_LIVE, measuring only)

namespace vkr {

VkDevice g_dev;
VkPhysicalDevice g_phys;
VkQueue g_queue;
VkPipelineLayout g_layout;
u32 g_ubo_align = 16;  // what the driver says uniform offsets must be a multiple of (AMD 16, NVIDIA 64)
bool g_cap_border_swizzle, g_cap_border_from_image, g_cap_border_no_format, g_cap_non_seamless, g_cap_list_restart, g_cap_bresenham, g_cap_provoking_last;
VkDescriptorSet g_ubo_set;
bool g_ready;
bool g_tee;
u64 g_cmd_serial;

static VkInstance g_inst;
static u32 g_queue_family;
static VkSurfaceKHR g_surface;
static VkPhysicalDeviceMemoryProperties g_memprops;
static VkDescriptorSetLayout g_set_layouts[2];
static VkDescriptorPool g_desc_pool;

#define CHECK(call)                                                       \
    do {                                                                  \
        VkResult r_ = (call);                                             \
        if (r_ != VK_SUCCESS) fatal("Vulkan: %s failed: %d", #call, (int)r_); \
    } while (0)

// ---- memory -----------------------------------------------------------------------------------------
// Blocks of device memory, suballocated first-fit. Buffer blocks hold one VkBuffer over the whole block.
struct Block {
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    u8* map = nullptr;
    VkDeviceSize size = 0;
    MemKind kind = VMEM_IMAGE;
    u32 type = 0;
    struct Range {
        VkDeviceSize off, size;
    };
    std::vector<Range> free;  // sorted by offset, merged
};
static std::vector<Block*> g_blocks[VMEM_KINDS];
static constexpr VkDeviceSize kBlockSize = 256ull << 20;

static u32 mem_type(u32 bits, VkMemoryPropertyFlags want) {
    for (u32 i = 0; i < g_memprops.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = g_memprops.memoryTypes[i].propertyFlags;
        // (AMD's device coherent types are for debugging and slow)
        if ((bits >> i & 1) && (f & want) == want && !(f & VK_MEMORY_PROPERTY_DEVICE_COHERENT_BIT_AMD)) return i;
    }
    return ~0u;
}

static VkMemoryPropertyFlags kind_flags(MemKind k) {
    switch (k) {
    case VMEM_IMAGE: return VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    case VMEM_VRAM_BUF: return VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    case VMEM_UPLOAD: return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    case VMEM_READBACK: return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    default: return 0;
    }
}

static Block* new_block(MemKind kind, u32 type_bits, VkDeviceSize size) {
    Block* b = new Block;
    b->kind = kind;
    b->size = size;
    if (kind != VMEM_IMAGE) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = size;
        bi.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                   VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        CHECK(vkCreateBuffer(g_dev, &bi, nullptr, &b->buffer));
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g_dev, b->buffer, &mr);
        type_bits = mr.memoryTypeBits;
    }
    b->type = mem_type(type_bits, kind_flags(kind));
    // (without resizable BAR the CPU reaches only a small window of the card's memory: system memory then)
    if (kind == VMEM_VRAM_BUF && b->type != ~0u && g_memprops.memoryHeaps[g_memprops.memoryTypes[b->type].heapIndex].size < size * 3) b->type = ~0u;
    if (kind == VMEM_VRAM_BUF && b->type == ~0u) {
        LOGW("Vulkan: no large CPU-visible card memory: these buffers go in system memory");
        b->type = mem_type(type_bits, kind_flags(VMEM_UPLOAD));
    }
    if (b->type == ~0u) fatal("Vulkan: no memory type for kind %d", (int)kind);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = size;
    ai.memoryTypeIndex = b->type;
    CHECK(vkAllocateMemory(g_dev, &ai, nullptr, &b->mem));
    if (b->buffer) {
        CHECK(vkBindBufferMemory(g_dev, b->buffer, b->mem, 0));
        CHECK(vkMapMemory(g_dev, b->mem, 0, VK_WHOLE_SIZE, 0, (void**)&b->map));
    }
    b->free.push_back({0, size});
    g_blocks[kind].push_back(b);
    LOGI("Vulkan: new %llu MB memory block (kind %d, type %u)", (unsigned long long)(size >> 20), (int)kind, b->type);
    return b;
}

static bool block_take(Block* b, VkDeviceSize size, VkDeviceSize align, Alloc* out) {
    for (size_t i = 0; i < b->free.size(); i++) {
        Block::Range r = b->free[i];
        VkDeviceSize off = (r.off + align - 1) & ~(align - 1);
        if (off + size > r.off + r.size) continue;
        VkDeviceSize before = off - r.off, after = r.off + r.size - (off + size);
        if (before && after) {
            b->free[i].size = before;
            b->free.insert(b->free.begin() + i + 1, Block::Range{off + size, after});
        } else if (before) {
            b->free[i].size = before;
        } else if (after) {
            b->free[i] = {off + size, after};
        } else {
            b->free.erase(b->free.begin() + i);
        }
        out->block = b;
        out->off = off;
        out->size = size;
        out->ptr = b->map ? b->map + off : nullptr;
        out->buffer = b->buffer;
        return true;
    }
    return false;
}

static Alloc mem_take(MemKind kind, VkDeviceSize size, VkDeviceSize align, u32 type_bits) {
    Alloc a;
    for (Block* b : g_blocks[kind])
        if ((kind != VMEM_IMAGE || (type_bits >> b->type & 1)) && block_take(b, size, align, &a)) return a;
    Block* b = new_block(kind, type_bits, std::max(size, kBlockSize));
    if (!block_take(b, size, align, &a)) fatal("Vulkan: new block too small");
    return a;
}

Alloc mem_alloc_buffer(MemKind kind, VkDeviceSize size, VkDeviceSize align) { return mem_take(kind, size, align, ~0u); }

Alloc mem_alloc_image(VkImage img) {
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(g_dev, img, &mr);
    return mem_take(VMEM_IMAGE, mr.size, mr.alignment, mr.memoryTypeBits);
}

void mem_free(const Alloc& a) {
    if (!a.block) return;
    auto& fr = a.block->free;
    auto it = std::lower_bound(fr.begin(), fr.end(), a.off, [](const Block::Range& r, VkDeviceSize o) { return r.off < o; });
    size_t i = it - fr.begin();
    fr.insert(it, Block::Range{a.off, a.size});
    if (i + 1 < fr.size() && fr[i].off + fr[i].size == fr[i + 1].off) {
        fr[i].size += fr[i + 1].size;
        fr.erase(fr.begin() + i + 1);
    }
    if (i > 0 && fr[i - 1].off + fr[i - 1].size == fr[i].off) {
        fr[i - 1].size += fr[i].size;
        fr.erase(fr.begin() + i);
    }
}

// ---- rings ------------------------------------------------------------------------------------------
Ring g_ring_stream, g_ring_ubo, g_ring_upload;
static Ring* const g_rings[] = {&g_ring_stream, &g_ring_ubo, &g_ring_upload};

void Ring::init(MemKind kind, u64 bytes, u64 margin) {
    mem = mem_alloc_buffer(kind, bytes, 256);
    size = bytes - margin;
}

u64 Ring::alloc(u64 n, u64 align) {
    if (n > size) fatal("Vulkan: ring allocation of %llu bytes", (unsigned long long)n);
    for (;;) {
        while (!marks.empty() && value_done(marks.front().value)) {
            tail = marks.front().head;
            marks.erase(marks.begin());
        }
        if (head == tail) head = tail = marked = 0;  // empty (full never gets here: see the strict tests)
        const u64 off = (head + align - 1) & ~(align - 1);
        if (tail <= head) {  // free: [head, size) and [0, tail)
            if (off + n <= size) {
                head = off + n;
                return off + mem.off;
            }
            if (n < tail) {
                head = n;
                return mem.off;
            }
        } else if (off + n < tail) {  // free: [head, tail)
            head = off + n;
            return off + mem.off;
        }
        // full: free what the GPU has finished, or wait for it
        if (marked != head) submit();
        if (marks.empty()) fatal("Vulkan: ring empty but full");
        wait_value(marks.front().value);
    }
}

// ---- submission -------------------------------------------------------------------------------------
static VkSemaphore g_timeline;
static u64 g_next_value = 1;  // what the commands being recorded complete at
static u64 g_completed;
struct Recording {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    u64 value = 0;
};
static Recording g_rec;
static bool g_rec_open;
static std::deque<Recording> g_in_flight;
static std::vector<Recording> g_rec_free;
struct Deferred {
    u64 value;
    void (*fn)(void*, void*);
    void* a;
    void* b;
};
static std::deque<Deferred> g_deferred;

u64 g_gpu_wait_us;  // diagnostics: time blocked waiting for the GPU (GT6_FLIPTRACE)
u64 current_value() { return g_next_value; }
u64 submitted_value() { return g_next_value - 1; }

void poll_completed() {
    u64 v = 0;
    vkGetSemaphoreCounterValue(g_dev, g_timeline, &v);
    if (v > g_completed) g_completed = v;
    while (!g_in_flight.empty() && g_in_flight.front().value <= g_completed) {
        Recording r = g_in_flight.front();
        g_in_flight.pop_front();
        vkResetCommandPool(g_dev, r.pool, 0);
        g_rec_free.push_back(r);
    }
    while (!g_deferred.empty() && g_deferred.front().value <= g_completed) {
        Deferred d = g_deferred.front();
        g_deferred.pop_front();
        d.fn(d.a, d.b);
    }
}

bool value_done(u64 value) {
    if (value <= g_completed) return true;
    poll_completed();
    return value <= g_completed;
}

void wait_value(u64 value) {
    if (value_done(value)) return;
    if (value >= g_next_value) fatal("Vulkan: waiting for commands not submitted");
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &g_timeline;
    wi.pValues = &value;
    const u64 w0 = host_time_us();
    CHECK(vkWaitSemaphores(g_dev, &wi, ~0ull));
    g_gpu_wait_us += host_time_us() - w0;
    poll_completed();
}

void defer(void (*fn)(void*, void*), void* a, void* b) { g_deferred.push_back({g_next_value, fn, a, b}); }

VkCommandBuffer cmd() {
    if (g_rec_open) return g_rec.cb;
    if (!g_rec_free.empty()) {
        g_rec = g_rec_free.back();
        g_rec_free.pop_back();
    } else {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = g_queue_family;
        CHECK(vkCreateCommandPool(g_dev, &pi, nullptr, &g_rec.pool));
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = g_rec.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        CHECK(vkAllocateCommandBuffers(g_dev, &ai, &g_rec.cb));
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    CHECK(vkBeginCommandBuffer(g_rec.cb, &bi));
    g_rec_open = true;
    g_cmd_serial++;
    draw_new_commands();
    return g_rec.cb;
}

u64 submit(VkSemaphore wait, VkSemaphore signal) {
    cmd();  // (a present needs a submission even with nothing recorded)
    end_rendering();
    CHECK(vkEndCommandBuffer(g_rec.cb));
    g_rec.value = g_next_value;
    VkSemaphoreSubmitInfo sig[2]{};
    sig[0].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    sig[0].semaphore = g_timeline;
    sig[0].value = g_rec.value;
    sig[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    sig[1].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO;
    sig[1].semaphore = signal;
    sig[1].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo wai{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wai.semaphore = wait;
    wai.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = g_rec.cb;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    si.signalSemaphoreInfoCount = signal ? 2 : 1;
    si.pSignalSemaphoreInfos = sig;
    si.waitSemaphoreInfoCount = wait ? 1 : 0;
    si.pWaitSemaphoreInfos = &wai;
    CHECK(vkQueueSubmit2(g_queue, 1, &si, VK_NULL_HANDLE));
    g_in_flight.push_back(g_rec);
    g_rec_open = false;
    for (Ring* r : g_rings)
        if (r->marked != r->head) {
            r->marks.push_back({g_rec.value, r->head});
            r->marked = r->head;
        }
    const u64 v = g_next_value++;
    poll_completed();
    return v;
}

void flush_commands() {
    if (g_rec_open) submit();
}

// ---- images -----------------------------------------------------------------------------------------
static VkImageAspectFlags format_aspect(VkFormat f) {
    switch (f) {
    case VK_FORMAT_D16_UNORM: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    default: return VK_IMAGE_ASPECT_COLOR_BIT;
    }
}

static bool g_next_1d;

static u32 g_next_samples = 1;  // (image_create_ms)
void (*g_before_image_read)(Image* im);
Image* image_create(VkFormat fmt, u32 w, u32 h, u32 d, u32 mips, bool cube, ImageUse use, const char* what) {
    Image* im = new Image;
    im->samples = g_next_samples;
    u32 big = std::max(std::max(w, h), d), levels = 1;
    while (big > 1) big >>= 1, levels++;
    im->fmt = fmt;
    im->aspect = format_aspect(fmt);
    im->w = w;
    im->h = h;
    im->d = d;
    im->mips = std::min(mips, levels);  // (a guest count past the 1x1 level has nothing to hold)
    im->cube = cube;
    im->layers = cube ? 6 : 1;
    im->type = g_next_1d ? VK_IMAGE_TYPE_1D : d > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
    ci.imageType = im->type;
    ci.format = fmt;
    ci.extent = {w, h, d};
    ci.mipLevels = im->mips;
    ci.arrayLayers = im->layers;
    ci.samples = (VkSampleCountFlagBits)g_next_samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (use == IMG_COLOR_TARGET) ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (use == IMG_DEPTH_TARGET) ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (use == IMG_STORAGE) ci.usage |= VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult r = vkCreateImage(g_dev, &ci, nullptr, &im->img);
    if (r != VK_SUCCESS) fatal("Vulkan: cannot create %s image %ux%ux%u format %d: %d", what, w, h, d, (int)fmt, (int)r);
    im->mem = mem_alloc_image(im->img);
    CHECK(vkBindImageMemory(g_dev, im->img, im->mem.block->mem, im->mem.off));
    return im;
}

Image* image_create_ms(VkFormat fmt, u32 w, u32 h, u32 samples, ImageUse use, const char* what) {
    g_next_samples = samples;
    Image* im = image_create(fmt, w, h, 1, 1, false, use, what);
    g_next_samples = 1;
    return im;
}

Image* image_create_1d(VkFormat fmt, u32 w, const char* what) {
    g_next_1d = true;
    Image* im = image_create(fmt, w, 1, 1, 1, false, IMG_TEXTURE, what);
    g_next_1d = false;
    return im;
}

static void image_destroy_now(void* p, void*) {
    Image* im = (Image*)p;
    for (auto& v : im->views) vkDestroyImageView(g_dev, v.second, nullptr);
    vkDestroyImage(g_dev, im->img, nullptr);
    mem_free(im->mem);
    delete im;
}

void image_destroy(Image* im) {
    if (im) defer(image_destroy_now, im);
}

VkImageView image_view(Image* im, u32 comps, VkImageAspectFlags aspect) {
    if (!aspect) aspect = im->aspect;
    const u64 key = (u64)comps | (u64)aspect << 32;
    auto it = im->views.find(key);
    if (it != im->views.end()) return it->second;
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = im->img;
    vi.viewType = im->cube ? VK_IMAGE_VIEW_TYPE_CUBE : im->type == VK_IMAGE_TYPE_3D ? VK_IMAGE_VIEW_TYPE_3D : im->type == VK_IMAGE_TYPE_1D ? VK_IMAGE_VIEW_TYPE_1D : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = im->fmt;
    vi.components.r = (VkComponentSwizzle)(comps & 0xFF);
    vi.components.g = (VkComponentSwizzle)((comps >> 8) & 0xFF);
    vi.components.b = (VkComponentSwizzle)((comps >> 16) & 0xFF);
    vi.components.a = (VkComponentSwizzle)((comps >> 24) & 0xFF);
    vi.subresourceRange = {aspect, 0, im->mips, 0, im->layers};
    VkImageView v;
    CHECK(vkCreateImageView(g_dev, &vi, nullptr, &v));
    im->views[key] = v;
    return v;
}

static VkImageMemoryBarrier2 make_barrier(Image* im, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = im->stage ? im->stage : VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
    b.srcAccessMask = im->access;
    b.dstStageMask = stage;
    b.dstAccessMask = access;
    b.oldLayout = im->layout;
    b.newLayout = layout;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im->img;
    b.subresourceRange = {im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    im->layout = layout;
    im->stage = stage;
    im->access = access;
    return b;
}

static constexpr VkAccessFlags2 kWrites = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                          VK_ACCESS_2_TRANSFER_WRITE_BIT;

void image_use(Image* im, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
    // (writes as an attachment are noted by the draws and clears themselves, with their rectangles)
    if ((access & kWrites) && layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL && layout != VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL) image_written_all(im);
    // reads after reads in one layout need nothing
    if (im->layout == layout && !(im->access & kWrites) && !(access & kWrites) && (im->stage & stage) == stage) return;
    end_rendering();
    VkImageMemoryBarrier2 b = make_barrier(im, layout, stage, access);
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd(), &di);
}

void image_use_transfer_src(Image* im) {
    if (g_before_image_read) g_before_image_read(im);
    image_use(im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
}
void image_use_transfer_dst(Image* im) {
    image_use(im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
}
void image_use_sampled(Image* im) {
    if (g_before_image_read) g_before_image_read(im);
    const bool depth = (im->aspect & VK_IMAGE_ASPECT_COLOR_BIT) == 0;
    image_use(im, depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}

void image_copy(Image* src, u32 sx, u32 sy, Image* dst, u32 dx, u32 dy, u32 w, u32 h, u32 dst_mip, u32 dst_layer) {
    image_use_transfer_src(src);
    image_use_transfer_dst(dst);
    VkImageCopy2 r{VK_STRUCTURE_TYPE_IMAGE_COPY_2};
    r.srcSubresource = {src->aspect, 0, 0, 1};
    r.srcOffset = {(s32)sx, (s32)sy, 0};
    r.dstSubresource = {dst->aspect, dst_mip, dst_layer, 1};
    r.dstOffset = {(s32)dx, (s32)dy, 0};
    r.extent = {w, h, 1};
    VkCopyImageInfo2 ci{VK_STRUCTURE_TYPE_COPY_IMAGE_INFO_2};
    ci.srcImage = src->img;
    ci.srcImageLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ci.dstImage = dst->img;
    ci.dstImageLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ci.regionCount = 1;
    ci.pRegions = &r;
    vkCmdCopyImage2(cmd(), &ci);
}

// ---- render passes ----------------------------------------------------------------------------------
bool Targets::operator==(const Targets& o) const {
    return n == o.n && depth == o.depth && mv == o.mv && !memcmp(color, o.color, sizeof(color));
}
static Targets g_targets;
static bool g_rendering;
void (*g_on_render_begin)();
void (*g_on_render_end)();
bool g_render_internal;

void set_targets(const Targets& t) {
    if (t != g_targets) end_rendering();
    g_targets = t;
}
const Targets& current_targets() { return g_targets; }
bool in_rendering() { return g_rendering; }

void begin_rendering() {
    if (g_rendering) return;
    VkCommandBuffer c = cmd();
    // Attachments in their layouts; what earlier passes and copies wrote reaches them first.
    VkImageMemoryBarrier2 bars[6];
    u32 nb = 0;
    u32 area_w = ~0u, area_h = ~0u;
    VkRenderingAttachmentInfo col[kMvAttachment + 1]{};
    for (u32 i = 0; i <= kMvAttachment; i++) col[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;  // (the ones between: no image)
    if (Image* im = g_targets.mv) {
        bars[nb++] = make_barrier(im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo& a = col[kMvAttachment];
        a.imageView = image_view(im, kIdentity);
        a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    for (int i = 0; i < g_targets.n; i++) {
        Image* im = g_targets.color[i];
        bars[nb++] = make_barrier(im, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        area_w = std::min(area_w, im->w);
        area_h = std::min(area_h, im->h);
        col[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        col[i].imageView = image_view(im, kIdentity);
        col[i].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        col[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        col[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingAttachmentInfo dep{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    if (Image* z = g_targets.depth) {
        const VkPipelineStageFlags2 st = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        bars[nb++] = make_barrier(z, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, st,
                                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        area_w = std::min(area_w, z->w);
        area_h = std::min(area_h, z->h);
        dep.imageView = image_view(z, kIdentity);
        dep.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        dep.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        dep.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    if (nb) {
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = nb;
        di.pImageMemoryBarriers = bars;
        vkCmdPipelineBarrier2(c, &di);
    }
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {area_w, area_h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = g_targets.mv ? kMvAttachment + 1 : g_targets.n;
    ri.pColorAttachments = col;
    if (g_targets.depth) {
        ri.pDepthAttachment = &dep;
        if (g_targets.depth->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ri.pStencilAttachment = &dep;
    }
    vkCmdBeginRendering(c, &ri);
    g_rendering = true;
    if (g_on_render_begin && !g_render_internal) g_on_render_begin();
}

void end_rendering() {
    if (!g_rendering) return;
    if (g_on_render_end && !g_render_internal) g_on_render_end();
    vkCmdEndRendering(g_rec.cb);
    g_rendering = false;
}

// ---- the window ---------------------------------------------------------------------------------------
static VkSwapchainKHR g_swapchain;
static std::vector<VkImage> g_swap_images;
static std::vector<VkImageView> g_swap_views;
static std::vector<VkSemaphore> g_swap_done;     // one per image: signalled by the frame's submission
static std::vector<VkSemaphore> g_swap_acquire;  // used in turn
static u32 g_swap_acquire_next;
static u32 g_swap_w, g_swap_h;
static bool g_swap_stale = true;
static bool g_hdr_instance, g_hdr_metadata;  // hdr_output, and what the driver has for it
static int g_swap_hdr;  // SwapFrame::hdr
static VkFormat g_swap_format;
static bool g_swap_display_hdr;  // what display_in_hdr said when the swapchain was made
static bool g_hdr_refused;       // the driver offered an HDR format, then wouldn't make a swapchain in it
static float g_display_peak;     // nits, from display_in_hdr

// Whether Windows has the window's display in HDR. Drivers only list formats, and need not tell a swapchain when this changes.
static bool display_in_hdr() {
    using Create = HRESULT(WINAPI*)(REFIID, void**);
    static const HMODULE dll = LoadLibraryA("dxgi.dll");
    static const Create create = dll ? (Create)(void*)GetProcAddress(dll, "CreateDXGIFactory1") : nullptr;
    static IDXGIFactory1* factory;
    if (!create) return true;
    if (!factory || !factory->IsCurrent()) {
        if (factory) factory->Release();
        factory = nullptr;
        if (FAILED(create(__uuidof(IDXGIFactory1), (void**)&factory))) return true;
    }
    const HMONITOR mon = MonitorFromWindow(rsx_window(), MONITOR_DEFAULTTONEAREST);
    g_display_peak = 0;
    bool hdr = true;  // (a display DXGI doesn't know: the driver's list decides)
    IDXGIAdapter1* a;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) == S_OK; i++) {
        IDXGIOutput* o;
        for (UINT j = 0; a->EnumOutputs(j, &o) == S_OK; j++) {
            IDXGIOutput6* o6;
            DXGI_OUTPUT_DESC1 d;
            if (SUCCEEDED(o->QueryInterface(__uuidof(IDXGIOutput6), (void**)&o6))) {
                if (SUCCEEDED(o6->GetDesc1(&d)) && d.Monitor == mon) {
                    hdr = d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
                    g_display_peak = d.MaxLuminance;
                }
                o6->Release();
            }
            o->Release();
        }
        a->Release();
    }
    return hdr;
}

static void destroy_swap_views() {
    for (VkImageView v : g_swap_views) vkDestroyImageView(g_dev, v, nullptr);
    g_swap_views.clear();
    g_swap_images.clear();
}

bool g_hdr_setup;
bool display_is_hdr() { return display_in_hdr(); }
float display_peak_nits() {
    display_in_hdr();
    return g_display_peak;
}

static bool make_swapchain() {
    flush_commands();
    vkDeviceWaitIdle(g_dev);
    poll_completed();
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(g_phys, g_surface, &caps) != VK_SUCCESS) return false;
    RECT rc;
    GetClientRect(rsx_window(), &rc);
    VkExtent2D ext{(u32)rc.right, (u32)rc.bottom};
    if (caps.currentExtent.width != ~0u) ext = caps.currentExtent;
    if (!ext.width || !ext.height) return false;  // minimized
    u32 nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &nf, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(nf);
    vkGetPhysicalDeviceSurfaceFormatsKHR(g_phys, g_surface, &nf, fmts.data());
    VkSurfaceFormatKHR sf = fmts.empty() ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR} : fmts[0];
    for (auto& f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM) sf = f;
    // HDR when Windows offers it. Otherwise today's format, in plain sRGB: the extension can add other colour spaces to the list.
    int hdr = 0;
    if (g_hdr_instance) {
        for (auto& f : fmts)
            if (f.format == VK_FORMAT_B8G8R8A8_UNORM && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) sf = f;
        g_swap_display_hdr = display_in_hdr();
        if (g_swap_display_hdr && !g_hdr_refused)
            for (auto& f : fmts)
                if (hdr != 1 && f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && (f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32)) sf = f, hdr = 1;
        if (!hdr && g_swap_display_hdr && !g_hdr_refused)
            for (auto& f : fmts)
                if (f.colorSpace == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT && f.format == VK_FORMAT_R16G16B16A16_SFLOAT) sf = f, hdr = 2;
        if (hdr) LOGI("Vulkan: HDR output, %s, game white %d nits, peak %d nits", hdr == 1 ? "HDR10" : "scRGB", g_settings.hdr_paper_white, g_settings.hdr_peak);
        else LOGW("Vulkan: HDR output is on but %s: running as normal", g_swap_display_hdr ? "this display offers no HDR format" : "HDR is off in Windows for this display");
    }
    u32 nm = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &nm, nullptr);
    std::vector<VkPresentModeKHR> modes(nm);
    vkGetPhysicalDeviceSurfacePresentModesKHR(g_phys, g_surface, &nm, modes.data());
    VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR;
    // vsync off unless the launcher asks, as with OpenGL: presenting must not hold up the FIFO thread
    if (!g_settings.vsync)
        for (VkPresentModeKHR m : modes)
            if (m == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = m;
    VkSwapchainCreateInfoKHR ci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    ci.surface = g_surface;
    ci.minImageCount = std::max(caps.minImageCount, 3u);
    if (caps.maxImageCount) ci.minImageCount = std::min(ci.minImageCount, caps.maxImageCount);
    ci.imageFormat = sf.format;
    ci.imageColorSpace = sf.colorSpace;
    ci.imageExtent = ext;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    if (getenv("GT6_TRIPLE_SHOT") && (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) ci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;  // (swap_shot_*)
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = g_swapchain;
    VkSwapchainKHR sc;
    VkResult r = vkCreateSwapchainKHR(g_dev, &ci, nullptr, &sc);
    if (g_swapchain) vkDestroySwapchainKHR(g_dev, g_swapchain, nullptr);
    g_swapchain = VK_NULL_HANDLE;
    destroy_swap_views();
    if (r != VK_SUCCESS) {
        if (hdr) {  // the next try is plain
            g_hdr_refused = true;
            LOGW("Vulkan: no swapchain in the HDR format: %d", (int)r);
        }
        static int logged;
        if (logged++ < 5) LOGW("Vulkan: cannot create the window's swapchain: %d (monitor asleep?)", (int)r);
        return false;
    }
    g_swapchain = sc;
    g_swap_hdr = hdr;
    g_swap_format = sf.format;
    if (hdr && g_hdr_metadata && !g_hdr_setup) {
        VkHdrMetadataEXT md{VK_STRUCTURE_TYPE_HDR_METADATA_EXT};
        md.displayPrimaryRed = {0.708f, 0.292f};
        md.displayPrimaryGreen = {0.170f, 0.797f};
        md.displayPrimaryBlue = {0.131f, 0.046f};
        md.whitePoint = {0.3127f, 0.3290f};
        md.maxLuminance = md.maxContentLightLevel = (float)g_settings.hdr_peak;
        md.minLuminance = 0.0f;
        md.maxFrameAverageLightLevel = (float)g_settings.hdr_paper_white;
        vkSetHdrMetadataEXT(g_dev, 1, &g_swapchain, &md);
    }
    u32 n = 0;
    vkGetSwapchainImagesKHR(g_dev, sc, &n, nullptr);
    g_swap_images.resize(n);
    vkGetSwapchainImagesKHR(g_dev, sc, &n, g_swap_images.data());
    g_swap_w = ext.width;
    g_swap_h = ext.height;
    g_swap_views.resize(n);
    for (u32 i = 0; i < n; i++) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = g_swap_images[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = sf.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        CHECK(vkCreateImageView(g_dev, &vi, nullptr, &g_swap_views[i]));
    }
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    while (g_swap_done.size() < n) {
        VkSemaphore s;
        CHECK(vkCreateSemaphore(g_dev, &si, nullptr, &s));
        g_swap_done.push_back(s);
    }
    while (g_swap_acquire.size() < n + 1) {
        VkSemaphore s;
        CHECK(vkCreateSemaphore(g_dev, &si, nullptr, &s));
        g_swap_acquire.push_back(s);
    }
    g_swap_stale = false;
    LOGI("Vulkan: swapchain %ux%u, %u images, format %d, present mode %d", ext.width, ext.height, n, (int)sf.format, (int)mode);
    return true;
}

static VkSemaphore g_acquired_sem;

bool swap_acquire(SwapFrame* f) {
    if (g_tee) return false;
    RECT rc;
    GetClientRect(rsx_window(), &rc);
    if (g_swapchain && ((u32)rc.right != g_swap_w || (u32)rc.bottom != g_swap_h)) g_swap_stale = true;
    if (g_hdr_instance && g_swapchain) {  // HDR switched in Windows, or the window on another display
        static u64 last_look;
        if (host_time_us() - last_look > 1000000) {
            last_look = host_time_us();
            if (display_in_hdr() != g_swap_display_hdr) {
                g_swap_stale = true;
                g_hdr_refused = false;
            }
        }
    }
    if (g_swap_stale || !g_swapchain) {
        static u64 last_try;
        // (a sleeping monitor refuses swapchains: not on every frame)
        if (!g_swapchain && last_try && host_time_us() - last_try < 2000000) return false;
        last_try = host_time_us();
        if (!make_swapchain()) return false;
    }
    g_acquired_sem = g_swap_acquire[g_swap_acquire_next];
    u32 idx = 0;
    VkResult r = vkAcquireNextImageKHR(g_dev, g_swapchain, ~0ull, g_acquired_sem, VK_NULL_HANDLE, &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        g_swap_stale = true;
        return false;
    }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        g_swap_stale = true;
        return false;
    }
    g_swap_acquire_next = (g_swap_acquire_next + 1) % (u32)g_swap_acquire.size();
    f->image = g_swap_images[idx];
    f->view = g_swap_views[idx];
    f->index = idx;
    f->w = g_swap_w;
    f->h = g_swap_h;
    f->format = (u32)g_swap_format;
    f->hdr = g_swap_hdr;
    return true;
}

void swap_present(const SwapFrame& f) {
    VkSemaphore done = g_swap_done[f.index];
    submit(g_acquired_sem, done);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &g_swapchain;
    pi.pImageIndices = &f.index;
    VkResult r = vkQueuePresentKHR(g_queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) g_swap_stale = true;
    else if (r != VK_SUCCESS) {
        static int logged;
        if (logged++ < 5) LOGW("Vulkan: present failed: %d", (int)r);
        g_swap_stale = true;
    }
}

// ---- GT6_TRIPLE_SHOT=<s>,<s>,... (measuring only): the whole window's picture as it is presented, at those seconds
// after the first present, into the run directory as triple_shot_<s>.bmp (the frame waits for the GPU: a hitch)
static std::vector<int> g_shot_at;
static size_t g_shot_next;
static u64 g_shot_t0;
static int g_shot_s = -1;
static VkBuffer g_shot_buf;
static VkDeviceMemory g_shot_mem;
static VkDeviceSize g_shot_size;
static u32 g_shot_w, g_shot_h;
// GT6_AUTOPAD_LIVE's "shot" (hle/cellPad.cpp, measuring only): the next presented frame, as triple_shot_<100000 + n>.bmp
static int g_live_n;
bool swap_shot_due() {
    static const char* e = getenv("GT6_TRIPLE_SHOT");
    if (!e) return false;
    if (!g_live_n) g_live_n = autopad_live_shot();
    if (g_live_n) return true;
    if (!g_shot_t0) {
        g_shot_t0 = host_time_us();
        for (const char* p = e; *p;) {
            g_shot_at.push_back(atoi(p));
            while (*p && *p != ',') p++;
            if (*p) p++;
        }
        std::sort(g_shot_at.begin(), g_shot_at.end());
    }
    return g_shot_next < g_shot_at.size() && host_time_us() - g_shot_t0 >= (u64)g_shot_at[g_shot_next] * 1000000ull;
}
// Recorded into the frame's command buffer while the window image is in TRANSFER_SRC_OPTIMAL.
void swap_shot_record(VkCommandBuffer c, const SwapFrame& f) {
    const VkDeviceSize need = (VkDeviceSize)f.w * f.h * 4;
    if (need > g_shot_size) {
        if (g_shot_buf) vkDestroyBuffer(g_dev, g_shot_buf, nullptr), vkFreeMemory(g_dev, g_shot_mem, nullptr);
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = need;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        CHECK(vkCreateBuffer(g_dev, &bi, nullptr, &g_shot_buf));
        VkMemoryRequirements mr;
        vkGetBufferMemoryRequirements(g_dev, g_shot_buf, &mr);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, kind_flags(VMEM_READBACK));
        if (ai.memoryTypeIndex == ~0u) ai.memoryTypeIndex = mem_type(mr.memoryTypeBits, kind_flags(VMEM_UPLOAD));
        CHECK(vkAllocateMemory(g_dev, &ai, nullptr, &g_shot_mem));
        CHECK(vkBindBufferMemory(g_dev, g_shot_buf, g_shot_mem, 0));
        g_shot_size = need;
    }
    VkBufferImageCopy r{};
    r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    r.imageExtent = {f.w, f.h, 1};
    vkCmdCopyImageToBuffer(c, f.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shot_buf, 1, &r);
    g_shot_w = f.w;
    g_shot_h = f.h;
    if (g_live_n) g_shot_s = 100000 + g_live_n, g_live_n = 0;
    else g_shot_s = g_shot_at[g_shot_next++];
}
// After the frame was presented: wait for it and write the file.
void swap_shot_write() {
    if (g_shot_s < 0) return;
    const int s = g_shot_s;
    g_shot_s = -1;
    vkDeviceWaitIdle(g_dev);
    u8* p = nullptr;
    if (vkMapMemory(g_dev, g_shot_mem, 0, VK_WHOLE_SIZE, 0, (void**)&p) != VK_SUCCESS) return;
    VkMappedMemoryRange mr{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    mr.memory = g_shot_mem;
    mr.size = VK_WHOLE_SIZE;
    vkInvalidateMappedMemoryRanges(g_dev, 1, &mr);
    char name[64];
    snprintf(name, sizeof(name), "triple_shot_%d.bmp", s);
    if (FILE* fp = fopen(name, "wb")) {
        const u32 bytes = g_shot_w * g_shot_h * 4;
        u8 h[54] = {'B', 'M'};
        auto put = [&](int at, u32 v) { memcpy(h + at, &v, 4); };
        put(2, 54 + bytes);
        put(10, 54);
        put(14, 40);
        put(18, g_shot_w);
        put(22, (u32)-(s32)g_shot_h);  // (top-down rows)
        h[26] = 1;
        h[28] = 32;
        put(34, bytes);
        fwrite(h, 1, 54, fp);
        fwrite(p, 1, bytes, fp);  // (B8G8R8A8, as a 32-bit BMP stores it)
        fclose(fp);
        LOGI("triple shot: %s (%ux%u)", name, g_shot_w, g_shot_h);
    }
    vkUnmapMemory(g_dev, g_shot_mem);
}

// ---- start up -----------------------------------------------------------------------------------------
static bool has_ext(const std::vector<VkExtensionProperties>& ex, const char* name) {
    for (auto& e : ex)
        if (!strcmp(e.extensionName, name)) return true;
    return false;
}

bool core_init() {
    if (volkInitialize() != VK_SUCCESS) {
        LOGW("Vulkan: no vulkan-1.dll");
        return false;
    }
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "GT6 native";
    ai.apiVersion = VK_API_VERSION_1_3;
    const char* inst_ext[3] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = 2;
    if (g_settings.hdr_output) {  // (asked for only with the option on)
        u32 ne = 0;
        vkEnumerateInstanceExtensionProperties(nullptr, &ne, nullptr);
        std::vector<VkExtensionProperties> ie(ne);
        vkEnumerateInstanceExtensionProperties(nullptr, &ne, ie.data());
        g_hdr_instance = has_ext(ie, "VK_EXT_swapchain_colorspace");
        if (g_hdr_instance) inst_ext[ici.enabledExtensionCount++] = "VK_EXT_swapchain_colorspace";
        else LOGW("Vulkan: HDR output is on but the driver lacks VK_EXT_swapchain_colorspace: running as normal");
    }
    ici.ppEnabledExtensionNames = inst_ext;
    if (vkCreateInstance(&ici, nullptr, &g_inst) != VK_SUCCESS) {
        LOGW("Vulkan: no instance");
        return false;
    }
    volkLoadInstanceOnly(g_inst);

    // the launcher's choice of adapter, else the first discrete one
    u32 n = 0;
    vkEnumeratePhysicalDevices(g_inst, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(g_inst, &n, pds.data());
    for (VkPhysicalDevice p : pds) {
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(p, &pr);
        LOGI("Vulkan: adapter %s (type %d, API %u.%u.%u)", pr.deviceName, (int)pr.deviceType, VK_VERSION_MAJOR(pr.apiVersion),
             VK_VERSION_MINOR(pr.apiVersion), VK_VERSION_PATCH(pr.apiVersion));
        if (!g_settings.gpu.empty() && strstr(pr.deviceName, g_settings.gpu.c_str())) {
            g_phys = p;
            break;
        }
        if (!g_phys && pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) g_phys = p;
    }
    if (!g_phys && !pds.empty()) g_phys = pds[0];
    if (!g_phys) {
        LOGW("Vulkan: no adapter");
        return false;
    }
    vkGetPhysicalDeviceMemoryProperties(g_phys, &g_memprops);

    VkWin32SurfaceCreateInfoKHR wsi{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    wsi.hinstance = GetModuleHandleW(nullptr);
    if (!g_tee) wsi.hwnd = rsx_window();
    if (!g_tee && vkCreateWin32SurfaceKHR(g_inst, &wsi, nullptr, &g_surface) != VK_SUCCESS) {
        LOGW("Vulkan: no window surface");
        return false;
    }
    u32 qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qf(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(g_phys, &qn, qf.data());
    g_queue_family = ~0u;
    for (u32 i = 0; i < qn; i++) {
        VkBool32 pres = g_tee ? VK_TRUE : VK_FALSE;
        if (!g_tee) vkGetPhysicalDeviceSurfaceSupportKHR(g_phys, i, g_surface, &pres);
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && pres) {
            g_queue_family = i;
            break;
        }
    }
    if (g_queue_family == ~0u) {
        LOGW("Vulkan: no graphics queue that can present");
        return false;
    }

    u32 ec = 0;
    vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &ec, nullptr);
    std::vector<VkExtensionProperties> ex(ec);
    vkEnumerateDeviceExtensionProperties(g_phys, nullptr, &ec, ex.data());
    // Everything here keeps the output exact: without one of these this PC stays on OpenGL.
    const char* need[] = {"VK_KHR_swapchain",
                          "VK_KHR_push_descriptor",
                          "VK_EXT_extended_dynamic_state3",   // blend and depth clamp state without pipeline permutations
                          "VK_EXT_custom_border_color",       // SET_TEXTURE_BORDER_COLOR
                          "VK_EXT_border_color_swizzle",      // and the component remap applied to it, as in GL
                          "VK_EXT_non_seamless_cube_map",     // cubes without stored borders do not filter across faces
                          "VK_KHR_line_rasterization",        // pixel-exact lines
                          "VK_EXT_primitive_topology_list_restart",
                          "VK_EXT_provoking_vertex"};            // GL's last-vertex convention
    for (const char* e : need)
        if (!has_ext(ex, e)) {
            LOGW("Vulkan: the driver lacks %s", e);
            return false;
        }

    VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT e3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT cb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT cs{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT};
    VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT ns{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT};
    VkPhysicalDeviceLineRasterizationFeaturesKHR lr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR};
    VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT tr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT};
    f2.pNext = &v12;
    v12.pNext = &v13;
    v13.pNext = &e3;
    e3.pNext = &cb;
    cb.pNext = &cs;
    cs.pNext = &ns;
    ns.pNext = &lr;
    lr.pNext = &tr;
    VkPhysicalDeviceProvokingVertexFeaturesEXT pvf{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    tr.pNext = &pvf;
    vkGetPhysicalDeviceFeatures2(g_phys, &f2);
    bool ok = true;
    const auto need_feature = [&](VkBool32 have, const char* name) {
        if (have) return;
        LOGW("Vulkan: the driver lacks %s", name);
        ok = false;
    };
#define NEED_FEATURE(x) need_feature(x, #x)
    NEED_FEATURE(f2.features.depthClamp);
    NEED_FEATURE(f2.features.samplerAnisotropy);
    NEED_FEATURE(f2.features.textureCompressionBC);
    NEED_FEATURE(f2.features.occlusionQueryPrecise);
    NEED_FEATURE(f2.features.independentBlend);
    NEED_FEATURE(f2.features.largePoints);
    NEED_FEATURE(v12.timelineSemaphore);
    NEED_FEATURE(v12.hostQueryReset);
    NEED_FEATURE(v12.samplerMirrorClampToEdge);
    NEED_FEATURE(v13.dynamicRendering);
    NEED_FEATURE(v13.synchronization2);
    NEED_FEATURE(e3.extendedDynamicState3DepthClampEnable);
    NEED_FEATURE(e3.extendedDynamicState3ColorBlendEnable);
    NEED_FEATURE(e3.extendedDynamicState3ColorBlendEquation);
    NEED_FEATURE(e3.extendedDynamicState3ColorWriteMask);
    NEED_FEATURE(cb.customBorderColors);
#undef NEED_FEATURE
    if (!ok) return false;
    // These have a way round (other makers' drivers don't all offer them; AMD's has every one).
    g_cap_border_swizzle = cs.borderColorSwizzle;
    g_cap_border_from_image = cs.borderColorSwizzleFromImage;
    g_cap_border_no_format = cb.customBorderColorWithoutFormat;
    g_cap_non_seamless = ns.nonSeamlessCubeMap;
    g_cap_list_restart = tr.primitiveTopologyListRestart;
    g_cap_bresenham = lr.bresenhamLines;
    g_cap_provoking_last = pvf.provokingVertexLast;
    LOGI("Vulkan: border swizzle %d (from image %d), border without format %d, non-seamless cubes %d, list restart %d, exact lines %d, last-vertex order %d", g_cap_border_swizzle,
         g_cap_border_from_image, g_cap_border_no_format, g_cap_non_seamless, g_cap_list_restart, g_cap_bresenham, g_cap_provoking_last);
    // enable exactly what is used
    VkPhysicalDeviceFeatures2 ef{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    ef.features.depthClamp = ef.features.samplerAnisotropy = ef.features.textureCompressionBC = ef.features.occlusionQueryPrecise = VK_TRUE;
    ef.features.independentBlend = ef.features.largePoints = VK_TRUE;
    ef.features.shaderClipDistance = f2.features.shaderClipDistance;  // triple screens: each view kept in its third (core/triple.cpp)
    VkPhysicalDeviceVulkan12Features e12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    e12.timelineSemaphore = e12.hostQueryReset = e12.samplerMirrorClampToEdge = VK_TRUE;
    VkPhysicalDeviceVulkan13Features e13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    e13.dynamicRendering = e13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT ee3{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    ee3.extendedDynamicState3DepthClampEnable = ee3.extendedDynamicState3ColorBlendEnable = VK_TRUE;
    ee3.extendedDynamicState3ColorBlendEquation = ee3.extendedDynamicState3ColorWriteMask = VK_TRUE;
    VkPhysicalDeviceCustomBorderColorFeaturesEXT ecb{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    ecb.customBorderColors = VK_TRUE;
    ecb.customBorderColorWithoutFormat = cb.customBorderColorWithoutFormat;
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT ecs{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT};
    ecs.borderColorSwizzle = cs.borderColorSwizzle;
    ecs.borderColorSwizzleFromImage = cs.borderColorSwizzleFromImage;
    VkPhysicalDeviceNonSeamlessCubeMapFeaturesEXT ens{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_NON_SEAMLESS_CUBE_MAP_FEATURES_EXT};
    ens.nonSeamlessCubeMap = ns.nonSeamlessCubeMap;
    VkPhysicalDeviceLineRasterizationFeaturesKHR elr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_KHR};
    elr.bresenhamLines = lr.bresenhamLines;
    VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT etr{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT};
    etr.primitiveTopologyListRestart = tr.primitiveTopologyListRestart;
    ef.pNext = &e12;
    e12.pNext = &e13;
    e13.pNext = &ee3;
    ee3.pNext = &ecb;
    ecb.pNext = &ecs;
    ecs.pNext = &ens;
    ens.pNext = &elr;
    elr.pNext = &etr;
    VkPhysicalDeviceProvokingVertexFeaturesEXT epv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    epv.provokingVertexLast = pvf.provokingVertexLast;
    etr.pNext = &epv;

    // The upscaler's shaders use what the driver has: everything it offers in these, as AMD's sample does, but the
    // features that only slow things down.
    std::vector<const char*> exts(need, need + sizeof(need) / sizeof(need[0]));
    VkPhysicalDeviceVulkan11Features q11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES};
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR coop{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    VkPhysicalDeviceShaderFloat8FeaturesEXT fl8{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR};
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR bary{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
    VkPhysicalDeviceBufferDeviceAddressFeaturesEXT bda_ext{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_EXT};
    bool bda_ext_on = false;
    if (upscale_wanted()) {
        VkBaseOutStructure* chain = nullptr;
        const auto opt = [&](const char* name, void* feat) {
            if (!has_ext(ex, name)) return false;
            exts.push_back(name);
            if (feat) {
                ((VkBaseOutStructure*)feat)->pNext = chain;
                chain = (VkBaseOutStructure*)feat;
            }
            return true;
        };
        if (g_settings.upscaler == 2) {
            std::vector<const char*> asked;
            dlss_required_extensions(nullptr, &asked);
            for (const char* e : asked)
                if (std::none_of(exts.begin(), exts.end(), [&](const char* s) { return !strcmp(s, e); })) {
                    // (NVIDIA's library asks for this extension, which may not be on along with Vulkan 1.2's own feature of the same name)
                    const bool bda = !strcmp(e, "VK_EXT_buffer_device_address");
                    if (opt(e, bda ? (void*)&bda_ext : nullptr) && bda) bda_ext_on = true;
                }
        } else {
            opt("VK_KHR_cooperative_matrix", &coop);
            opt("VK_EXT_shader_float8", &fl8);
            opt("VK_KHR_compute_shader_derivatives", &csd);
            opt("VK_KHR_fragment_shader_barycentric", &bary);
        }
        VkPhysicalDeviceFeatures2 q{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        q.pNext = &q11;
        q11.pNext = chain;
        vkGetPhysicalDeviceFeatures2(g_phys, &q);
        if (g_settings.upscaler == 1) {
            ef.features = f2.features;
            ef.features.robustBufferAccess = VK_FALSE;
            void* const n12 = e12.pNext;
            e12 = v12;
            e12.pNext = n12;
            e12.bufferDeviceAddressCaptureReplay = VK_FALSE;
            void* const n13 = e13.pNext;
            e13 = v13;
            e13.pNext = n13;
            e13.robustImageAccess = VK_FALSE;
            q11.pNext = ef.pNext;
            ef.pNext = &q11;
            coop.cooperativeMatrixRobustBufferAccess = VK_FALSE;
        } else if (bda_ext_on) {  // (DLSS brings its own compiled code: only what its library asks for)
            bda_ext.bufferDeviceAddress = VK_TRUE;
            bda_ext.bufferDeviceAddressCaptureReplay = bda_ext.bufferDeviceAddressMultiDevice = VK_FALSE;
        } else {
            e12.bufferDeviceAddress = v12.bufferDeviceAddress;
        }
        epv.pNext = chain;
    }

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = g_queue_family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pNext = &ef;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    std::vector<const char*> dev_ext = exts;  // (with the upscaler's, when it is on)
    g_hdr_metadata = g_hdr_instance && has_ext(ex, "VK_EXT_hdr_metadata");
    if (g_hdr_metadata) dev_ext.push_back("VK_EXT_hdr_metadata");
    di.enabledExtensionCount = (u32)dev_ext.size();
    di.ppEnabledExtensionNames = dev_ext.data();
    VkResult r = vkCreateDevice(g_phys, &di, nullptr, &g_dev);
    if (r != VK_SUCCESS && upscale_wanted()) {
        // Better Vulkan without the upscaler than falling back to OpenGL without saying why.
        LOGW("upscaler: cannot create the device with its extensions (%d): Vulkan without it", (int)r);
        upscale_give_up();
        epv.pNext = nullptr;
        dev_ext.assign(need, need + sizeof(need) / sizeof(need[0]));
        if (g_hdr_metadata) dev_ext.push_back("VK_EXT_hdr_metadata");
        di.enabledExtensionCount = (u32)dev_ext.size();
        di.ppEnabledExtensionNames = dev_ext.data();
        r = vkCreateDevice(g_phys, &di, nullptr, &g_dev);
    }    if (r != VK_SUCCESS) {
        LOGW("Vulkan: cannot create the device: %d", (int)r);
        return false;
    }
    volkLoadDevice(g_dev);
    vkGetDeviceQueue(g_dev, g_queue_family, 0, &g_queue);

    VkSemaphoreTypeCreateInfo sti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    sti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    si.pNext = &sti;
    CHECK(vkCreateSemaphore(g_dev, &si, nullptr, &g_timeline));

    {
        VkPhysicalDeviceProperties limits;
        vkGetPhysicalDeviceProperties(g_phys, &limits);
        g_ubo_align = (u32)std::max<VkDeviceSize>(limits.limits.minUniformBufferOffsetAlignment, 16);
    }
    // the streaming rings
    static const u64 kUboMargin = 16384;  // the largest block a dynamic offset can read past its data
    g_ring_stream.init(VMEM_VRAM_BUF, 512ull << 20, 0);
    g_ring_ubo.init(VMEM_VRAM_BUF, (upscale_wanted() ? 384ull : 128ull) << 20, kUboMargin);  // (upscaling: last frame's constants, for every draw)
    g_ring_upload.init(VMEM_UPLOAD, 512ull << 20, 0);

    // One layout for every pipeline. Set 0: the uniform blocks as dynamic offsets into their ring. Set 1 (push
    // descriptors): the 16 texture units.
    VkDescriptorSetLayoutBinding ub[6]{};
    for (u32 i = 0; i < 6; i++) {
        ub[i].binding = i;
        ub[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        ub[i].descriptorCount = 1;
        ub[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 6;
    li.pBindings = ub;
    CHECK(vkCreateDescriptorSetLayout(g_dev, &li, nullptr, &g_set_layouts[0]));
    VkDescriptorSetLayoutBinding tb[16]{};
    for (u32 i = 0; i < 16; i++) {
        tb[i].binding = i;
        tb[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        tb[i].descriptorCount = 1;
        tb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = 16;
    li.pBindings = tb;
    CHECK(vkCreateDescriptorSetLayout(g_dev, &li, nullptr, &g_set_layouts[1]));
    VkPushConstantRange pc{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 2;
    pli.pSetLayouts = g_set_layouts;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pc;
    CHECK(vkCreatePipelineLayout(g_dev, &pli, nullptr, &g_layout));
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 6};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 1;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    CHECK(vkCreateDescriptorPool(g_dev, &dpi, nullptr, &g_desc_pool));
    VkDescriptorSetAllocateInfo dsi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsi.descriptorPool = g_desc_pool;
    dsi.descriptorSetCount = 1;
    dsi.pSetLayouts = &g_set_layouts[0];
    CHECK(vkAllocateDescriptorSets(g_dev, &dsi, &g_ubo_set));
    // bindings 0-5: VPConst, VPState, FPState, TexScale, FPConst, VPPrev; the offsets are relative to the ring's start
    static const VkDeviceSize ranges[6] = {468 * 16, 80, 48, 512, kUboMargin, 468 * 16};
    VkDescriptorBufferInfo infos[6];
    VkWriteDescriptorSet wr[6]{};
    for (u32 i = 0; i < 6; i++) {
        infos[i] = {g_ring_ubo.buffer(), g_ring_ubo.base(), ranges[i]};
        wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[i].dstSet = g_ubo_set;
        wr[i].dstBinding = i;
        wr[i].descriptorCount = 1;
        wr[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        wr[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(g_dev, 6, wr, 0, nullptr);

    VkPhysicalDeviceProperties pr;
    vkGetPhysicalDeviceProperties(g_phys, &pr);
    LOGI("Vulkan: using %s, driver %08x, API %u.%u.%u", pr.deviceName, pr.driverVersion, VK_VERSION_MAJOR(pr.apiVersion),
         VK_VERSION_MINOR(pr.apiVersion), VK_VERSION_PATCH(pr.apiVersion));
    upscale_device_ready(g_inst);
    return true;
}

}  // namespace vkr
