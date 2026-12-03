// Shaders and pipelines. The shader source is what the OpenGL back end generates (gl_vp.cpp, gl_fp.cpp) with the
// few changes Vulkan's rules need, compiled to SPIR-V once and kept on disk. Pipelines come from a driver cache
// kept between runs, in the form the state decides (attachment formats, primitive class): everything else is
// dynamic state. Every form used in an earlier run is created again at boot on background threads, so a race never
// waits for one; Vulkan compiles on any thread without holding up the others, which GL's driver could not do.
#include <array>
#include <map>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "SPIRV/GlslangToSpv.h"
#include "glslang/Public/ResourceLimits.h"
#include "glslang/Public/ShaderLang.h"
#include "core/settings.h"
#include "rsx/vk/vk_renderer.h"

void precompile_progress(u32 done, u32 total);

namespace vkr {

// ---- GLSL for Vulkan --------------------------------------------------------------------------------
static u64 fnv64(const void* p, size_t n, u64 h = 0xcbf29ce484222325ull) {
    const u8* b = (const u8*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

// Replace a piece of the generator's text that must be there (a changed generator shows up at once).
static void must_replace(std::string& s, const char* from, const std::string& to) {
    size_t at = s.find(from);
    if (at == std::string::npos) fatal("Vulkan: generated shader has no \"%s\"", from);
    s.replace(at, strlen(from), to);
}

std::string vk_vertex_glsl(std::string s, u32 inputs_read) {
    must_replace(s, "out vec4 v_col0; out vec4 v_col1; out vec4 v_bfc0; out vec4 v_bfc1; out vec4 v_fog; out vec4 v_tc[10];",
                 "layout(location=0) out vec4 v_col0; layout(location=1) out vec4 v_col1; layout(location=2) out vec4 v_bfc0;"
                 " layout(location=3) out vec4 v_bfc1; layout(location=4) out vec4 v_fog; layout(location=5) out vec4 v_tc[10];");
    // attributes the program does not read get no vertex data
    for (int i = 0; i < 16; i++) {
        if (inputs_read >> i & 1) continue;
        const std::string line = "layout(location=" + std::to_string(i) + ") in vec4 in" + std::to_string(i) + ";\n";
        must_replace(s, line.c_str(), "");
    }
    if (upscale_wanted()) {
        // Motion vectors: the program runs a second time, first, on the constants this draw had in the last frame.
        const char* const k_main = "void main() {\n";
        const char* const k_pos = "  vec4 pos = o[0];\n";
        const size_t a = s.find(k_main), b = s.find(k_pos);
        if (a == std::string::npos || b == std::string::npos) fatal("Vulkan: generated shader has no main or position");
        const size_t body = a + strlen(k_main);
        const std::string now = s.substr(body, b - body);
        std::string prev;
        prev.reserve(now.size() + 256);
        for (size_t i = 0; i < now.size(); i++) {
            const bool name_goes_on = i && (isalnum((unsigned char)now[i - 1]) || now[i - 1] == '_');
            if (now[i] == 'c' && i + 1 < now.size() && now[i + 1] == '[' && !name_goes_on) prev += "cp";
            else prev += now[i];
        }
        s.insert(body, "  {\n" + prev + "  v_mv_prev = mv_clip(o[0]);\n  }\n");
        s.insert(a, "layout(std140, binding=5) uniform VPPrev { vec4 cp[468]; };\n"
                    "layout(location=15) out vec4 v_mv_cur; layout(location=16) out vec4 v_mv_prev;\n"
                    "vec4 mv_clip(vec4 p) { return vec4((p.xy * vp_scale.xy + p.w * vp_offset.xy) / surf.xy * 2.0 - p.w, 0.0, p.w); }\n");
        // (the jitter is on what is drawn, not on the motion)
        must_replace(s, "  v_col0 = o[1];", "  v_mv_cur = mv_clip(o[0]);\n  gl_Position.xy += uintBitsToFloat(bools.yw) * gl_Position.w;\n  v_col0 = o[1];");
    }
    return s;
}

std::string vk_fragment_glsl(std::string s) {
    must_replace(s, "in vec4 v_col0; in vec4 v_col1; in vec4 v_bfc0; in vec4 v_bfc1; in vec4 v_fog; in vec4 v_tc[10];",
                 "layout(location=0) in vec4 v_col0; layout(location=1) in vec4 v_col1; layout(location=2) in vec4 v_bfc0;"
                 " layout(location=3) in vec4 v_bfc1; layout(location=4) in vec4 v_fog; layout(location=5) in vec4 v_tc[10];");
    // texture units are set 1 (the uniform blocks are set 0)
    for (int u = 0; u < 16; u++) {
        const std::string from = "layout(binding=" + std::to_string(u) + ") uniform ";
        const std::string to = "layout(set=1, binding=" + std::to_string(u) + ") uniform ";
        must_replace(s, from.c_str(), to);
    }
    // GL's point coordinate has its origin on the row-0 side only with this flip; Vulkan's already does
    size_t pc = s.find("1.0 - gl_PointCoord.y");
    if (pc != std::string::npos) s.replace(pc, strlen("1.0 - gl_PointCoord.y"), "gl_PointCoord.y");
    if (upscale_wanted() && s.find("probe_out") == std::string::npos) {
        // Motion vectors in clip space, from this frame to the last, for each pixel; nothing happens without the attachment.
        must_replace(s, "void main() {\n",
                     "layout(location=15) in vec4 v_mv_cur; layout(location=16) in vec4 v_mv_prev; layout(location=4) out vec4 o_mv;\n"
                     "void main() {\n  o_mv = vec4(v_mv_prev.xy / v_mv_prev.w - v_mv_cur.xy / v_mv_cur.w, 0.0, 0.0);\n");
    }
    return s;
}

// ---- SPIR-V, kept in shader_cache_vk\spirv.bin ------------------------------------------------------------
// (programs differ with the internal resolution on, in the GLSL the same hash stands for)
static std::string cache_path(const char* name) {
    return std::string(upscale_wanted() ? "shader_cache_vk_up\\" : g_settings.res_custom ? "shader_cache_vk_hr\\" : "shader_cache_vk\\") + name;
}
static std::mutex g_spirv_mtx;
static std::unordered_map<u64, std::vector<u32>> g_spirv;
static std::atomic<u64> g_glslang_us{0}, g_glslang_n{0};

static std::vector<u32> compile_glsl(const std::string& glsl, EShLanguage stage, std::string* error) {
    glslang::TShader sh(stage);
    const char* p = glsl.c_str();
    sh.setStrings(&p, 1);
    sh.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_3);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules);
    std::vector<u32> spv;
    if (!sh.parse(GetDefaultResources(), 450, false, msgs)) {
        *error = std::string(sh.getInfoLog()) + sh.getInfoDebugLog();
        return spv;
    }
    glslang::TProgram prog;
    prog.addShader(&sh);
    if (!prog.link(msgs)) {
        *error = std::string(prog.getInfoLog()) + prog.getInfoDebugLog();
        return spv;
    }
    glslang::SpvOptions opts;
    opts.disableOptimizer = true;  // (the driver optimizes; this keeps the GLSL's operations as written)
    glslang::GlslangToSpv(*prog.getIntermediate(stage), spv, &opts);
    return spv;
}

const std::vector<u32>* glsl_to_spirv(const std::string& glsl, bool fragment, std::string* error) {
    const u64 h = fnv64(glsl.data(), glsl.size(), fragment ? 0x9e3779b97f4a7c15ull : 0xcbf29ce484222325ull);
    {
        std::lock_guard<std::mutex> lk(g_spirv_mtx);
        auto it = g_spirv.find(h);
        if (it != g_spirv.end()) return &it->second;
    }
    const u64 t0 = host_time_us();
    std::vector<u32> spv = compile_glsl(glsl, fragment ? EShLangFragment : EShLangVertex, error);
    g_glslang_us += host_time_us() - t0;
    g_glslang_n++;
    if (spv.empty()) return nullptr;
    std::lock_guard<std::mutex> lk(g_spirv_mtx);
    auto ins = g_spirv.emplace(h, std::move(spv));
    if (ins.second && !g_hdr_setup)
        if (FILE* f = fopen(cache_path("spirv.bin").c_str(), "ab")) {
            const u32 hdr[3] = {(u32)h, (u32)(h >> 32), (u32)ins.first->second.size()};
            fwrite(hdr, sizeof(hdr), 1, f);
            fwrite(ins.first->second.data(), 4, ins.first->second.size(), f);
            fclose(f);
        }
    return &ins.first->second;
}

// ---- pipelines --------------------------------------------------------------------------------------------
static VkPipelineCache g_pipeline_cache;
static VkPipeline create_pipeline(const std::vector<u32>& vs, const std::vector<u32>& fs, u32 vp_inputs, const u32* fmts, u32 ds, u32 topo) {
    VkShaderModule mods[2];
    for (int i = 0; i < 2; i++) {
        const std::vector<u32>& code = i ? fs : vs;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size() * 4;
        mi.pCode = code.data();
        if (vkCreateShaderModule(g_dev, &mi, nullptr, &mods[i]) != VK_SUCCESS) fatal("Vulkan: cannot create a shader module");
    }
    VkPipelineShaderStageCreateInfo st[2]{};
    for (int i = 0; i < 2; i++) {
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[i].module = mods[i];
        st[i].pName = "main";
    }
    // one interleaved stream: the attributes the program reads, a vec4 each, in attribute order
    VkVertexInputAttributeDescription attrs[16];
    u32 na = 0;
    for (u32 a = 0; a < 16; a++)
        if (vp_inputs >> a & 1) {
            attrs[na] = {a, 0, VK_FORMAT_R32G32B32A32_SFLOAT, na * 16};
            na++;
        }
    VkVertexInputBindingDescription bind{0, std::max(1u, na) * 16, VK_VERTEX_INPUT_RATE_VERTEX};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = na ? 1 : 0;
    vi.pVertexBindingDescriptions = &bind;
    vi.vertexAttributeDescriptionCount = na;
    vi.pVertexAttributeDescriptions = attrs;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    const u32 samples = topo >> 12 ? topo >> 12 : 1;  // (PipelineKey::topo)
    const u32 prim = topo & 0xFF;
    ia.topology = prim == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : prim == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    VkPipelineRasterizationLineStateCreateInfoKHR ls{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_KHR};
    // (multisampled targets, MSAA: Bresenham lines would make the driver rasterize everything at one sample)
    ls.lineRasterizationMode = samples == 1 && g_cap_bresenham ? VK_LINE_RASTERIZATION_MODE_BRESENHAM_KHR : VK_LINE_RASTERIZATION_MODE_DEFAULT_KHR;
    // GL's vertex order for a primitive: interpolation starts from this vertex, which shows on very thin triangles
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT pv{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    pv.provokingVertexMode = g_cap_provoking_last ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT;
    ls.pNext = &pv;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.pNext = &ls;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = (VkSampleCountFlagBits)samples;
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendAttachmentState cba[kMvAttachment + 1]{};
    u32 ncol = 0;
    VkFormat col[kMvAttachment + 1];
    for (; ncol < 4 && fmts[ncol]; ncol++) col[ncol] = (VkFormat)fmts[ncol];
    if (topo & kMvPipeline) {
        for (; ncol < kMvAttachment; ncol++) col[ncol] = VK_FORMAT_UNDEFINED;
        col[ncol++] = VK_FORMAT_R16G16_SFLOAT;
    }
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = ncol;
    cb.pAttachments = cba;
    static const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT,
                                         VK_DYNAMIC_STATE_SCISSOR,
                                         VK_DYNAMIC_STATE_DEPTH_BIAS,
                                         VK_DYNAMIC_STATE_BLEND_CONSTANTS,
                                         VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                         VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                         VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                         VK_DYNAMIC_STATE_CULL_MODE,
                                         VK_DYNAMIC_STATE_FRONT_FACE,
                                         VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY,
                                         VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
                                         VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                         VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
                                         VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                                         VK_DYNAMIC_STATE_STENCIL_OP,
                                         VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE,
                                         VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE,
                                         VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT,
                                         VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT,
                                         VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT,
                                         VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = (u32)(sizeof(dyn) / sizeof(dyn[0]));
    dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rend.colorAttachmentCount = ncol;
    rend.pColorAttachmentFormats = col;
    rend.depthAttachmentFormat = (VkFormat)ds;
    rend.stencilAttachmentFormat = ds == VK_FORMAT_D32_SFLOAT_S8_UINT ? (VkFormat)ds : VK_FORMAT_UNDEFINED;
    VkGraphicsPipelineCreateInfo pi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pi.pNext = &rend;
    pi.stageCount = 2;
    pi.pStages = st;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &dss;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = g_layout;
    VkPipeline p = VK_NULL_HANDLE;
    VkResult r = vkCreateGraphicsPipelines(g_dev, g_pipeline_cache, 1, &pi, nullptr, &p);
    vkDestroyShaderModule(g_dev, mods[0], nullptr);
    vkDestroyShaderModule(g_dev, mods[1], nullptr);
    if (r != VK_SUCCESS) LOGE("Vulkan: pipeline creation failed: %d", (int)r);
    return r == VK_SUCCESS ? p : VK_NULL_HANDLE;
}

static VkPipeline build_form(const std::string& vs, const std::string& fs, u32 vp_inputs, const PipelineKey& key) {
    std::string err;
    const std::vector<u32>* v = glsl_to_spirv(vs, false, &err);
    const std::vector<u32>* f = v ? glsl_to_spirv(fs, true, &err) : nullptr;
    if (!v || !f) {
        LOGE("Vulkan: program %016llx failed to compile: %s", (unsigned long long)key.ph, err.c_str());
        static std::atomic<int> dumped;
        if (dumped++ < 4) {
            if (FILE* g = fopen("bad_vk_vp.glsl", "w")) {
                fputs(vs.c_str(), g);
                fclose(g);
            }
            if (FILE* g = fopen("bad_vk_fp.glsl", "w")) {
                fputs(fs.c_str(), g);
                fclose(g);
            }
        }
        return VK_NULL_HANDLE;
    }
    return create_pipeline(*v, *f, vp_inputs, key.fmt, key.ds, key.topo);
}

// ---- programs and forms known from earlier runs -----------------------------------------------------------
struct KeyHash {
    size_t operator()(const PipelineKey& k) const { return (size_t)fnv64(&k.ph, 8, fnv64(k.fmt, sizeof(k.fmt), (u64)k.ds << 8 | k.topo)); }
};
struct ManifestRecord {
    u32 vp_start = 0, vp_outputs = 0, vp_inputs = 0;
    glr::FpKey key;
    std::vector<u32> vp;
    std::vector<u8> fp;
};
enum FormState { FORM_QUEUED, FORM_BUILDING, FORM_DONE };
struct Form {
    FormState state = FORM_QUEUED;
    VkPipeline pipeline = VK_NULL_HANDLE;
};
static std::mutex g_form_mtx;
static std::condition_variable g_form_cv;
static std::unordered_map<PipelineKey, Form, KeyHash> g_forms;  // all of them; guarded by g_form_mtx
static std::unordered_map<PipelineKey, VkPipeline, KeyHash> g_ready_forms;  // what the FIFO thread has seen
static std::deque<PipelineKey> g_form_queue;
static std::unordered_map<u64, ManifestRecord> g_manifest;  // read once at the start
static std::unordered_set<u64> g_manifest_known;
static std::atomic<u64> g_built_bg{0}, g_build_bg_us{0}, g_built_fifo{0}, g_build_fifo_us{0}, g_waited_us{0}, g_pipeline_gen{0};
static unsigned g_build_threads = 4;  // background builders (the game); --precompile-one gives one per core

void precompile_threads(unsigned n) {
    if (n) g_build_threads = std::min(n, 64u);
}

static void save_pipeline_cache() {
    size_t n = 0;
    if (vkGetPipelineCacheData(g_dev, g_pipeline_cache, &n, nullptr) != VK_SUCCESS || !n) return;
    std::vector<u8> data(n);
    if (vkGetPipelineCacheData(g_dev, g_pipeline_cache, &n, data.data()) != VK_SUCCESS) return;
    const std::string cache_name = cache_path("pipelines.cache"), tmp = cache_name + ".tmp";
    if (FILE* f = fopen(tmp.c_str(), "wb")) {
        fwrite(data.data(), 1, n, f);
        fclose(f);
        MoveFileExA(tmp.c_str(), cache_name.c_str(), MOVEFILE_REPLACE_EXISTING);
        LOGI("Vulkan: pipeline cache saved, %llu MB", (unsigned long long)(n >> 20));
    }
}

static void build_worker() {
    profile_register_thread("pipeline build");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        PipelineKey key;
        {
            std::unique_lock<std::mutex> lk(g_form_mtx);
            g_form_cv.wait(lk, [] { return !g_form_queue.empty(); });
            key = g_form_queue.front();
            g_form_queue.pop_front();
            Form& f = g_forms[key];
            if (f.state != FORM_QUEUED) continue;
            f.state = FORM_BUILDING;
        }
        const ManifestRecord& r = g_manifest.at(key.ph);  // (only forms from the file are queued)
        const u64 t0 = host_time_us();
        std::vector<u32> ucode(512 * 4);
        std::copy(r.vp.begin(), r.vp.end(), ucode.begin() + r.vp_start * 4);
        glr::VpInfo info;
        std::string vs = vk_vertex_glsl(glr::vp_to_glsl(ucode.data(), r.vp_start, &info), r.vp_inputs);
        std::string fs = vk_fragment_glsl(glr::fp_to_glsl(r.fp.data(), r.key, nullptr));
        VkPipeline p = build_form(vs, fs, r.vp_inputs, key);
        g_build_bg_us += host_time_us() - t0;
        g_built_bg++;
        g_pipeline_gen++;
        {
            std::lock_guard<std::mutex> lk(g_form_mtx);
            Form& f = g_forms[key];
            f.pipeline = p;
            f.state = FORM_DONE;
        }
        g_form_cv.notify_all();
    }
}

// The driver's cache goes to disk whenever new pipelines have settled.
static void cache_saver() {
    profile_register_thread("pipeline cache save");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    u64 saved = g_pipeline_gen;
    for (;;) {
        Sleep(10000);
        const u64 gen = g_pipeline_gen;
        if (gen == saved) continue;
        save_pipeline_cache();
        saved = gen;
    }
}

static void load_manifest() {
    FILE* f = fopen(cache_path("manifest.bin").c_str(), "rb");
    if (!f) return;
    size_t junk = 0;
    for (;;) {
        u32 h[13] = {};
        if (fread(h, 4, 13, f) != 13 || h[0] != 0x4E365447) break;  // (a run killed mid-write ends it)
        const u64 ph = (u64)h[2] << 32 | h[1];
        ManifestRecord r;
        r.key.sprite = h[12];
        r.vp_start = h[3];
        r.vp.resize(h[4]);
        r.fp.resize(h[5]);
        r.key.control = h[6];
        r.key.tex_dims = h[7];
        r.key.tex_shadow = h[8];
        r.key.tex_unnorm = h[9];
        r.vp_outputs = h[10];
        r.vp_inputs = h[11];
        if (r.vp_start + h[4] / 4 > 512 || fread(r.vp.data(), 4, h[4], f) != h[4] || fread(r.fp.data(), 1, h[5], f) != h[5]) break;
        g_manifest_known.insert(ph);
        if (glr::fp_is_junk(r.fp.data(), h[5])) {  // (not built at the start; its forms are skipped with it)
            junk++;
            continue;
        }
        g_manifest.emplace(ph, std::move(r));
    }
    fclose(f);
    if (junk) LOGI("Vulkan: %zu recorded programs left out: their fragment program is other data", junk);
}

void pipeline_record(u64 ph, u32 vp_start, u32 vp_words, const u32* vp, u32 fp_size, const u8* fp, const glr::FpKey& key, u32 vp_outputs, u32 vp_inputs) {
    if (glr::fp_is_junk(fp, fp_size)) {  // drawn as before, but not kept for later starts
        static std::atomic<int> logged;
        if (logged++ < 8) LOGW("Vulkan: program %016llx: the fragment program at %08x is other data; not cached", (unsigned long long)ph, (u32)(fp - g_mem));
        return;
    }
    if (!g_manifest_known.insert(ph).second) return;
    FILE* f = fopen(cache_path("manifest.bin").c_str(), "ab");
    if (!f) return;
    const u32 h[13] = {0x4E365447, (u32)ph, (u32)(ph >> 32), vp_start, vp_words, fp_size, key.control,
                       key.tex_dims, key.tex_shadow, key.tex_unnorm, vp_outputs, vp_inputs, key.sprite};
    fwrite(h, sizeof(h), 1, f);
    fwrite(vp, 4, vp_words, f);
    fwrite(fp, 1, fp_size, f);
    fclose(f);
}

VkPipeline pipeline_get(const PipelineKey& key, const ProgramInfo& p) {
    auto it = g_ready_forms.find(key);
    if (it != g_ready_forms.end()) return it->second;
    bool build = false;
    VkPipeline out = VK_NULL_HANDLE;
    {
        std::unique_lock<std::mutex> lk(g_form_mtx);
        auto ins = g_forms.emplace(key, Form{});
        Form& f = ins.first->second;
        if (f.state == FORM_QUEUED) {  // new, or not reached yet: needed now
            f.state = FORM_BUILDING;
            build = true;
            if (ins.second)
                if (FILE* fo = fopen(cache_path("forms.bin").c_str(), "ab")) {
                    fwrite(&key.ph, 8, 1, fo);
                    fwrite(key.fmt, 4, 4, fo);
                    fwrite(&key.ds, 4, 1, fo);
                    fwrite(&key.topo, 4, 1, fo);
                    fclose(fo);
                }
        } else {
            const u64 t0 = host_time_us();
            g_form_cv.wait(lk, [&] { return f.state == FORM_DONE; });
            g_waited_us += host_time_us() - t0;
            out = f.pipeline;
        }
    }
    if (build) {
        const u64 t0 = host_time_us();
        out = build_form(p.vs, p.fs, p.vp_inputs, key);
        const u64 us = host_time_us() - t0;
        g_build_fifo_us += us;
        g_built_fifo++;
        g_pipeline_gen++;
        std::lock_guard<std::mutex> lk(g_form_mtx);
        Form& f = g_forms[key];
        f.pipeline = out;
        f.state = FORM_DONE;
    }
    g_ready_forms[key] = out;
    return out;
}

void shaders_debug_stats() {
    static u64 last_fifo, last_bg;
    const u64 ff = g_built_fifo, bg = g_built_bg, fu = g_build_fifo_us, bu = g_build_bg_us;
    LOGI("Vulkan pipelines: %llu built at their draw (%.1f ms each), %llu ahead (%.1f ms each), %.0f ms waited; glslang %llu at %.1f ms; %zu queued",
         (unsigned long long)(ff - last_fifo), ff ? fu / 1000.0 / ff : 0.0, (unsigned long long)(bg - last_bg), bg ? bu / 1000.0 / bg : 0.0,
         g_waited_us / 1000.0, (unsigned long long)g_glslang_n, g_glslang_n ? g_glslang_us / 1000.0 / g_glslang_n : 0.0, g_form_queue.size());
    last_fifo = ff;
    last_bg = bg;
}

void glslang_start() { glslang::InitializeProcess(); }

void shaders_init() {
    glslang::InitializeProcess();
    CreateDirectoryA(upscale_wanted() ? "shader_cache_vk_up" : g_settings.res_custom ? "shader_cache_vk_hr" : "shader_cache_vk", nullptr);
    if (FILE* f = fopen(cache_path("spirv.bin").c_str(), "rb")) {
        for (;;) {
            u32 hdr[3];
            if (fread(hdr, sizeof(hdr), 1, f) != 1 || !hdr[2] || hdr[2] > (1u << 24)) break;
            std::vector<u32> code(hdr[2]);
            if (fread(code.data(), 4, hdr[2], f) != hdr[2]) break;
            g_spirv.emplace((u64)hdr[1] << 32 | hdr[0], std::move(code));
        }
        fclose(f);
    }
    std::vector<u8> cache;
    if (FILE* f = fopen(cache_path("pipelines.cache").c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n > 0) {
            cache.resize(n);
            if (fread(cache.data(), 1, n, f) != (size_t)n) cache.clear();
        }
        fclose(f);
    }
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = cache.size();
    ci.pInitialData = cache.empty() ? nullptr : cache.data();
    if (vkCreatePipelineCache(g_dev, &ci, nullptr, &g_pipeline_cache) != VK_SUCCESS) {
        ci.initialDataSize = 0;  // (another driver's data)
        ci.pInitialData = nullptr;
        vkCreatePipelineCache(g_dev, &ci, nullptr, &g_pipeline_cache);
    }
    load_manifest();
    if (FILE* f = fopen(cache_path("forms.bin").c_str(), "rb")) {
        for (;;) {
            PipelineKey k;
            if (fread(&k.ph, 8, 1, f) != 1 || fread(k.fmt, 4, 4, f) != 4 || fread(&k.ds, 4, 1, f) != 1 || fread(&k.topo, 4, 1, f) != 1) break;
            if (!g_manifest.count(k.ph)) continue;
            if (g_forms.emplace(k, Form{}).second) g_form_queue.push_back(k);
        }
        fclose(f);
    }
    LOGI("Vulkan: %zu programs, %zu pipeline forms, %zu SPIR-V modules and %zu KB of pipeline cache from earlier runs", g_manifest.size(),
         g_form_queue.size(), g_spirv.size(), cache.size() >> 10);
    if (!getenv("GT6_VK_NO_PRELOAD"))
        for (unsigned i = 0; i < g_build_threads; i++) std::thread(build_worker).detach();
    std::thread(cache_saver).detach();
}

// --precompile-one: every program on the list (rsx/shader_precompile.cpp has merged in the other caches') gets its
// pipelines into the disk caches. A pipeline also depends on the target formats and topology it's drawn with (its
// form), known only for what this folder's settings have drawn. A program new here gets this folder's 3 most used
// forms, and the forms the other Vulkan folders drew it with, taken over with the motion-vector and sample-count
// variants this folder has used with that target. (Measured on Kyle's caches, 2 Dec 2026: 99.9-100% of the forms a
// folder later drew, against 90.5-99.9% for the 3 most used alone; about twice the forms built.)
bool precompile() {
    g_tee = true;  // (no window)
    if (!core_init()) return false;
    const char* const self = upscale_wanted() ? "shader_cache_vk_up" : g_settings.res_custom ? "shader_cache_vk_hr" : "shader_cache_vk";
    CreateDirectoryA(self, nullptr);
    load_manifest();
    using Form6 = std::array<u32, 6>;  // fmt[4], ds, topo
    auto read_forms = [](const std::string& path, const std::function<void(u64, const Form6&)>& fn) {
        if (FILE* f = fopen(path.c_str(), "rb")) {
            PipelineKey k;
            while (fread(&k.ph, 8, 1, f) == 1 && fread(k.fmt, 4, 4, f) == 4 && fread(&k.ds, 4, 1, f) == 1 && fread(&k.topo, 4, 1, f) == 1)
                fn(k.ph, {k.fmt[0], k.fmt[1], k.fmt[2], k.fmt[3], (u32)k.ds, (u32)k.topo});
            fclose(f);
        }
    };
    auto base_of = [](Form6 f) {
        f[5] &= 0xFF;  // the primitive class, without kMvPipeline and the sample count
        return f;
    };
    std::unordered_set<u64> has_form;
    std::map<Form6, u32> usage;
    std::map<Form6, std::set<u32>> extras;  // what this folder has drawn with each target and primitive class
    read_forms(cache_path("forms.bin"), [&](u64 ph, const Form6& f) {
        has_form.insert(ph);
        usage[f]++;
        extras[base_of(f)].insert(f[5] & ~0xFFu);
    });
    std::vector<std::pair<u32, Form6>> common;
    for (auto& kv : usage) common.push_back({kv.second, kv.first});
    std::sort(common.rbegin(), common.rend());
    if (common.size() > 3) common.resize(3);
    if (common.empty()) common.push_back({0, {VK_FORMAT_B8G8R8A8_UNORM, 0, 0, 0, VK_FORMAT_D32_SFLOAT_S8_UINT, 2}});
    std::unordered_map<u64, std::set<Form6>> elsewhere;  // the other Vulkan folders' forms of the programs new here
    for (const char* d : {"shader_cache_vk", "shader_cache_vk_hr", "shader_cache_vk_up"})
        if (strcmp(d, self))
            read_forms(std::string(d) + "\\forms.bin", [&](u64 ph, const Form6& f) {
                if (!has_form.count(ph) && g_manifest.count(ph)) elsewhere[ph].insert(base_of(f));
            });
    size_t added = 0, taken_over = 0;
    if (FILE* fo = fopen(cache_path("forms.bin").c_str(), "ab")) {
        for (auto& kv : g_manifest) {
            if (has_form.count(kv.first)) continue;
            std::set<Form6> forms;
            for (auto& c : common) forms.insert(c.second);
            auto it = elsewhere.find(kv.first);
            if (it != elsewhere.end())
                for (const Form6& b : it->second) {
                    auto ex = extras.find(b);
                    if (ex == extras.end()) {
                        taken_over += forms.insert(b).second;
                        continue;
                    }
                    for (u32 e : ex->second) {
                        Form6 f = b;
                        f[5] |= e;
                        taken_over += forms.insert(f).second;
                    }
                }
            for (const Form6& f : forms) {
                fwrite(&kv.first, 8, 1, fo);
                fwrite(f.data(), 4, 6, fo);
                added++;
            }
        }
        fclose(fo);
    }
    LOGI("precompile: %s: %zu programs, %zu with forms drawn here; %zu forms added for the rest (%zu taken over from the other Vulkan folders)",
         self, g_manifest.size(), has_form.size(), added, taken_over);
    g_manifest.clear();
    g_manifest_known.clear();
    shaders_init();  // reads it all back and starts building
    for (;;) {
        u32 done = 0, total = 0;
        {
            std::lock_guard<std::mutex> lk(g_form_mtx);
            total = (u32)g_forms.size();
            for (auto& kv : g_forms) done += kv.second.state == FORM_DONE;
        }
        precompile_progress(done, total);
        if (done == total) break;
        Sleep(200);
    }
    save_pipeline_cache();
    LOGI("precompile: Vulkan, %zu programs, %llu pipelines built", g_manifest.size(), (unsigned long long)g_built_bg.load());
    return true;
}

// GT6_VK_SHADER_TEST=<manifest.bin>: no game. Every program in a manifest (OpenGL's has the same records) goes
// through translation, glslang and pipeline creation, timed without a cache, then from the cache, then with 4 threads.
void shader_test(const char* path) {
    g_tee = true;  // (no window)
    if (!core_init()) fatal("Vulkan: cannot start");
    glslang::InitializeProcess();
    std::vector<ManifestRecord> recs;
    std::vector<u64> phs;
    if (FILE* f = fopen(path, "rb")) {
        for (;;) {
            u32 h[13] = {};
            if (fread(h, 4, 12, f) != 12 || (h[0] != 0x4D365447 && h[0] != 0x4E365447)) break;
            if (h[0] == 0x4E365447 && fread(&h[12], 4, 1, f) != 1) break;
            ManifestRecord r;
            r.key.sprite = h[12];
            r.vp_start = h[3];
            r.vp.resize(h[4]);
            r.fp.resize(h[5]);
            r.key.control = h[6];
            r.key.tex_dims = h[7];
            r.key.tex_shadow = h[8];
            r.key.tex_unnorm = h[9];
            r.vp_outputs = h[10];
            r.vp_inputs = h[11];
            if (r.vp_start + h[4] / 4 > 512 || fread(r.vp.data(), 4, h[4], f) != h[4] || fread(r.fp.data(), 1, h[5], f) != h[5]) break;
            phs.push_back((u64)h[2] << 32 | h[1]);
            recs.push_back(std::move(r));
        }
        fclose(f);
    }
    LOGI("shader test: %zu programs", recs.size());
    u64 glsl_us = 0, spv_us = 0;
    std::vector<const std::vector<u32>*> vs(recs.size()), fs(recs.size());
    u32 failed = 0;
    size_t spv_words = 0;
    for (size_t i = 0; i < recs.size(); i++) {
        const ManifestRecord& r = recs[i];
        std::vector<u32> ucode(512 * 4);
        std::copy(r.vp.begin(), r.vp.end(), ucode.begin() + r.vp_start * 4);
        u64 t0 = host_time_us();
        glr::VpInfo info;
        std::string v = vk_vertex_glsl(glr::vp_to_glsl(ucode.data(), r.vp_start, &info), r.vp_inputs);
        std::string fr = vk_fragment_glsl(glr::fp_to_glsl(r.fp.data(), r.key, nullptr));
        u64 t1 = host_time_us();
        std::string err;
        vs[i] = glsl_to_spirv(v, false, &err);
        fs[i] = vs[i] ? glsl_to_spirv(fr, true, &err) : nullptr;
        spv_us += host_time_us() - t1;
        glsl_us += t1 - t0;
        if (!fs[i]) {
            if (failed++ < 5) {
                LOGE("program %016llx: %s", (unsigned long long)phs[i], err.c_str());
                if (FILE* g = fopen("bad_vk_vp.glsl", "w")) {
                    fputs(v.c_str(), g);
                    fclose(g);
                }
                if (FILE* g = fopen("bad_vk_fp.glsl", "w")) {
                    fputs(fr.c_str(), g);
                    fclose(g);
                }
            }
        } else {
            spv_words += vs[i]->size() + fs[i]->size();
        }
    }
    LOGI("shader test: GLSL %.2f ms per program, glslang %.2f ms per program, %u failed, %zu KB of SPIR-V", glsl_us / 1000.0 / std::max<size_t>(1, recs.size()), spv_us / 1000.0 / std::max<size_t>(1, recs.size()), failed, spv_words / 256);
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    vkCreatePipelineCache(g_dev, &ci, nullptr, &g_pipeline_cache);
    const u32 fmts[4] = {VK_FORMAT_B8G8R8A8_UNORM, 0, 0, 0};
    auto pass = [&](const char* name) {
        std::vector<u32> times;
        const u64 t0 = host_time_us();
        for (size_t i = 0; i < recs.size(); i++) {
            if (!fs[i]) continue;
            const u64 a = host_time_us();
            VkPipeline p = create_pipeline(*vs[i], *fs[i], recs[i].vp_inputs, fmts, VK_FORMAT_D32_SFLOAT_S8_UINT, 2);
            times.push_back((u32)(host_time_us() - a));
            if (p) vkDestroyPipeline(g_dev, p, nullptr);
        }
        const u64 wall = host_time_us() - t0;
        std::sort(times.begin(), times.end());
        if (times.empty()) return;
        LOGI("shader test: %s: %zu pipelines in %.1f s; per pipeline median %.2f ms, 95%% %.2f ms, largest %.2f ms", name, times.size(), wall / 1e6, times[times.size() / 2] / 1000.0, times[times.size() * 95 / 100] / 1000.0, times.back() / 1000.0);
    };
    pass("no cache");
    pass("from the cache");
    size_t cache_size = 0;
    vkGetPipelineCacheData(g_dev, g_pipeline_cache, &cache_size, nullptr);
    LOGI("shader test: cache %zu KB", cache_size >> 10);
    {  // from a cache saved and loaded again, as the next run gets it
        std::vector<u8> data(cache_size);
        vkGetPipelineCacheData(g_dev, g_pipeline_cache, &cache_size, data.data());
        vkDestroyPipelineCache(g_dev, g_pipeline_cache, nullptr);
        ci.initialDataSize = cache_size;
        ci.pInitialData = data.data();
        const u64 t0 = host_time_us();
        vkCreatePipelineCache(g_dev, &ci, nullptr, &g_pipeline_cache);
        LOGI("shader test: cache loaded in %.1f ms", (host_time_us() - t0) / 1000.0);
        pass("from the saved cache");
        std::atomic<size_t> next{0};
        const u64 t1 = host_time_us();
        std::vector<std::thread> ts;
        for (int k = 0; k < 4; k++)
            ts.emplace_back([&] {
                for (size_t i; (i = next++) < recs.size();) {
                    if (!fs[i]) continue;
                    VkPipeline p = create_pipeline(*vs[i], *fs[i], recs[i].vp_inputs, fmts, VK_FORMAT_D32_SFLOAT_S8_UINT, 2);
                    if (p) vkDestroyPipeline(g_dev, p, nullptr);
                }
            });
        for (auto& t : ts) t.join();
        LOGI("shader test: 4 threads from the saved cache: all in %.2f s", (host_time_us() - t1) / 1e6);
    }
}

VkPipeline internal_pipeline(const char* vs, const char* fs, u32 color_fmt, u32 color_count, u32 ds_fmt, u32 samples) {
    static std::unordered_map<u64, VkPipeline> cache;
    u64 h = fnv64(vs, strlen(vs));
    h = fnv64(fs, strlen(fs), h);
    const u32 k[4] = {color_fmt, color_count, ds_fmt, samples};
    h = fnv64(k, sizeof(k), h);
    auto it = cache.find(h);
    if (it != cache.end()) return it->second;
    std::string err;
    const std::vector<u32>* v = glsl_to_spirv(vs, false, &err);
    const std::vector<u32>* f = v ? glsl_to_spirv(fs, true, &err) : nullptr;
    if (!v || !f) fatal("Vulkan: internal shader: %s", err.c_str());
    u32 fmts[4] = {};
    for (u32 i = 0; i < color_count; i++) fmts[i] = color_fmt;
    return cache[h] = create_pipeline(*v, *f, 0, fmts, ds_fmt, 2 | (samples > 1 ? samples << 12 : 0));
}

}  // namespace vkr
