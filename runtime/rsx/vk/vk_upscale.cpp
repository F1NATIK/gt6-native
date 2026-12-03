// The upscalers on the Vulkan back end. AMD FSR 4 is here (DLSS in vk_dlss.cpp), through AMD's signed DLLs (amd_fidelityfx_loader_vk.dll and
// amd_fidelityfx_upscaler_vk.dll, next to GT6.exe). This file only talks to the DLLs; what goes in comes from
// vk_renderer.cpp (res_snapshot), the jitter and the motion vectors from vk_draw.cpp and vk_shaders.cpp.
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <string>

#include "core/settings.h"
#include "rsx/vk/vk_renderer.h"
#include "ffx/ffx_upscale.h"
#include "ffx/vk/ffx_api_vk.h"

namespace vkr {

static PfnFfxCreateContext g_create;
static PfnFfxDestroyContext g_destroy;
static PfnFfxQuery g_query;
static PfnFfxDispatch g_dispatch;
static ffxContext g_ctx;
static u32 g_rw, g_rh, g_dw, g_dh;
static bool g_failed;
static s32 g_phase, g_phases = 1;
static float g_jx, g_jy;

bool dlss_init(VkInstance inst);
bool dlss_dispatch(VkCommandBuffer c, Image* color, Image* depth, Image* mv, Image* out, float jx, float jy, bool reset, float ms, bool* failed);

bool upscale_wanted() {
    static const bool wanted = [] {
        if (g_settings.upscaler != 1 && g_settings.upscaler != 2) return false;
        if (g_settings.res_scale <= 1.0f) {
            LOGW("upscaler: needs an internal resolution above 720p: off");
            return false;
        }
        if (g_settings.upscaler == 2) {
            char path[MAX_PATH];
            GetModuleFileNameA(nullptr, path, MAX_PATH);
            std::string dll = path;
            dll = dll.substr(0, dll.find_last_of('\\') + 1) + "nvngx_dlss.dll";
            if (GetFileAttributesA(dll.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
            LOGW("upscaler: nvngx_dlss.dll not found next to GT6.exe: off");
            return false;
        }
        HMODULE dll = LoadLibraryA("amd_fidelityfx_loader_vk.dll");
        if (!dll) {
            LOGW("upscaler: amd_fidelityfx_loader_vk.dll not found next to GT6.exe: off");
            return false;
        }
        g_create = (PfnFfxCreateContext)GetProcAddress(dll, "ffxCreateContext");
        g_destroy = (PfnFfxDestroyContext)GetProcAddress(dll, "ffxDestroyContext");
        g_query = (PfnFfxQuery)GetProcAddress(dll, "ffxQuery");
        g_dispatch = (PfnFfxDispatch)GetProcAddress(dll, "ffxDispatch");
        return g_create && g_destroy && g_query && g_dispatch;
    }();
    return wanted;
}

bool upscale_on() { return upscale_wanted() && !g_failed; }

void upscale_give_up() { g_failed = true; }

// The device is there: DLSS can tell now whether it can run (FSR does when it first runs).
void upscale_device_ready(VkInstance inst) {
    if (upscale_on() && g_settings.upscaler == 2 && !dlss_init(inst)) g_failed = true;
}

float upscale_render_scale() {
    static const float ratios[5] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
    const int q = g_settings.fsr_quality;
    return g_settings.res_scale / ratios[q >= 0 && q < 5 ? q : 0];
}

float upscale_mip_bias() { return upscale_wanted() ? log2f(upscale_render_scale() / g_settings.res_scale) - 1.0f : 0.0f; }

static float halton(u32 i, u32 base) {
    float f = 1.0f, r = 0.0f;
    for (; i; i /= base) {
        f /= base;
        r += f * (i % base);
    }
    return r;
}

void upscale_next_jitter() {
    if (g_settings.upscaler == 2) {  // (the same sequence FSR uses)
        const float ratio = g_settings.res_scale / upscale_render_scale();
        g_phases = std::max(8, (int)ceilf(8.0f * ratio * ratio));
        g_phase = (g_phase + 1) % g_phases;
        g_jx = halton(g_phase + 1, 2) - 0.5f;
        g_jy = halton(g_phase + 1, 3) - 0.5f;
        return;
    }
    if (!g_ctx) return;
    ffxQueryDescUpscaleGetJitterPhaseCount pc{};
    pc.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
    pc.renderWidth = g_rw;
    pc.displayWidth = g_dw;
    pc.pOutPhaseCount = &g_phases;
    g_query(&g_ctx, &pc.header);
    if (g_phases < 1) g_phases = 1;
    g_phase = (g_phase + 1) % g_phases;
    ffxQueryDescUpscaleGetJitterOffset jo{};
    jo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
    jo.index = g_phase;
    jo.phaseCount = g_phases;
    jo.pOutX = &g_jx;
    jo.pOutY = &g_jy;
    g_query(&g_ctx, &jo.header);
}

// The offset the next frame is drawn with, in the target's pixels. Which way it goes: as AMD's own sample does it.
void upscale_jitter(float* x, float* y) {
    *x = -g_jx;
    *y = -g_jy;
}

static bool make_context(u32 rw, u32 rh, u32 dw, u32 dh) {
    if (g_ctx) {
        flush_commands();
        wait_value(submitted_value());
        g_destroy(&g_ctx, nullptr);
        g_ctx = nullptr;
    }
    ffxCreateBackendVKDesc backend{};
    backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend.deviceContext.vkDevice = g_dev;
    backend.deviceContext.vkPhysicalDevice = g_phys;
    backend.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;
    ffxCreateContextDescUpscaleVersion version{};
    version.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    version.header.pNext = &backend.header;
    version.version = FFX_UPSCALER_VERSION;
    ffxCreateContextDescUpscale desc{};
    desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    desc.header.pNext = &version.header;
    desc.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
    desc.maxRenderSize = {rw, rh};
    desc.maxUpscaleSize = {dw, dh};
    const u64 t0 = host_time_us();
    const ffxReturnCode_t r = g_create(&g_ctx, &desc.header, nullptr);
    if (r != FFX_API_RETURN_OK) {
        LOGE("upscaler: cannot create the context: %u", (unsigned)r);
        g_ctx = nullptr;
        return false;
    }
    ffxQueryGetProviderVersion pv{};
    pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
    g_query(&g_ctx, &pv.header);
    LOGI("upscaler: %s, %ux%u to %ux%u, ready in %.0f ms", pv.versionName ? pv.versionName : "unknown provider", rw, rh, dw, dh, (host_time_us() - t0) / 1000.0);
    g_rw = rw;
    g_rh = rh;
    g_dw = dw;
    g_dh = dh;
    g_phase = 0;
    return true;
}

static FfxApiResource resource(Image* im, u32 format, u32 usage) {
    FfxApiResource r{};
    r.resource = im->img;
    r.state = FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = format;
    r.description.width = im->w;
    r.description.height = im->h;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.usage = usage;
    return r;
}

static void all_memory_barrier(VkCommandBuffer c) {
    VkMemoryBarrier2 m{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    m.srcStageMask = m.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    m.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    m.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &m;
    vkCmdPipelineBarrier2(c, &di);
}

bool upscale_dispatch(Image* color, Image* depth, Image* mv, Image* out, float jx, float jy, bool reset, float ms) {
    if (!upscale_on()) return false;
    if (g_settings.upscaler == 2) {
        end_rendering();
        image_use_sampled(color);
        image_use_sampled(depth);
        image_use_sampled(mv);
        image_use(out, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        VkCommandBuffer dc = cmd();
        all_memory_barrier(dc);
        const bool ok = dlss_dispatch(dc, color, depth, mv, out, jx, jy, reset, ms, &g_failed);
        all_memory_barrier(cmd());
        draw_state_lost();
        return ok;
    }
    const u32 rw = color->w, rh = color->h, dw = out->w, dh = out->h;
    if ((!g_ctx || rw != g_rw || rh != g_rh || dw != g_dw || dh != g_dh) && !make_context(rw, rh, dw, dh)) {
        g_failed = true;
        return false;
    }
    end_rendering();
    image_use_sampled(color);
    image_use_sampled(depth);
    image_use_sampled(mv);
    image_use_sampled(out);
    VkCommandBuffer c = cmd();
    all_memory_barrier(c);
    ffxDispatchDescUpscale d{};
    d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    d.commandList = c;
    d.color = resource(color, ffxApiGetSurfaceFormatVK(color->fmt), FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.depth = resource(depth, ffxApiGetSurfaceFormatVK(depth->fmt), FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.motionVectors = resource(mv, ffxApiGetSurfaceFormatVK(mv->fmt), FFX_API_RESOURCE_USAGE_READ_ONLY);
    d.output = resource(out, ffxApiGetSurfaceFormatVK(out->fmt), FFX_API_RESOURCE_USAGE_UAV);
    d.jitterOffset = {jx, jy};
    d.motionVectorScale = {rw * 0.5f, rh * 0.5f};  // (they are in clip space, y down as the rows are)
    d.renderSize = {rw, rh};
    d.upscaleSize = {dw, dh};
    d.enableSharpening = g_settings.fsr_sharpness > 0;
    d.sharpness = g_settings.fsr_sharpness / 100.0f;
    d.frameTimeDelta = ms;
    d.preExposure = 1.0f;
    d.reset = reset;
    // Not the game's real values, which vary by view: bumper and chase cameras have about 47 degrees of vertical view.
    d.cameraNear = 0.1f;
    d.cameraFar = 5000.0f;
    d.cameraFovAngleVertical = 0.82f;
    d.viewSpaceToMetersFactor = 1.0f;
    const ffxReturnCode_t r = g_dispatch(&g_ctx, &d.header);
    all_memory_barrier(c);
    draw_state_lost();
    if (r != FFX_API_RETURN_OK) {
        static int logged;
        if (logged++ < 5) LOGE("upscaler: dispatch failed: %u", (unsigned)r);
        return false;
    }
    return true;
}

}  // namespace vkr

