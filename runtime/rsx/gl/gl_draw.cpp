// NV4097 draw path: transform program/constant uploads, vertex fetch, shader cache, GL state, draws.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "core/memory.h"
#include "rsx/gl/gl_renderer.h"
#include "rsx/res_passes.h"
#include "rsx/rsx.h"

namespace glr {

static u32 g_vp_ucode[512 * 4];
static u32 g_vp_cursor;
static u32 g_vp_consts[468 * 4];
static u32 g_vc_cursor;
static u32 g_prim;
struct Range {
    u32 first, count;
};
static std::vector<Range> g_ranges;
static bool g_indexed;
static std::vector<u32> g_inline;
static std::vector<u32> g_immediate_idx;
// Immediate mode (SET_VERTEX_DATA*_M): every write sets the attribute's current value, which is also the
// constant an array draw gives attributes without an array. Between SET_BEGIN_END(prim) and (0),
// completing attribute 0 emits a vertex made of all 16 current values (GT6 draws its 2D passes so).
static float g_attr_cur[16][4];
static std::vector<float> g_imm_verts;  // emitted vertices, 16 x 4 floats each
static bool g_in_begin_end;
static GLuint g_vao, g_vbo, g_ibo, g_ubo_vc, g_ubo_vs, g_ubo_fs;

static void preload_start();
}  // namespace glr
void precompile_progress(u32 done, u32 total);
namespace glr {

static void clear_draw() {
    g_ranges.clear();
    g_inline.clear();
    g_immediate_idx.clear();
    g_imm_verts.clear();
}

// SET_VERTEX_DATA{1F,2F,3F,4F,2S,4S,4UB}_M; returns false for other methods. Packed formats put the first
// component in the low bits of the word.
static bool vertex_data_method(u32 r, u32 arg) {
    int f, a, n;  // format (for the log), attribute, components of the format
    int c0, nc;   // components this write sets
    float v[4];
    if (r >= 0x1C00 && r < 0x1D00) {  // 4F
        f = 0, a = (r - 0x1C00) >> 4, n = 4, c0 = (r >> 2) & 3, nc = 1;
    } else if (r >= 0x1880 && r < 0x1900) {  // 2F
        f = 1, a = (r - 0x1880) >> 3, n = 2, c0 = (r >> 2) & 1, nc = 1;
    } else if (r >= 0x1500 && r < 0x1600 && (r & 0xC) != 0xC) {  // 3F: 16 bytes per attribute, the fourth word unused
        f = 2, a = (r - 0x1500) >> 4, n = 3, c0 = (r >> 2) & 3, nc = 1;
    } else if (r >= 0x1E40 && r < 0x1E80) {  // 1F
        f = 3, a = (r - 0x1E40) >> 2, n = 1, c0 = 0, nc = 1;
    } else if (r >= 0x1900 && r < 0x1940) {  // 2S
        f = 4, a = (r - 0x1900) >> 2, n = 2, c0 = 0, nc = 2;
        v[0] = (float)(s16)(arg & 0xFFFF), v[1] = (float)(s16)(arg >> 16);
    } else if (r >= 0x1940 && r < 0x1980) {  // 4UB, normalized
        f = 5, a = (r - 0x1940) >> 2, n = 4, c0 = 0, nc = 4;
        for (int c = 0; c < 4; c++) v[c] = ((arg >> (8 * c)) & 0xFF) / 255.0f;
    } else if (r >= 0x1980 && r < 0x1A00) {  // 4S
        f = 6, a = (r - 0x1980) >> 3, n = 4, c0 = 2 * ((r >> 2) & 1), nc = 2;
        v[c0] = (float)(s16)(arg & 0xFFFF), v[c0 + 1] = (float)(s16)(arg >> 16);
    } else {
        return false;
    }
    if (nc == 1) memcpy(&v[c0], &arg, 4);
    float* cur = g_attr_cur[a];
    for (int c = c0; c < c0 + nc; c++) cur[c] = v[c];
    for (int c = n; c < 4; c++) cur[c] = c == 3 ? 1.0f : 0.0f;
    if (a == 0 && c0 + nc == n && g_in_begin_end)
        g_imm_verts.insert(g_imm_verts.end(), &g_attr_cur[0][0], &g_attr_cur[0][0] + 64);
    static u32 seen;  // diagnostics: which formats are in use
    if (!(seen >> f & 1)) {
        seen |= 1u << f;
        LOGI("RSX: immediate vertex data %04x = %08x (attribute %d, %s begin/end)", r, arg, a,
             g_in_begin_end ? "inside" : "outside");
    }
    return true;
}

void draw_init() {
    glGenVertexArrays(1, &g_vao);
    glBindVertexArray(g_vao);
    for (int a = 0; a < 16; a++) glVertexAttribBinding(a, 0);  // one interleaved buffer per draw
    // index lists mark strip restarts with 0xFFFFFFFF, whatever the guest's restart value is
    glEnable(GL_PRIMITIVE_RESTART);
    glPrimitiveRestartIndex(0xFFFFFFFF);
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
    glGenBuffers(1, &g_vbo);
    glGenBuffers(1, &g_ibo);
    glGenBuffers(1, &g_ubo_vc);
    glGenBuffers(1, &g_ubo_vs);
    glGenBuffers(1, &g_ubo_fs);
    glBindBuffer(GL_UNIFORM_BUFFER, g_ubo_vc);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(g_vp_consts), nullptr, GL_DYNAMIC_DRAW);
    preload_start();
}

// ---- shaders --------------------------------------------------------------------------
static u64 fnv(const void* p, size_t n, u64 h = 0xcbf29ce484222325ull) {
    const u8* b = (const u8*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

// Shader programs are built when a draw first needs them, or loaded from run\shader_cache, where the
// driver's binaries are kept. The draw waits for it: a skipped draw would be missing from the frame and
// from the occlusion counts. (GT6's own wait for the GPU is raised to 30 s by the hook at 00c45878.)
struct Program {
    GLuint prog = 0;
    u32 vp_outputs = 0;  // output registers the vertex program writes
    u32 vp_inputs = 0;   // vertex attributes it reads
    bool ready = false;  // linked and usable
    bool failed = false;
};
GLuint g_bound_program;  // what glUseProgram last set on the FIFO context
u64 g_drawlog_frame = ~0ull;  // the frame GT6_DRAWLOG logs (clears and copies are logged with it)
bool g_drawlog_request;
bool draw_logging() { return rsx::g_gcm.flips == g_drawlog_frame; }
bool draw_logging_or_next() { return draw_logging() || rsx::g_gcm.flips == g_drawlog_frame + 1; }
static std::unordered_map<u64, Program> g_prog_cache;
static u32 g_cur_vp_outputs, g_cur_fp_addr;
static u32 g_cur_fp_units = 0xFFFF;  // texture units the current fragment program samples
static bool g_zminmax_written;       // SET_ZMIN_MAX_CONTROL has been set by the game
// SET_ZMIN_MAX_CONTROL (0x1D78): bit 0 clips at near/far, bit 4 clamps depth. (0x1D7C next to it is
// SET_ANTI_ALIASING_CONTROL, read as this until 2026-11-01: its bit 0 is off, so every draw was clamped.)
static u32 zminmax_control() {
    static const bool old = getenv("GT6_ZMINMAX_OLD") != nullptr;  // debug: the old behaviour
    if (old) return reg(0x1D7C);
    return g_zminmax_written ? reg(0x1D78) : 1;
}
static u32 g_cur_vp_inputs = 0xFFFF;  // vertex attributes the current vertex program reads
static FpKey g_cur_fp_key;            // the current fragment program's key (debug dumps)
static std::vector<u32> parse_hex_list(const char* s);
struct VpSource {
    std::string glsl;
    u32 outputs = 0, inputs = 0;
};
static std::unordered_map<u64, VpSource> g_vp_sources;

static GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    return s;
}

static std::string shader_log(GLuint s, const char* what) {
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (ok) return "";
    char log[4096] = "";
    glGetShaderInfoLog(s, sizeof(log), nullptr, log);
    return std::string(what) + " shader: " + log + " ";
}

// Compile and link; returns the program and whether it linked (with the logs if not).
static GLuint build_program(const std::string& vsrc, const std::string& fsrc, bool* ok, std::string* log) {
    GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glProgramParameteri(p, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
    glLinkProgram(p);
    GLint linked = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &linked);
    *ok = linked != 0;
    if (!linked) {
        char plog[2048] = "";
        glGetProgramInfoLog(p, sizeof(plog), nullptr, plog);
        *log = shader_log(vs, "vertex") + shader_log(fs, "fragment") + "link: " + plog;
    }
    glDeleteShader(vs);  // freed with the program
    glDeleteShader(fs);
    return p;
}

// (programs differ with the internal resolution on, in the GLSL the same hash stands for)
// (a wide picture and the HUD at the screen edges change the GLSL too, and this cache is keyed on the game's microcode:
// each has its own folder, as shader_precompile.cpp)
static const char* cache_dir() {
    if (wide_hud_edges_on()) return "shader_cache_hud2";
    if (camera_view_wide_aspect() > 16.0f / 9.0f + 1e-3f) return "shader_cache_wide2";
    return g_settings.res_custom ? "shader_cache_hr" : "shader_cache";
}
static std::string cache_name(u64 ph) {
    char name[64];
    snprintf(name, sizeof(name), "%s\\%016llx.bin", cache_dir(), (unsigned long long)ph);
    return name;
}

// File: "GT6P", version, vertex program outputs, binary format, then the driver's program binary.
// The version goes up whenever the GLSL a program hash stands for changes (old binaries are rebuilt).
static constexpr u32 kCacheVersion = 14;
static GLuint load_binary(u64 ph) {
    FILE* f = fopen(cache_name(ph).c_str(), "rb");
    if (!f) return 0;
    u32 hdr[4] = {};
    std::vector<u8> bin;
    if (fread(hdr, sizeof(hdr), 1, f) == 1 && hdr[0] == 0x50365447 && hdr[1] == kCacheVersion) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f) - (long)sizeof(hdr);
        fseek(f, sizeof(hdr), SEEK_SET);
        if (size > 0) {
            bin.resize(size);
            if (fread(bin.data(), 1, size, f) != (size_t)size) bin.clear();
        }
    }
    fclose(f);
    if (bin.empty()) return 0;
    GLuint p = glCreateProgram();
    glProgramBinary(p, hdr[3], bin.data(), (GLsizei)bin.size());
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {  // another driver version: build it again
        glDeleteProgram(p);
        return 0;
    }
    return p;
}

static void save_binary(u64 ph, GLuint prog, u32 vp_outputs) {
    GLint len = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0) return;
    std::vector<u8> bin(len);
    GLenum fmt = 0;
    GLsizei got = 0;
    glGetProgramBinary(prog, len, &got, &fmt, bin.data());
    if (got <= 0) return;
    CreateDirectoryA(cache_dir(), nullptr);
    if (FILE* f = fopen(cache_name(ph).c_str(), "wb")) {
        u32 hdr[4] = {0x50365447, kCacheVersion, vp_outputs, fmt};
        fwrite(hdr, sizeof(hdr), 1, f);
        fwrite(bin.data(), 1, got, f);
        fclose(f);
    }
}

static void program_built(u64 ph, GLuint prog, bool ok, const std::string& log, const std::string& vs,
                          const std::string& fs) {
    Program& pr = g_prog_cache[ph];
    pr.prog = prog;
    if (ok) {
        pr.ready = true;
        return;
    }
    pr.failed = true;
    LOGE("GLSL program %016llx failed: %s", (unsigned long long)ph, log.c_str());
    static int dumped;
    if (dumped++ < 4) {
        if (FILE* f = fopen("bad_vp.glsl", "w")) {
            fputs(vs.c_str(), f);
            fclose(f);
        }
        if (FILE* f = fopen("bad_fp.glsl", "w")) {
            fputs(fs.c_str(), f);
            fclose(f);
        }
    }
}

static u64 qpc() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (u64)t.QuadPart;
}
static double qpc_per_second() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return (double)f.QuadPart;
}

// ---- programs from earlier runs ----------------------------------------------------------------------
// Loading a program takes the driver about 50 ms, and it holds up every other GL call meanwhile (more
// threads do not help): on the FIFO thread that is a visible hitch for each program first drawn in a
// race. So runs leave a record:
//   shader_cache\manifest.bin  every program used so far, with the microcode it was generated from;
//   shader_cache\order.bin     for each run, the programs in the order they were first used, with times.
// When a draw first needs a program, what followed it in the latest run that used it is loaded ahead by a
// low-priority thread: the first program of a race's load screen brings in the rest, including what a camera
// change much later needed, while nothing is on screen that a hitch could spoil. GT6_NO_PRELOAD=1 loads every
// program at its first draw instead.
struct ManifestRecord {
    u32 vp_start = 0, vp_outputs = 0, vp_inputs = 0;
    FpKey key;
    std::vector<u32> vp;  // from vp_start to its end bit
    std::vector<u8> fp;
};
struct OrderEntry {
    u64 ph;  // 0: a new run starts
    u32 ms;  // since that run's start
};
static constexpr u32 kManifestMagic = 0x4D365447, kManifestMagic2 = 0x4E365447;  // "GT6M", "GT6N" (with sprite control)
static std::string manifest_name() { return std::string(cache_dir()) + "\\manifest.bin"; }
static std::string order_name() { return std::string(cache_dir()) + "\\order.bin"; }
static std::unordered_map<u64, ManifestRecord> g_manifest;  // as read at the start of this run
static std::unordered_set<u64> g_manifest_known;            // and what this run has added to the file
static std::vector<OrderEntry> g_order;                     // earlier runs
static std::unordered_map<u64, u32> g_order_last;           // the latest place each program appears
static u64 g_run_start_us;

enum PreState { PRE_QUEUED, PRE_TAKEN, PRE_LOADING, PRE_DONE };
struct Preload {
    PreState state = PRE_QUEUED;
    GLuint prog = 0;
    bool ok = false;
};
static bool g_preload_on;
static std::mutex g_pre_mtx;
static std::condition_variable g_pre_cv;
static std::deque<u64> g_pre_queue;
static std::unordered_map<u64, Preload> g_preload;
static u64 g_programs_preloaded;

// The FIFO thread's GL calls queue behind a load (above), so a long queue worked through in a race freezes the
// picture until it is done: 280 programs after a first camera change were 14 s. While the game runs at speed
// the queue waits for the next load screen, and a draw that needs a program loads it itself. Measured with the
// loader idle, as its loads slow the flips down themselves.
static void preload_wait_for_slack() {
    for (;;) {
        const u64 flips = rsx::g_gcm.flips;
        Sleep(200);
        if (rsx::g_gcm.flips - flips < 8) return;  // under 40 fps
    }
}

static void preload_worker(HDC dc, HGLRC rc) {
    profile_register_thread("shader load");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    if (!wglMakeCurrent(dc, rc)) {
        LOGE("OpenGL: shader load thread has no context");
        return;
    }
    int burst = 0;
    for (;;) {
        u64 ph;
        Preload* slot;
        {
            std::unique_lock<std::mutex> lk(g_pre_mtx);
            g_pre_cv.wait(lk, [] { return !g_pre_queue.empty(); });
            if (!burst) {
                lk.unlock();
                preload_wait_for_slack();
                burst = 8;
                continue;
            }
            burst -= burst > 0;
            ph = g_pre_queue.front();
            g_pre_queue.pop_front();
            slot = &g_preload[ph];
            if (slot->state != PRE_QUEUED) continue;  // the FIFO thread needed it first
            slot->state = PRE_LOADING;
        }
        const ManifestRecord& r = g_manifest[ph];
        bool ok = true;
        std::string log;
        GLuint prog = load_binary(ph);
        if (!prog) {  // kCacheVersion went up, or the driver changed
            std::vector<u32> ucode(512 * 4);
            std::copy(r.vp.begin(), r.vp.end(), ucode.begin() + r.vp_start * 4);
            VpInfo info;
            std::string vs = vp_to_glsl(ucode.data(), r.vp_start, &info);
            std::string fs = fp_to_glsl(r.fp.data(), r.key, nullptr);
            prog = build_program(vs, fs, &ok, &log);
            if (ok) save_binary(ph, prog, r.vp_outputs);
        }
        glFlush();  // (linked: the status query in both paths waits for that)
        {
            std::lock_guard<std::mutex> lk(g_pre_mtx);
            slot->prog = prog;
            slot->ok = ok;
            slot->state = PRE_DONE;
        }
        g_pre_cv.notify_all();
    }
}

static void preload_start() {
    g_run_start_us = host_time_us();
    if (FILE* f = fopen(manifest_name().c_str(), "rb")) {
        for (;;) {
            u32 h[13] = {};
            if (fread(h, 4, 12, f) != 12 || (h[0] != kManifestMagic && h[0] != kManifestMagic2)) break;  // (a run killed mid-write ends it)
            if (h[0] == kManifestMagic2 && fread(&h[12], 4, 1, f) != 1) break;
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
            if (fp_is_junk(r.fp.data(), h[5])) continue;  // (its fragment program is other data: not loaded ahead)
            g_manifest.emplace(ph, std::move(r));
        }
        fclose(f);
    }
    if (FILE* f = fopen(order_name().c_str(), "rb")) {
        u32 e[3];
        while (fread(e, sizeof(e), 1, f) == 1) {
            const u64 ph = (u64)e[1] << 32 | e[0];
            if (ph) g_order_last[ph] = (u32)g_order.size();
            g_order.push_back({ph, e[2]});
        }
        fclose(f);
    }
    if (getenv("GT6_NO_PRELOAD")) return;
    HDC dc;
    HGLRC rc;
    if (!create_shared_context(&dc, &rc)) return;
    std::thread(preload_worker, dc, rc).detach();
    g_preload_on = true;
    LOGI("OpenGL: %zu programs known from earlier runs", g_manifest.size());
}

// --precompile-one: every program on the list gets a binary this driver can load. (preload_start has read the list.)
// The driver builds one program at a time, and each has its own file: a folder is shared out between processes,
// each building the programs whose hash leaves remainder g_slice when divided by g_slices.
static u32 g_slice = 0, g_slices = 1;
void precompile_slice(u32 k, u32 n) {
    if (n > 1 && k < n) g_slice = k, g_slices = n;
}
void precompile_programs() {
    u32 done = 0, built = 0, failed = 0, total = 0;
    for (auto& kv : g_manifest) total += kv.first % g_slices == g_slice;
    precompile_progress(0, total);
    for (auto& kv : g_manifest) {
        if (kv.first % g_slices != g_slice) continue;
        const ManifestRecord& r = kv.second;
        GLuint prog = load_binary(kv.first);
        if (!prog) {
            std::vector<u32> ucode(512 * 4);
            std::copy(r.vp.begin(), r.vp.end(), ucode.begin() + r.vp_start * 4);
            VpInfo info;
            bool ok = true;
            std::string log;
            prog = build_program(vp_to_glsl(ucode.data(), r.vp_start, &info), fp_to_glsl(r.fp.data(), r.key, nullptr), &ok, &log);
            if (ok) {
                save_binary(kv.first, prog, r.vp_outputs);
                built++;
            } else {
                LOGE("precompile: program %016llx failed: %s", (unsigned long long)kv.first, log.c_str());
                failed++;
            }
        }
        if (prog) glDeleteProgram(prog);
        precompile_progress(++done, total);
    }
    LOGI("precompile: OpenGL, %u programs (part %u of %u), %u built, %u failed", total, g_slice + 1, g_slices, built, failed);
}

// A draw needs this program for the first time in this run: note it, and queue what came after it last time.
static void preload_predict(u64 ph) {
    if (FILE* f = fopen(order_name().c_str(), "ab")) {
        static bool started;
        const u32 ms = (u32)((host_time_us() - g_run_start_us) / 1000);
        if (!started) {
            const u32 mark[3] = {0, 0, 0};
            fwrite(mark, sizeof(mark), 1, f);
            started = true;
        }
        const u32 e[3] = {(u32)ph, (u32)(ph >> 32), ms};
        fwrite(e, sizeof(e), 1, f);
        fclose(f);
    }
    auto at = g_order_last.find(ph);
    if (at == g_order_last.end()) return;
    std::lock_guard<std::mutex> lk(g_pre_mtx);
    for (size_t i = at->second + 1; i < g_order.size() && g_order[i].ph; i++) {
        const u64 next = g_order[i].ph;
        if (g_manifest.count(next) && !g_prog_cache.count(next) && g_preload.emplace(next, Preload{}).second)
            g_pre_queue.push_back(next);
    }
    if (!g_pre_queue.empty()) g_pre_cv.notify_all();
}

// A program the loader has or is on. One it has not started is left to the caller, which needs it now.
static bool preload_take(u64 ph, Program* pr) {
    std::unique_lock<std::mutex> lk(g_pre_mtx);
    auto it = g_preload.find(ph);
    if (it == g_preload.end()) return false;
    Preload& p = it->second;
    if (p.state == PRE_QUEUED || p.state == PRE_TAKEN) {
        p.state = PRE_TAKEN;
        return false;
    }
    g_pre_cv.wait(lk, [&] { return p.state == PRE_DONE; });
    if (!p.ok) return false;  // (the caller builds it again and logs why it fails)
    const ManifestRecord& r = g_manifest[ph];
    pr->prog = p.prog;
    pr->vp_outputs = r.vp_outputs;
    pr->vp_inputs = r.vp_inputs;
    pr->ready = true;
    g_programs_preloaded++;
    return true;
}

static void manifest_append(u64 ph, u32 vp_start, u32 vp_instructions, u32 fp_addr, u32 fp_size, const FpKey& key,
                            u32 vp_outputs, u32 vp_inputs) {
    if (fp_is_junk(vm_ptr(fp_addr), fp_size)) return;  // drawn as before, but not kept for later runs
    if (!g_manifest_known.insert(ph).second) return;
    CreateDirectoryA(cache_dir(), nullptr);
    FILE* f = fopen(manifest_name().c_str(), "ab");
    if (!f) return;
    const u32 h[13] = {kManifestMagic2, (u32)ph, (u32)(ph >> 32), vp_start, vp_instructions * 4, fp_size, key.control,
                       key.tex_dims, key.tex_shadow, key.tex_unnorm, vp_outputs, vp_inputs, key.sprite};
    fwrite(h, sizeof(h), 1, f);
    fwrite(&g_vp_ucode[vp_start * 4], 4, vp_instructions * 4, f);
    fwrite(vm_ptr(fp_addr), 1, fp_size, f);
    fclose(f);
}

// Debug timing of the draw path (FIFO thread), reported by the status thread.
enum { P_PREP, P_RT, P_PROG, P_USE, P_STATE, P_TEX, P_VTX, P_DRAW, P_COUNT };
static u64 g_prof[P_COUNT], g_prof_draws, g_programs_built, g_skipped_draws, g_slow_draws;
static double g_slow_draw_us;

// vertex cache (see VCacheEntry): draws found / decoded; entries, and what they hold in GL buffers and
// copies of guest bytes
static u64 g_vcache_hits, g_vcache_misses, g_vcache_kept, g_vcache_bytes;

void draw_debug_stats() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    auto ms = [&](int i) { return g_prof[i] * 1000.0 / f.QuadPart; };
    LOGI("RSX draw path: %llu draws (%llu skipped), %llu new programs (%llu loaded ahead), %.0f MB hashed, %.0f "
         "MB uploaded; ms: prep %.0f, targets %.0f, program %.0f, constants %.0f, state %.0f, textures %.0f, vertices %.0f, "
         "draw %.0f (%llu slow draws, %.0f ms)",
         (unsigned long long)g_prof_draws, (unsigned long long)g_skipped_draws, (unsigned long long)g_programs_built,
         (unsigned long long)g_programs_preloaded, g_tex_hashed / 1048576.0, g_tex_uploaded / 1048576.0, ms(P_PREP), ms(P_RT), ms(P_PROG), ms(P_USE),
         ms(P_STATE), ms(P_TEX), ms(P_VTX), ms(P_DRAW), (unsigned long long)g_slow_draws, g_slow_draw_us / 1000);
    g_slow_draws = 0;
    g_slow_draw_us = 0;
    LOGI("  texture write-watch checks: %llu, %.0f ms; vertex cache: %llu hits, %llu decoded, %llu kept, %llu MB", (unsigned long long)g_tex_watch_calls,
         g_tex_watch_ticks * 1000.0 / f.QuadPart, (unsigned long long)g_vcache_hits, (unsigned long long)g_vcache_misses,
         (unsigned long long)g_vcache_kept, (unsigned long long)(g_vcache_bytes >> 20));
    g_vcache_hits = g_vcache_misses = 0;
    memset(g_prof, 0, sizeof(g_prof));
    g_prof_draws = g_programs_built = g_programs_preloaded = g_skipped_draws = g_tex_hashed = g_tex_uploaded = 0;
    g_tex_watch_ticks = g_tex_watch_calls = 0;
}

static GLuint get_program() {
    // vertex program: from start index to end bit
    u32 start = reg(0x1EA0);
    u32 n = 0;
    while (start + n < 512) {
        n++;
        if (g_vp_ucode[(start + n - 1) * 4 + 3] & 1) break;
    }
    u64 vh = fnv(&g_vp_ucode[start * 4], n * 16, start);
    // fragment program
    u32 sp = reg(0x08E4);
    u32 fp_addr = (sp & 3) == 2 ? rsx::io_to_ea(sp & ~3u) : rsx::LOCAL_BASE + (sp & ~3u);
    FpKey key;
    key.addr = fp_addr;
    key.control = reg(0x1D60);
    for (int u = 0; u < 16; u++) {
        u32 fmt = reg(0x1A04 + u * 32);
        u32 dim = (fmt >> 4) & 0xF;
        bool cube = (fmt >> 2) & 1;
        u32 code = cube ? 1 : dim == 3 ? 2 : dim == 1 ? 3 : 0;
        key.tex_dims |= code << (u * 2);
        u32 tf = (fmt >> 8) & 0x9F;
        bool depth_fmt = tf == 0x90 || tf == 0x91 || tf == 0x92 || tf == 0x93;
        u32 zfunc = reg(0x1A08 + u * 32) >> 28;
        if (depth_fmt && zfunc) key.tex_shadow |= 1u << u;
        if ((fmt >> 8) & 0x40) key.tex_unnorm |= 1u << u;  // CELL_GCM_TEXTURE_UN
    }
    // hash the fragment program's instructions together with the state the GLSL depends on; only the
    // texture units it samples count (stale formats on others would make needless new programs)
    u32 units = 0;
    u64 fh = fp_ucode_hash(vm_ptr(fp_addr), 0xcbf29ce484222325ull ^ key.control, nullptr, &units);
    u32 dims_mask = 0;
    for (int u = 0; u < 16; u++)
        if (units >> u & 1) dims_mask |= 3u << (u * 2);
    key.tex_dims &= dims_mask;
    key.tex_shadow &= units;
    key.tex_unnorm &= units;
    fh = (fh ^ ((u64)key.tex_dims << 32) ^ key.tex_shadow ^ ((u64)key.tex_unnorm << 48)) * 0x100000001b3ull;
    if (g_prim == 1 && (reg(0x1EE8) & 1)) {  // SET_POINT_SPRITE_CONTROL applies to points only
        key.sprite = reg(0x1EE8);
        fh = (fh ^ key.sprite) * 0x100000001b3ull;
        if ((key.sprite >> 1) & 3) {
            static int logged;
            if (logged++ < 3) LOGW("RSX: point sprite R mode %u not implemented", (key.sprite >> 1) & 3);
        }
    }
    // Debug: GT6_FP_PROBE=<GLSL expression> replaces out0 of the programs whose SET_SHADER_PROGRAM value is
    // in GT6_FP_PROBE_FP=<hex>[,<hex>...] or "all" (registers as h[n]/r[n], e.g. "vec4(h[4].www, 1.0)");
    // GT6_FP_PROBE=id paints each program in its own colour (logged once per program)
    static const char* probe = getenv("GT6_FP_PROBE");
    static const char* probe_sel = getenv("GT6_FP_PROBE_FP");
    static const bool probe_all = probe_sel && !strcmp(probe_sel, "all");
    static const std::vector<u32> probe_fps = parse_hex_list(probe_all ? nullptr : probe_sel);
    static const char* probe_surf = getenv("GT6_FP_PROBE_SURF");  // only draws into a <w>x<h> surface
    static u32 psw, psh;
    if (probe_surf && !psw) sscanf(probe_surf, "%ux%u", &psw, &psh);
    // (this draw's target size: the clip registers, as bind_render_targets reads them)
    bool probe_here = !probe_surf || ((reg(0x0200) & 0xFFFF) + (reg(0x0200) >> 16) == psw &&
                                      (reg(0x0204) & 0xFFFF) + (reg(0x0204) >> 16) == psh);
    if (probe && probe_here && (probe_all || std::find(probe_fps.begin(), probe_fps.end(), sp) != probe_fps.end())) {
        // GT6_FP_PROBE=idlum: red and green identify the program, blue is the brightness it wrote
        const bool idlum = !strcmp(probe, "idlum");
        if (idlum || !strcmp(probe, "id")) {
            static std::unordered_map<u32, std::string> ids;
            std::string& s = ids[sp];
            if (s.empty()) {
                u32 h = sp * 2654435761u;
                char b[160];
                if (idlum)
                    snprintf(b, sizeof(b), "vec4(%.3f, %.3f, clamp(dot(out0.rgb, vec3(0.3333)), 0.0, 1.0), 1.0)",
                             ((h >> 24) & 0xFF) / 255.0, ((h >> 16) & 0xFF) / 255.0);
                else
                    snprintf(b, sizeof(b), "vec4(%.3f, %.3f, %.3f, 1.0)", ((h >> 24) & 0xFF) / 255.0,
                             ((h >> 16) & 0xFF) / 255.0, ((h >> 8) & 0xFF) / 255.0);
                s = b;
                LOGI("probe id: fp %08x = rgb %02x %02x %02x", sp, (h >> 24) & 0xFF, (h >> 16) & 0xFF, (h >> 8) & 0xFF);
            }
            key.probe = s.c_str();
        } else {
            key.probe = probe;
        }
        // (the seed changes whenever probe programs are generated differently: binaries are cached)
        fh = (fh ^ fnv(key.probe, (u32)strlen(key.probe), 0x9e38)) * 0x100000001b3ull;
    }
    g_cur_prog_probe = key.probe != nullptr;
    g_cur_fp_addr = fp_addr;
    g_cur_fp_units = units;
    g_cur_fp_key = key;
    u64 ph = vh * 31 + fh;
    auto it = g_prog_cache.find(ph);
    if (it != g_prog_cache.end()) {
        Program& pr = it->second;
        if (!pr.ready) return 0;  // it failed to build
        g_cur_vp_outputs = pr.vp_outputs;
        g_cur_vp_inputs = pr.vp_inputs;
        return pr.prog;
    }
    Program& pr = g_prog_cache[ph];
    g_programs_built++;
    if (!key.probe) preload_predict(ph);
    if (g_preload_on && !key.probe && preload_take(ph, &pr)) {
        g_cur_vp_outputs = pr.vp_outputs;
        g_cur_vp_inputs = pr.vp_inputs;
        return pr.prog;
    }
    auto vi = g_vp_sources.find(vh);
    if (vi == g_vp_sources.end()) {
        VpInfo info;
        std::string src = vp_to_glsl(g_vp_ucode, start, &info);
        vi = g_vp_sources.emplace(vh, VpSource{std::move(src), info.outputs_written, info.inputs_read}).first;
    }
    pr.vp_outputs = vi->second.outputs;
    pr.vp_inputs = vi->second.inputs;
    u32 fp_size = 0;
    std::string fsrc = fp_to_glsl(vm_ptr(fp_addr), key, &fp_size);
    bool ok = true;
    std::string log;
    GLuint prog = load_binary(ph);
    if (!prog) {
        prog = build_program(vi->second.glsl, fsrc, &ok, &log);
        if (ok) save_binary(ph, prog, pr.vp_outputs);
    }
    program_built(ph, prog, ok, log, vi->second.glsl, fsrc);
    if (!pr.ready) return 0;
    if (!key.probe) manifest_append(ph, start, n, fp_addr, fp_size, key, pr.vp_outputs, pr.vp_inputs);
    g_cur_vp_outputs = pr.vp_outputs;
    g_cur_vp_inputs = pr.vp_inputs;
    return pr.prog;
}

// ---- vertex fetch -------------------------------------------------------------------------
static inline float half_to_float(u16 h) {
    u32 s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    u32 f;
    if (e == 0) {
        if (m == 0) f = s << 31;
        else {
            while (!(m & 0x400)) { m <<= 1; e--; }
            e++;
            m &= ~0x400u;
            f = (s << 31) | ((e + 112) << 23) | (m << 13);
        }
    } else if (e == 31) {
        f = (s << 31) | 0x7F800000 | (m << 13);
    } else {
        f = (s << 31) | ((e + 112) << 23) | (m << 13);
    }
    float r;
    memcpy(&r, &f, 4);
    return r;
}

// The element an array attribute reads for a vertex index: with a frequency above 1 (format bits 16-31),
// the index modulo it, or divided by it (SET_FREQUENCY_DIVIDER_OPERATION bit clear). GT6's SmoothMesh job
// draws instances this way, with attributes that repeat per instance.
static inline u32 attr_index(u32 v, u32 fmt, int a) {
    u32 f = fmt >> 16;
    if (f <= 1) return v;
    return (reg(0x1FC0) >> a & 1) ? v % f : v / f;
}

static u32 attr_elem_size(u32 type) {
    switch (type) {
    case 1: case 3: case 5: return 2;
    case 2: return 4;
    case 4: case 7: return 1;
    case 6: return 4;
    default: return 4;
    }
}

static void decode_attr(const u8* p, u32 type, u32 size, float* out) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    if (type == 6) {  // CMP: 11:11:10 signed normalized
        u32 v = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
        s32 x = (s32)(v << 21) >> 21, y = (s32)(v << 10) >> 21, z = (s32)v >> 22;
        out[0] = x / 1023.0f;
        out[1] = y / 1023.0f;
        out[2] = z / 511.0f;
        return;
    }
    for (u32 c = 0; c < size && c < 4; c++) {
        switch (type) {
        case 1: out[c] = (s16)(p[2 * c] << 8 | p[2 * c + 1]) / 32767.0f; break;
        case 2: {
            u32 v = (u32)p[4 * c] << 24 | (u32)p[4 * c + 1] << 16 | (u32)p[4 * c + 2] << 8 | p[4 * c + 3];
            memcpy(&out[c], &v, 4);
            break;
        }
        case 3: out[c] = half_to_float((u16)(p[2 * c] << 8 | p[2 * c + 1])); break;
        case 4: out[c] = p[c] / 255.0f; break;
        case 5: out[c] = (float)(s16)(p[2 * c] << 8 | p[2 * c + 1]); break;
        case 7: out[c] = (float)p[c]; break;
        }
    }
}

static std::vector<float> g_vdata;
// Vertex layout: only the attributes the vertex program reads, a vec4 each, packed in attribute order.
static int g_attr_slot[16];  // vec4 index within a vertex, -1 = not read
static u32 g_vstride;        // floats per vertex

static void layout_attrs() {
    // debug: GT6_ALLATTRS=1 decodes every attribute, =2 keeps the read ones at fixed slots
    static const int all = getenv("GT6_ALLATTRS") ? atoi(getenv("GT6_ALLATTRS")) : 0;
    u32 k = 0;
    for (int a = 0; a < 16; a++) g_attr_slot[a] = (all == 1 || (g_cur_vp_inputs >> a & 1)) ? (int)k++ : -1;
    if (all == 2) {
        for (int a = 0; a < 16; a++) g_attr_slot[a] = (g_cur_vp_inputs >> a & 1) ? a : -1;
        k = 16;
    }
    g_vstride = std::max(1u, k) * 4;
}

// Decode the attributes the vertex program reads for vertex indices [lo, hi] into g_vdata.
static void fetch_vertices(u32 lo, u32 hi) {
    layout_attrs();
    u32 n = hi - lo + 1, vs = g_vstride;
    g_vdata.resize((size_t)n * vs);
    u32 base_off = reg(0x1738);
    for (int a = 0; a < 16; a++) {
        if (g_attr_slot[a] < 0) continue;
        float* dst = &g_vdata[g_attr_slot[a] * 4];
        u32 fmt = reg(0x1740 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
        u32 off = reg(0x1680 + 4 * a);
        u32 ea = !size ? 0
                 : (off >> 31) ? rsx::io_to_ea((off & 0x7FFFFFFF) + base_off)
                               : rsx::LOCAL_BASE + (off & 0x7FFFFFFF) + base_off;
        // Debug (in the GT6_DRAWLOG frame): GT6_ATTR_LOG=<fp hex>[,...] logs where each attribute of those
        // programs' draws comes from, and how many vertices read as all-zero bytes
        static const char* alog = getenv("GT6_ATTR_LOG");
        if (alog && draw_logging()) {
            static const std::vector<u32> fps = parse_hex_list(alog);
            if (std::find(fps.begin(), fps.end(), reg(0x08E4)) != fps.end()) {
                if (!ea) {
                    LOGI("  attr a%d: constant %g %g %g %g (fmt %08x)", a, g_attr_cur[a][0], g_attr_cur[a][1],
                         g_attr_cur[a][2], g_attr_cur[a][3], fmt);
                } else {
                    u32 bytes = type == 6 ? 4 : attr_elem_size(type) * size, zero = 0;
                    for (u32 i = 0; i < n; i++) {
                        const u8* p = vm_ptr(ea + attr_index(lo + i, fmt, a) * stride);
                        bool z = true;
                        for (u32 b = 0; b < bytes; b++) z = z && !p[b];
                        zero += z;
                    }
                    LOGI("  attr a%d: array %08x type %u size %u stride %u, vertices %u..%u, %u all-zero", a, ea, type,
                         size, stride, lo, hi, zero);
                }
            }
        }
        if (!ea) {  // constant attribute: its current value
            for (u32 i = 0; i < n; i++) memcpy(dst + (size_t)i * vs, g_attr_cur[a], 16);
            continue;
        }
        if ((fmt >> 16) > 1 && stride) {
            for (u32 i = 0; i < n; i++)
                decode_attr(vm_ptr(ea + attr_index(lo + i, fmt, a) * stride), type, size, dst + (size_t)i * vs);
            continue;
        }
        const u8* src = vm_ptr(ea + lo * stride);
        if (type == 2 && size <= 4) {  // big-endian floats: the common case
            for (u32 i = 0; i < n; i++, src += stride) {
                float* o = dst + (size_t)i * vs;
                o[0] = o[1] = o[2] = 0.0f;
                o[3] = 1.0f;
                for (u32 c = 0; c < size; c++) {
                    u32 v;
                    memcpy(&v, src + 4 * c, 4);
                    v = _byteswap_ulong(v);
                    memcpy(&o[c], &v, 4);
                }
            }
            continue;
        }
        for (u32 i = 0; i < n; i++, src += stride) decode_attr(src, type, size, dst + (size_t)i * vs);
    }
}

// ---- decoded vertex cache --------------------------------------------------------------------------
// GT6 draws most of its geometry (the track) from the same memory every frame. A draw's decoded
// vertices and indices stay in GL buffers, found again by what selects them (layout, index source,
// ranges, constant attribute values: compared in full, not just hashed) and used while the guest
// bytes they were decoded from are unchanged: those are compared byte for byte on every use, so a
// change made by any writer (CPU, SPU or GPU) is seen. GT6_NO_VCACHE=1 decodes every draw as before;
// GT6_VCACHE_VERIFY=1 decodes anyway and checks the cached copy against it.
struct VCacheEntry {
    std::vector<u32> key;
    GLuint vbo = 0, ibo = 0;
    u32 n_idx = 0, lo = 0, hi = 0;
    std::vector<std::pair<u32, std::vector<u8>>> src;  // guest address and the bytes decoded from
    u64 last_flip = 0, vbo_bytes = 0;
    std::vector<float> vdata;  // (GT6_VCACHE_VERIFY only)
    std::vector<u32> idx;
};
static std::unordered_map<u64, VCacheEntry> g_vcache;

static u64 vcache_entry_bytes(const VCacheEntry& e) {
    u64 n = e.vbo_bytes;
    for (auto& s : e.src) n += s.second.size();
    return n;
}

static bool vcache_on() {
    static const bool off = getenv("GT6_NO_VCACHE") != nullptr || getenv("GT6_ALLATTRS") != nullptr ||
                            getenv("GT6_DRAWDUMP") != nullptr || getenv("GT6_ATTR_LOG") != nullptr;
    return !off;
}

// What selects a draw's decoded data, besides the bytes it is decoded from.
static void vcache_key(std::vector<u32>& k, u32 base_index) {
    k.clear();
    k.insert(k.end(), {g_cur_vp_inputs, reg(0x1738), base_index, reg(0x1DAC), reg(0x1DB0), (u32)g_indexed, g_prim, reg(0x1FC0)});
    if (g_indexed) k.insert(k.end(), {reg(0x181C), reg(0x1820)});
    for (int a = 0; a < 16; a++) {
        if (!(g_cur_vp_inputs >> a & 1)) continue;
        u32 fmt = reg(0x1740 + 4 * a);
        k.insert(k.end(), {(u32)a, fmt, reg(0x1680 + 4 * a)});
        if (!((fmt >> 4) & 0xF))  // a constant attribute: its value is part of the decoded vertices
            for (int c = 0; c < 4; c++) {
                u32 v;
                memcpy(&v, &g_attr_cur[a][c], 4);
                k.push_back(v);
            }
    }
    for (auto& r : g_ranges) k.insert(k.end(), {r.first, r.count});
}

static u64 vcache_hash(const std::vector<u32>& k) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 v : k) h = (h ^ v) * 0x100000001b3ull;
    return h;
}

// The guest memory a draw's decode reads: its indices and the vertex range of every array attribute
// (overlapping ranges merged).
static void vcache_sources(std::vector<std::pair<u32, u32>>& out, u32 lo, u32 hi) {
    out.clear();
    if (g_indexed) {
        u32 ia = reg(0x181C), idma = reg(0x1820);
        u32 ea = (idma & 0xF) ? rsx::io_to_ea(ia) : rsx::LOCAL_BASE + ia;
        u32 isz = (idma >> 4) & 1 ? 2 : 4;
        for (auto& r : g_ranges) out.push_back({ea + r.first * isz, ea + (r.first + r.count) * isz});
    }
    u32 base_off = reg(0x1738);
    for (int a = 0; a < 16; a++) {
        if (g_attr_slot[a] < 0) continue;
        u32 fmt = reg(0x1740 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
        if (!size) continue;
        u32 off = reg(0x1680 + 4 * a);
        u32 ea = (off >> 31) ? rsx::io_to_ea((off & 0x7FFFFFFF) + base_off) : rsx::LOCAL_BASE + (off & 0x7FFFFFFF) + base_off;
        u32 bytes = type == 6 ? 4 : attr_elem_size(type) * size;
        u32 first = lo, last = hi, f = fmt >> 16;
        if (f > 1 && stride) {  // (see attr_index)
            if (!(reg(0x1FC0) >> a & 1)) first = lo / f, last = hi / f;
            else if (hi >= f) first = 0, last = f - 1;
        }
        out.push_back({ea + first * stride, ea + last * stride + bytes});
    }
    std::sort(out.begin(), out.end());
    size_t n = 0;
    for (size_t i = 0; i < out.size(); i++) {
        if (n && out[i].first <= out[n - 1].second) out[n - 1].second = std::max(out[n - 1].second, out[i].second);
        else out[n++] = out[i];
    }
    out.resize(n);
}

// A cached decode that still matches guest memory, or null.
static VCacheEntry* vcache_find(const std::vector<u32>& key, u64 h) {
    auto it = g_vcache.find(h);
    if (it == g_vcache.end() || it->second.key != key) return nullptr;
    VCacheEntry& e = it->second;
    for (auto& s : e.src)
        if (!vm::is_committed(s.first, (u32)s.second.size()) || memcmp(vm_ptr(s.first), s.second.data(), s.second.size()) != 0)
            return nullptr;
    e.last_flip = rsx::g_gcm.flips;
    return &e;
}

// A decode is kept once the same draw has come with the same bytes before. Vertices written anew for
// each draw (per-frame buffers, data rewritten in place) stay on the streaming path: giving each of
// them GL buffers and a copy of its bytes cost the menu its 60 fps. Direct-mapped; a collision only
// delays keeping a draw.
static bool vcache_admit(u64 h, u32 lo, u32 hi) {
    struct Seen {
        u64 key, bytes;
    };
    static Seen seen[1 << 16];
    static std::vector<std::pair<u32, u32>> ranges;
    vcache_sources(ranges, lo, hi);
    u64 bytes = 0xcbf29ce484222325ull;
    for (auto& r : ranges) {
        if (!vm::is_committed(r.first, r.second - r.first)) return false;
        bytes = (bytes ^ mem_hash(vm_ptr(r.first), r.second - r.first)) * 0x100000001b3ull;
    }
    Seen& s = seen[h & 0xFFFF];
    const bool again = s.key == h && s.bytes == bytes;
    s.key = h;
    s.bytes = bytes;
    return again;
}

// Entries unused for 10 s give their buffers back: a slice of the table per flip, the whole of it in
// about that time, so this never adds up to a hitch.
static void vcache_sweep() {
    static u64 last;
    const u64 flip = rsx::g_gcm.flips;
    if (flip == last) return;
    last = flip;
    static size_t bucket;
    static std::vector<u64> dead;
    dead.clear();
    const size_t buckets = g_vcache.bucket_count();
    if (!buckets) return;
    for (size_t n = buckets / 600 + 1; n; n--, bucket++) {
        if (bucket >= buckets) bucket = 0;
        for (auto it = g_vcache.begin(bucket); it != g_vcache.end(bucket); ++it)
            if (it->second.last_flip + 600 < flip) dead.push_back(it->first);
    }
    for (u64 k : dead) {
        auto it = g_vcache.find(k);
        g_vcache_bytes -= vcache_entry_bytes(it->second);
        glDeleteBuffers(1, &it->second.vbo);
        glDeleteBuffers(1, &it->second.ibo);
        g_vcache.erase(it);
    }
    g_vcache_kept = g_vcache.size();
}

// Keep this draw's decode (g_vdata, idx) for the next draws like it.
static VCacheEntry* vcache_store(std::vector<u32>&& key, u64 h, u32 lo, u32 hi, const std::vector<u32>& idx) {
    VCacheEntry& e = g_vcache[h];
    if (!e.vbo) {
        glGenBuffers(1, &e.vbo);
        glGenBuffers(1, &e.ibo);
    }
    g_vcache_bytes -= vcache_entry_bytes(e);
    e.key = std::move(key);
    e.lo = lo;
    e.hi = hi;
    e.n_idx = (u32)idx.size();
    e.last_flip = rsx::g_gcm.flips;
    static std::vector<std::pair<u32, u32>> ranges;
    vcache_sources(ranges, lo, hi);
    e.src.resize(ranges.size());
    for (size_t i = 0; i < ranges.size(); i++) {
        e.src[i].first = ranges[i].first;
        e.src[i].second.assign(vm_ptr(ranges[i].first), vm_ptr(ranges[i].first) + (ranges[i].second - ranges[i].first));
    }
    glBindBuffer(GL_ARRAY_BUFFER, e.vbo);
    glBufferData(GL_ARRAY_BUFFER, g_vdata.size() * 4, g_vdata.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, e.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, idx.size() * 4, idx.data(), GL_STATIC_DRAW);
    e.vbo_bytes = (u64)g_vdata.size() * 4 + (u64)idx.size() * 4;
    g_vcache_bytes += vcache_entry_bytes(e);
    static const bool verify = getenv("GT6_VCACHE_VERIFY") != nullptr;
    if (verify) {
        e.vdata = g_vdata;
        e.idx = idx;
    }
    return &e;
}

// Inline arrays: interleaved attributes in attribute order, each vertex packed.
static u32 fetch_inline() {
    u32 vsize = 0;
    for (int a = 0; a < 16; a++) {
        u32 fmt = reg(0x1740 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF;
        if (size) vsize += (type == 6 ? 4 : attr_elem_size(type) * size + 3) & ~3u;
    }
    if (!vsize) return 0;
    std::vector<u8> bytes(g_inline.size() * 4);
    for (size_t i = 0; i < g_inline.size(); i++) {
        u32 w = g_inline[i];
        bytes[4 * i] = (u8)(w >> 24); bytes[4 * i + 1] = (u8)(w >> 16); bytes[4 * i + 2] = (u8)(w >> 8); bytes[4 * i + 3] = (u8)w;
    }
    u32 n = (u32)(bytes.size() / vsize);
    layout_attrs();
    u32 vs = g_vstride;
    g_vdata.assign((size_t)n * vs, 0.0f);
    for (u32 v = 0; v < n; v++) {
        u32 pos = v * vsize;
        for (int a = 0; a < 16; a++) {
            u32 fmt = reg(0x1740 + 4 * a);
            u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF;
            float* o = g_attr_slot[a] >= 0 ? &g_vdata[(size_t)v * vs + g_attr_slot[a] * 4] : nullptr;
            if (!size) {
                if (o) memcpy(o, g_attr_cur[a], 16);
                continue;
            }
            if (o) decode_attr(&bytes[pos], type, size, o);
            pos += (type == 6 ? 4 : attr_elem_size(type) * size + 3) & ~3u;
        }
    }
    return n;
}

// Immediate-mode vertices: the attributes the vertex program reads, as they were when each was emitted.
static u32 fetch_immediate() {
    layout_attrs();
    u32 n = (u32)(g_imm_verts.size() / 64), vs = g_vstride;
    g_vdata.assign((size_t)n * vs, 0.0f);
    for (u32 v = 0; v < n; v++)
        for (int a = 0; a < 16; a++)
            if (g_attr_slot[a] >= 0) memcpy(&g_vdata[(size_t)v * vs + g_attr_slot[a] * 4], &g_imm_verts[(size_t)v * 64 + a * 4], 16);
    return n;
}

// ---- GL state ------------------------------------------------------------------------------
static GLenum blend_eq(u32 e) {
    switch (e) {
    case 0x8006: case 0x8007: case 0x8008: case 0x800A: case 0x800B: return e;
    case 0xF005: return GL_FUNC_ADD;   // ADD_SIGNED
    case 0xF006: return GL_FUNC_REVERSE_SUBTRACT;
    case 0xF007: return GL_FUNC_SUBTRACT;
    default: return GL_FUNC_ADD;
    }
}

static float g_wide_mirror_squeeze = 1.0f;  // this draw is the mirror's picture on a wide screen (see bind_textures)
static void apply_state() {
    const float rs = g_state.scale;  // viewport and scissor in the target's pixels; the rest stays in guest pixels
    const s32 vw = res_px(rs, g_state.surface_w);
    s32 race_x, race_y, race_w = vw, race_h = res_px(rs, g_state.surface_h);
    const float squeeze = wide_draw_squeeze(g_state.surface_w, g_state.surface_h, g_state.depth_surface != nullptr, reg(0x0A00), reg(0x0A04), g_cur_fp_units, reg(0x0324), reg(0x08C0), reg(0x08C4));
    g_wide_mirror_squeeze = wide_is_mirror_picture(g_state.surface_w, g_state.surface_h, g_state.depth_surface != nullptr, reg(0x0A00), reg(0x0A04)) ? squeeze : 1.0f;
    g_wide_edges = squeeze != 1.0f && g_wide_mirror_squeeze == 1.0f && wide_hud_edges_on() ? squeeze : 0.0f;
    race_viewport(rs, g_wide_edges != 0.0f ? 1.0f : squeeze, reg(0x0A00), reg(0x0A04), race_x, race_y, race_w, race_h);
    glViewport(race_x, race_y, race_w, race_h);
    u32 sh = reg(0x08C0), sv = reg(0x08C4);
    glEnable(GL_SCISSOR_TEST);
    u32 sw = sh >> 16, shh = sv >> 16;
    s32 sc_x0 = 0, sc_x1 = vw;
    if (sw && shh) sc_x0 = res_px(rs, sh & 0xFFFF), sc_x1 = res_px(rs, (sh & 0xFFFF) + sw);
    if (squeeze != 1.0f) {
        if (g_wide_edges != 0.0f) {
            float fx0 = sc_x0 / rs, fx1 = sc_x1 / rs;
            wide_hud_edges_scissor(squeeze, shh ? (float)(sv & 0xFFFF) : 0.0f, shh ? (float)((sv & 0xFFFF) + shh) : (float)g_state.surface_h, &fx0, &fx1);
            sc_x0 = (s32)(fx0 * rs + 0.5f);
            sc_x1 = (s32)(fx1 * rs + 0.5f);
        } else {
            wide_hud_x(squeeze, rs, sc_x0);
            wide_hud_x(squeeze, rs, sc_x1);
        }
    }
    if (!sw || !shh) glScissor(sc_x0, 0, sc_x1 - sc_x0, res_px(rs, g_state.surface_h));
    else glScissor(sc_x0, res_px(rs, sv & 0xFFFF), sc_x1 - sc_x0, res_px(rs, (sv & 0xFFFF) + shh) - res_px(rs, sv & 0xFFFF));
    // blending
    u32 blend = reg(0x0310), blend_mrt = reg(0x036C);
    u32 sf = reg(0x0314), df = reg(0x0318), eq = reg(0x0320);
    for (int i = 0; i < 4; i++) {
        bool en = i == 0 ? blend != 0 : ((blend_mrt >> i) & 1);
        if (en) glEnablei(GL_BLEND, i);
        else glDisablei(GL_BLEND, i);
    }
    glBlendFuncSeparate(sf & 0xFFFF, df & 0xFFFF, sf >> 16, df >> 16);
    glBlendEquationSeparate(blend_eq(eq & 0xFFFF), blend_eq(eq >> 16));
    u32 bc = reg(0x031C);
    glBlendColor(((bc >> 16) & 0xFF) / 255.0f, ((bc >> 8) & 0xFF) / 255.0f, (bc & 0xFF) / 255.0f, (bc >> 24) / 255.0f);
    // color masks
    u32 cm = reg(0x0324), cm_mrt = reg(0x0370);
    for (int i = 0; i < 4; i++) {
        u32 m = i == 0 ? cm : (cm_mrt >> (4 * i)) & 0xF;
        if (i == 0) glColorMaski(0, (m >> 16) & 0xFF, (m >> 8) & 0xFF, m & 0xFF, (m >> 24) & 0xFF);
        else glColorMaski(i, (m >> 1) & 1, (m >> 2) & 1, (m >> 3) & 1, m & 1);
    }
    // depth
    // debug: GT6_NODEPTH=<seconds>: no depth test from that run time on
    static const char* nd = getenv("GT6_NODEPTH");
    static const u64 nd_start = host_time_us();
    bool nodepth = nd && host_time_us() - nd_start >= (u64)(atof(nd) * 1e6);
    if (reg(0x0A74) && g_state.depth_fmt && !nodepth) glEnable(GL_DEPTH_TEST);
    else glDisable(GL_DEPTH_TEST);
    glDepthFunc(reg(0x0A6C) ? reg(0x0A6C) : GL_LESS);
    glDepthMask(reg(0x0A70) ? GL_TRUE : GL_FALSE);
    // stencil
    if (reg(0x0328) && g_state.depth_fmt == 2) {
        glEnable(GL_STENCIL_TEST);
        glStencilFuncSeparate(GL_FRONT, reg(0x0330), reg(0x0334) & 0xFF, reg(0x0338) & 0xFF);
        glStencilOpSeparate(GL_FRONT, reg(0x033C), reg(0x0340), reg(0x0344));
        glStencilMaskSeparate(GL_FRONT, reg(0x032C) & 0xFF);
        if (reg(0x0348)) {
            glStencilFuncSeparate(GL_BACK, reg(0x0350), reg(0x0354) & 0xFF, reg(0x0358) & 0xFF);
            glStencilOpSeparate(GL_BACK, reg(0x035C), reg(0x0360), reg(0x0364));
            glStencilMaskSeparate(GL_BACK, reg(0x034C) & 0xFF);
        } else {
            glStencilFuncSeparate(GL_BACK, reg(0x0330), reg(0x0334) & 0xFF, reg(0x0338) & 0xFF);
            glStencilOpSeparate(GL_BACK, reg(0x033C), reg(0x0340), reg(0x0344));
            glStencilMaskSeparate(GL_BACK, reg(0x032C) & 0xFF);
        }
    } else {
        glDisable(GL_STENCIL_TEST);
    }
    // culling
    // SET_ZMIN_MAX_CONTROL: bit 0 clips at near/far, bit 4 clamps depth. GT6 turns clipping off for
    // the track (its vertex programs compute their own depth), which GL does with depth clamping.
    {
        u32 zc = zminmax_control();
        if (!(zc & 1) || (zc & 0x10)) glEnable(GL_DEPTH_CLAMP);
        else glDisable(GL_DEPTH_CLAMP);
    }
    static const char* nc = getenv("GT6_NOCULL");  // debug: no face culling from that run time on
    static const u64 nc_start = host_time_us();
    if (reg(0x183C) && !(nc && host_time_us() - nc_start >= (u64)(atof(nc) * 1e6))) {
        glEnable(GL_CULL_FACE);
        glCullFace(reg(0x1830) ? reg(0x1830) : GL_BACK);
    } else {
        glDisable(GL_CULL_FACE);
    }
    // RSX rows are kept top-first, which mirrors the image for GL and flips the winding it sees
    static const bool flipwind = getenv("GT6_FLIPWIND") != nullptr;  // debug
    glFrontFace((reg(0x1834) == 0x900) != flipwind ? GL_CCW : GL_CW);
    // polygon offset
    if (reg(0x0A68)) {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset(regf(0x0A78) * rs, regf(0x0A7C));  // (its slope is per target pixel)
    } else {
        glDisable(GL_POLYGON_OFFSET_FILL);
    }
    glEnable(GL_PROGRAM_POINT_SIZE);
    // uniforms
    glBindBuffer(GL_UNIFORM_BUFFER, g_ubo_vc);
    glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(g_vp_consts), g_vp_consts);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, g_ubo_vc);
    struct {
        float scale[4], offset[4], surf[4];
        u32 bools[4];
        float misc[4];
    } vs;
    for (int c = 0; c < 4; c++) {
        vs.scale[c] = regf(0x0A30 + 4 * c);
        vs.offset[c] = regf(0x0A20 + 4 * c);
    }
    vs.surf[0] = (float)g_state.surface_w;
    vs.surf[1] = (float)g_state.surface_h;
    {  // window z = z * scale + w * offset, as a position in the depth range SET_CLIP_MIN/MAX
        const float cmin = regf(0x0394), cmax = regf(0x0398), range = cmax - cmin;
        static float set_min = -1, set_max = -1;
        if (cmin != set_min || cmax != set_max) {
            glDepthRangef(cmin, cmax);
            set_min = cmin;
            set_max = cmax;
        }
        vs.surf[2] = range != 0 ? regf(0x0A38) / range : 0;
        vs.surf[3] = range != 0 ? (regf(0x0A28) - cmin) / range : 0;
    }
    vs.bools[0] = reg(0x1FFC);
    vs.bools[1] = vs.bools[3] = 0;
    // points: the size comes from the program when per-vertex point size is on and its output is routed
    vs.bools[2] = reg(0x1EE4) != 0 && (reg(0x1FF4) >> 5 & 1);
    vs.misc[0] = regf(0x1EE0) > 0 ? regf(0x1EE0) : 1.0f;
    vs.misc[1] = rs;  // point sizes
    {  // wide screens: the race view's squeeze (res_passes.h)
        const float k = wide_scene_squeeze(g_state.surface_w, g_state.surface_h, g_state.depth_fmt != 0, g_state.color_targets);
        vs.misc[2] = k != 1.0f ? k : 0.0f;
        vs.misc[3] = WIDE_HUD_MIDDLE;
        if (g_wide_edges != 0.0f) {  // HUD at the screen edges (res_passes.h): no 3D squeeze, misc.w = -k
            vs.misc[2] = 0.0f;
            vs.misc[3] = -g_wide_edges;
        }
    }
    glBindBuffer(GL_UNIFORM_BUFFER, g_ubo_vs);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(vs), &vs, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 1, g_ubo_vs);
    struct {
        float alpha_ref[4];
        u32 flags[4];
        float wpos_xf[4];  // WPOS y = y * [0] + [1], x and y + [2]
    } fs;
    fs.alpha_ref[0] = (reg(0x030C) & 0xFF) / 255.0f;
    fs.alpha_ref[1] = fs.alpha_ref[2] = fs.alpha_ref[3] = 0;
    fs.flags[0] = reg(0x0304);
    fs.flags[1] = reg(0x0308);
    fs.flags[2] = (g_cur_vp_outputs & 0x18) ? 1 : 0;  // the vertex program writes back-face colors
    // SET_ANTI_ALIASING_CONTROL: bit 4 alpha to coverage, bit 8 alpha to one (GT6 sets them with the targets
    // single-sampled, on its wire fences and crowds)
    static const bool no_a2c = getenv("GT6_NO_A2C") != nullptr;  // debug
    u32 aa = no_a2c ? 0 : reg(0x1D7C);
    fs.flags[3] = ((aa >> 4) & 1) | (((aa >> 8) & 1) << 1);
    // SET_SHADER_PACKER (0x1FEC) non-zero: colour outputs are written sRGB-encoded. It is a conversion into
    // 8-bit channels; float targets (W16Z16Y16X16, W32Z32Y32X32, X32) keep their values.
    static const bool no_srgb = getenv("GT6_NO_SRGB_OUT") != nullptr;  // debug: the old (linear) output
    if (reg(0x1FEC) && !no_srgb) {
        u32 cfmt = reg(0x0208) & 0x1F;
        if (cfmt < 0xB || cfmt > 0xD) {
            fs.flags[3] |= 4;
        } else {
            static bool logged;
            if (!logged) {
                logged = true;
                LOGI("sRGB output requested on a float colour target (format %x): left linear", cfmt);
            }
        }
    }
    // SET_SHADER_WINDOW: height (bits 0-11), origin (12-15: 0 top, 1 bottom), pixel centres (16-19: 0 half,
    // 1 integer). GT6's post passes use the bottom origin (e.g. the sun glow reads its target at -WPOS.y).
    static const bool no_wpos_origin = getenv("GT6_NO_WPOS_ORIGIN") != nullptr;  // debug: the old behaviour
    u32 win = no_wpos_origin ? 0 : reg(0x1D88);
    bool bottom = ((win >> 12) & 0xF) == 1;
    fs.wpos_xf[0] = bottom ? -1.0f : 1.0f;
    fs.wpos_xf[1] = bottom ? (float)(win & 0xFFF) : 0.0f;
    fs.wpos_xf[2] = ((win >> 16) & 0xF) == 1 ? -0.5f : 0.0f;
    fs.wpos_xf[3] = 1.0f / rs;  // WPOS is in guest pixels
    glBindBuffer(GL_UNIFORM_BUFFER, g_ubo_fs);
    glBufferData(GL_UNIFORM_BUFFER, sizeof(fs), &fs, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 2, g_ubo_fs);
}

// The current draw samples one of its own targets. The RSX reads memory; in GL that needs a barrier.
// (GT6's mip and border passes read what the previous draw wrote to the same surface.)
static bool g_draw_feedback;

static void bind_textures() {
    g_draw_feedback = false;
    // only the units the fragment program samples: the others keep whatever they had
    for (int u = 0; u < 16; u++) {
        g_tex_scale[u][0] = g_tex_scale[u][1] = 1.0f;
        g_tex_scale[u][3] = 1.0f;  // (a scaled render target: for coordinates in guest texels)
        g_tex_clamp[u][0] = g_tex_clamp[u][1] = -1e30f;
        g_tex_clamp[u][2] = g_tex_clamp[u][3] = 1e30f;
        static const bool all = getenv("GT6_ALLUNITS") != nullptr;
        if (!all && !(g_cur_fp_units >> u & 1)) continue;
        static const bool no_gamma = getenv("GT6_NOGAMMA") != nullptr;  // debug: ignore texture gamma
        g_tex_scale[u][2] = no_gamma ? 0.0f : (float)((reg(0x1A08 + u * 32) >> 20) & 0xF);  // sRGB channels
        glActiveTexture(GL_TEXTURE0 + u);
        if (reg(0x1A0C + u * 32) >> 31) {
            const GLuint tex = texture_bind(u, false, nullptr, nullptr);
            g_draw_feedback = g_draw_feedback || (tex && texture_is_attached(tex));
            if (tex && g_wide_mirror_squeeze != 1.0f && texture_is_attached(tex)) {
                // The mirror's picture keeps the 3D view in its corners, read over its full 480 columns: it reads a copy with
                // what is really behind its narrower place on a wide screen there.
                static GLuint copy;
                static s32 copy_w, copy_h;
                const float rs = g_state.scale;
                const s32 w = res_px(rs, g_state.surface_w), h = res_px(rs, g_state.surface_h);
                if (!copy || copy_w != w || copy_h != h) {
                    if (copy) glDeleteTextures(1, &copy);
                    glGenTextures(1, &copy);
                    glBindTexture(GL_TEXTURE_2D, copy);
                    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
                    copy_w = w;
                    copy_h = h;
                }
                s32 x0 = res_px(rs, 400), x1 = res_px(rs, 880), sx0 = x0, sx1 = x1;
                wide_hud_x(g_wide_mirror_squeeze, rs, sx0);
                wide_hud_x(g_wide_mirror_squeeze, rs, sx1);
                const s32 y0 = res_px(rs, 35), y1 = res_px(rs, 134);
                scaled_blit(tex, sx0, y0, sx1, y1, copy, GL_TEXTURE_2D, 0, x0, y0, x1, y1);
                glActiveTexture(GL_TEXTURE0 + u);
                glBindTexture(GL_TEXTURE_2D, copy);
            }
        } else {
            glBindTexture(GL_TEXTURE_2D, 0);
            glBindTexture(GL_TEXTURE_CUBE_MAP, 0);
            glBindTexture(GL_TEXTURE_3D, 0);
        }
    }
    glActiveTexture(GL_TEXTURE0);
    static GLuint ubo;
    if (!ubo) glGenBuffers(1, &ubo);
    glBindBuffer(GL_UNIFORM_BUFFER, ubo);
    static float block[32][4];  // TexScale: tex_scale[16], tex_clamp[16]
    memcpy(block, g_tex_scale, sizeof(g_tex_scale));
    memcpy(block[16], g_tex_clamp, sizeof(g_tex_clamp));
    glBufferData(GL_UNIFORM_BUFFER, sizeof(block), block, GL_STREAM_DRAW);
    glBindBufferBase(GL_UNIFORM_BUFFER, 3, ubo);
}

// RSX primitive -> GL primitive, with index expansion for quads / quad strips / polygons.
static GLenum gl_prim(u32 p) {
    switch (p) {
    case 1: return GL_POINTS;
    case 2: return GL_LINES;
    case 3: return GL_LINE_LOOP;
    case 4: return GL_LINE_STRIP;
    case 5: return GL_TRIANGLES;
    case 6: return GL_TRIANGLE_STRIP;
    case 7: return GL_TRIANGLE_FAN;
    case 8: case 9: return GL_TRIANGLES;
    case 10: return GL_TRIANGLE_FAN;
    default: return GL_TRIANGLES;
    }
}
static void expand_quads(std::vector<u32>& idx, u32 prim) {
    std::vector<u32> out;
    if (prim == 8) {
        for (size_t i = 0; i + 3 < idx.size(); i += 4) {
            u32 a = idx[i], b = idx[i + 1], c = idx[i + 2], d = idx[i + 3];
            out.insert(out.end(), {a, b, c, a, c, d});
        }
    } else if (prim == 9) {
        for (size_t i = 0; i + 3 < idx.size(); i += 2) {
            u32 a = idx[i], b = idx[i + 1], c = idx[i + 2], d = idx[i + 3];
            out.insert(out.end(), {a, b, d, a, d, c});
        }
    }
    idx.swap(out);
}

// ---- debug: draw bundles -------------------------------------------------------------------------
// GT6_DRAWDUMP=[f]<first>[:<count>] picks draws (f: numbered from the start of the GT6_DRAWLOG frame).
// GT6_DUMP_FP=<hex>[,<hex>...] keeps only draws with those SET_SHADER_PROGRAM values (two of each),
// GT6_DUMP_FP=each the first draw of every fragment program. Into GT6_DUMP_DIR go, per draw:
// draw_<n>.txt (state, texture units, vertex arrays with raw bytes, constants, register file),
// draw_<n>_vp.glsl / _fp.glsl (GLSL and microcode), draw_<n>_after.png (color target 0, alpha in
// _a.png; _before too with GT6_DUMP_BEFORE) and the textures it samples, as GL holds them (_gl.png, value ranges in the .txt)
// and as guest memory holds them (.raw, level 0). Render-target textures are saved per draw.
static std::vector<u32> parse_hex_list(const char* s) {
    std::vector<u32> v;
    while (s && *s) {
        char* e;
        u32 x = (u32)strtoul(s, &e, 16);
        if (e == s) break;
        v.push_back(x);
        s = *e ? e + 1 : e;
    }
    return v;
}

// GT6_DRAWDUMP=a: any draw from the GT6_DRAWLOG frame on (with GT6_DUMP_FP); GT6_DUMP_SURF=<w>x<h> keeps
// only draws into a surface of that size.
static bool dump_selected(u32 n) {
    static const char* spec = getenv("GT6_DRAWDUMP");
    if (!spec) return false;
    static const bool any = spec[0] == 'a';
    static u32 first = (u32)strtoul(spec + (spec[0] == 'f'), nullptr, 10);
    static u32 count = strchr(spec, ':') ? (u32)strtoul(strchr(spec, ':') + 1, nullptr, 10) : 4;
    if (any ? g_drawlog_frame == ~0ull || rsx::g_gcm.flips < g_drawlog_frame : n < first || n - first >= count) return false;
    static const char* surf = getenv("GT6_DUMP_SURF");
    static u32 sw, sh;
    if (surf && !sw) sscanf(surf, "%ux%u", &sw, &sh);
    if (surf && (g_state.surface_w != sw || g_state.surface_h != sh)) return false;
    // GT6_DUMP_T0=<hex>: only draws whose texture unit 0 is that size (the image rect register, w << 16 | h)
    static const char* t0sel = getenv("GT6_DUMP_T0");
    if (t0sel && reg(0x1A18) != (u32)strtoul(t0sel, nullptr, 16)) return false;
    static const char* fpsel = getenv("GT6_DUMP_FP");
    if (!fpsel) return true;
    static const bool each = !strcmp(fpsel, "each");
    static const std::vector<u32> fps = parse_hex_list(each ? nullptr : fpsel);
    static std::unordered_map<u32, int> shown;
    u32 sp = reg(0x08E4);
    if (!each && std::find(fps.begin(), fps.end(), sp) == fps.end()) return false;
    return shown[sp]++ < (each ? 1 : 2);
}

static u32 tex_level0_bytes(u32 code, u32 w, u32 h, u32 pitch) {
    u32 base = code & 0x9F;
    if (base == 0x86) return ((w + 3) / 4) * ((h + 3) / 4) * 8;
    if (base == 0x87 || base == 0x88) return ((w + 3) / 4) * ((h + 3) / 4) * 16;
    if ((code & 0x20) && pitch) return pitch * h;
    u32 bpp = 4;
    switch (base) {
    case 0x81: bpp = 1; break;
    case 0x82: case 0x83: case 0x84: case 0x8B: case 0x8F: case 0x92: case 0x93: case 0x94: case 0x97: case 0x98:
    case 0x99: case 0x9D: bpp = 2; break;
    case 0x9A: bpp = 8; break;
    case 0x9B: bpp = 16; break;
    }
    return w * h * bpp;
}

// Color target 0 of the draw framebuffer as <stem>.png and <stem>_a.png (alpha).
static void dump_target(const std::string& stem) {
    static const bool no_target = getenv("GT6_DUMP_NOTARGET") != nullptr;  // debug: textures and text only
    u32 w = g_state.surface_w, h = g_state.surface_h;
    if ((!g_state.color_targets && !g_state.depth_fmt) || !w || !h || no_target) return;
    GLint dfb = 0, rfb = 0;
    glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
    glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, dfb);
    glReadBuffer(g_state.color_targets ? GL_COLOR_ATTACHMENT0 : GL_NONE);  // (depth-only passes: just _z)
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    std::vector<u8> px((size_t)w * h * 4);
    if (g_state.color_targets) glReadPixels(0, 0, w, h, GL_BGRA, GL_UNSIGNED_BYTE, px.data());
    if (g_state.depth_fmt) {  // and the depth buffer, stretched so its range of values fills grey
        std::vector<float> z((size_t)w * h);
        glReadPixels(0, 0, w, h, GL_DEPTH_COMPONENT, GL_FLOAT, z.data());
        float lo = 1.0f, hi = 0.0f;
        for (float v : z) lo = std::min(lo, v), hi = std::max(hi, v);
        std::vector<u8> g((size_t)w * h * 4);
        for (size_t i = 0; i < z.size(); i++) {
            u8 v = hi > lo ? (u8)((z[i] - lo) / (hi - lo) * 255.0f) : 0;
            g[4 * i] = g[4 * i + 1] = g[4 * i + 2] = v, g[4 * i + 3] = 255;
        }
        write_png(dump_path(stem + "_z.png"), w, h, g.data(), false);
        LOGI("  %s: depth %g..%g", stem.c_str(), lo, hi);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, rfb);
    if (g_state.color_targets) write_png_bgra(dump_path(stem), w, h, px.data(), true);
}

// The texture bound on unit u for this draw: GL's view of it, its values and its images.
static void dump_unit_texture(FILE* f, u32 n, int u) {
    u32 b = 0x1A00 + u * 32;
    u32 fmt = reg(b + 4), code = (fmt >> 8) & 0xFF, rect = reg(b + 24);
    u32 ea = (fmt & 3) == 2 ? rsx::io_to_ea(reg(b)) : rsx::LOCAL_BASE + reg(b);
    u32 dim = (g_cur_fp_key.tex_dims >> (2 * u)) & 3;  // 0 2D, 1 cube, 2 3D, 3 1D
    if (dim == 2 || dim == 3) {
        fprintf(f, "   GL: %s texture (not saved)\n", dim == 2 ? "3D" : "1D");
        return;
    }
    glActiveTexture(GL_TEXTURE0 + u);
    GLenum bind_target = dim == 1 ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_2D;
    GLenum img_target = dim == 1 ? GL_TEXTURE_CUBE_MAP_POSITIVE_X : GL_TEXTURE_2D;
    GLint tex = 0, smp = 0;
    glGetIntegerv(dim == 1 ? 0x8514 /*TEXTURE_BINDING_CUBE_MAP*/ : 0x8069 /*TEXTURE_BINDING_2D*/, &tex);
    glGetIntegerv(0x8919 /*SAMPLER_BINDING*/, &smp);
    GLint w = 0, h = 0, ifmt = 0, maxl = 0, sw[4] = {};
    glGetTexLevelParameteriv(img_target, 0, 0x1000 /*WIDTH*/, &w);
    glGetTexLevelParameteriv(img_target, 0, 0x1001 /*HEIGHT*/, &h);
    glGetTexLevelParameteriv(img_target, 0, 0x1003 /*INTERNAL_FORMAT*/, &ifmt);
    glGetTexParameteriv(bind_target, GL_TEXTURE_SWIZZLE_RGBA, sw);
    glGetTexParameteriv(bind_target, GL_TEXTURE_MAX_LEVEL, &maxl);
    GLint smin = 0, smag = 0, ws = 0, wt = 0, cmode = 0, cfunc = 0;
    if (smp) {
        glGetSamplerParameteriv(smp, GL_TEXTURE_MIN_FILTER, &smin);
        glGetSamplerParameteriv(smp, GL_TEXTURE_MAG_FILTER, &smag);
        glGetSamplerParameteriv(smp, GL_TEXTURE_WRAP_S, &ws);
        glGetSamplerParameteriv(smp, GL_TEXTURE_WRAP_T, &wt);
        glGetSamplerParameteriv(smp, GL_TEXTURE_COMPARE_MODE, &cmode);
        glGetSamplerParameteriv(smp, GL_TEXTURE_COMPARE_FUNC, &cfunc);
    }
    auto swn = [](GLint s) {
        return s == GL_RED ? 'r' : s == GL_GREEN ? 'g' : s == GL_BLUE ? 'b' : s == GL_ALPHA ? 'a' : s == GL_ZERO ? '0'
               : s == GL_ONE ? '1' : '?';
    };
    Surface* s = find_surface(ea);
    fprintf(f, "   GL: texture %d%s %dx%d internal format %04x, swizzle %c%c%c%c, max level %d; sampler %d min %04x mag "
               "%04x wrap %04x/%04x compare %04x/%04x; coordinate scale %g %g\n",
            tex, s ? (s->depth ? " (depth render target)" : " (render target)") : "", w, h, ifmt, swn(sw[0]), swn(sw[1]),
            swn(sw[2]), swn(sw[3]), maxl, smp, smin, smag, ws, wt, cmode, cfunc, g_tex_scale[u][0], g_tex_scale[u][1]);
    if (!tex || w <= 0 || h <= 0 || (size_t)w * h > 4096 * 4096) return;
    char stem[96];
    if (s) {
        snprintf(stem, sizeof(stem), "draw_%u_tex%d_%08x_%02x", n, u, ea, code);
    } else {
        snprintf(stem, sizeof(stem), "tex_%08x_%02x_%ux%u", ea, code, rect >> 16, rect & 0xFFFF);
        static std::unordered_map<std::string, int> saved;
        if (saved[stem]++) {
            fprintf(f, "   image %s (saved earlier)\n", stem);
            return;
        }
    }
    // level 0 as floats (raw texture values, before the swizzle)
    std::vector<float> px((size_t)w * h * 4);
    bool depth = ifmt == 0x81A5 || ifmt == 0x81A6 || ifmt == 0x81A7 || ifmt == 0x8CAC || ifmt == 0x88F0 || ifmt == 0x8CAD;
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    if (depth) {
        std::vector<float> d((size_t)w * h);
        glGetTexImage(img_target, 0, GL_DEPTH_COMPONENT, GL_FLOAT, d.data());
        for (size_t i = 0; i < d.size(); i++) px[4 * i] = px[4 * i + 1] = px[4 * i + 2] = d[i], px[4 * i + 3] = 1.0f;
    } else {
        glGetTexImage(img_target, 0, GL_RGBA, GL_FLOAT, px.data());
    }
    float mn[4] = {1e30f, 1e30f, 1e30f, 1e30f}, mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
    double sum[4] = {};
    for (size_t i = 0; i < px.size(); i++) {
        int c = (int)(i & 3);
        mn[c] = std::min(mn[c], px[i]);
        mx[c] = std::max(mx[c], px[i]);
        sum[c] += px[i];
    }
    size_t np = (size_t)w * h;
    fprintf(f, "   image %s%s: R %g..%g (mean %.4f) G %g..%g (%.4f) B %g..%g (%.4f) A %g..%g (%.4f)\n", stem,
            depth ? " (depth)" : "", mn[0], mx[0], sum[0] / np, mn[1], mx[1], sum[1] / np, mn[2], mx[2], sum[2] / np,
            mn[3], mx[3], sum[3] / np);
    std::vector<u8> rgb(np * 4), al(np * 4);
    auto to8 = [](float v) { return (u8)(std::min(std::max(v, 0.0f), 1.0f) * 255.0f + 0.5f); };
    for (size_t i = 0; i < np; i++) {
        for (int c = 0; c < 3; c++) rgb[4 * i + c] = to8(px[4 * i + c]);
        al[4 * i] = al[4 * i + 1] = al[4 * i + 2] = to8(px[4 * i + 3]);
        rgb[4 * i + 3] = al[4 * i + 3] = 255;
    }
    write_png(dump_path(std::string(stem) + "_gl.png"), w, h, rgb.data(), false);
    if (mn[3] != mx[3]) write_png(dump_path(std::string(stem) + "_gl_a.png"), w, h, al.data(), false);
    if (!s) {  // and level 0 as the game wrote it
        u32 bytes = tex_level0_bytes(code, rect >> 16, rect & 0xFFFF, reg(0x1840 + 4 * u) & 0xFFFFF);
        if (bytes && bytes <= (64u << 20) && vm::is_committed(ea, bytes))
            if (FILE* r = fopen(dump_path(std::string(stem) + ".raw").c_str(), "wb")) {
                fwrite(vm_ptr(ea), 1, bytes, r);
                fclose(r);
            }
    }
}

// Returns whether the draw was dumped (its result is saved after it is drawn).
static bool dump_draw(u32 n, const std::vector<u32>& idx, u32 lo) {
    if (!dump_selected(n)) return false;
    char stem_c[32];
    snprintf(stem_c, sizeof(stem_c), "draw_%u", n);
    const std::string stem = stem_c;
    FILE* f = fopen(dump_path(stem + ".txt").c_str(), "w");
    if (!f) return false;
    u32 sp = reg(0x08E4);
    const bool imm = g_ranges.empty() && g_inline.empty() && g_immediate_idx.empty();
    fprintf(f, "draw %u (flip %llu): prim %u, %zu indices, %s, vertices from %u\n", n,
            (unsigned long long)rsx::g_gcm.flips, g_prim, idx.size(),
            !g_inline.empty() ? "inline array" : !g_immediate_idx.empty() ? "immediate indices"
            : imm ? "immediate vertices" : g_indexed ? "indexed" : "arrays",
            lo);
    fprintf(f, "surface %ux%u, %d color targets, depth format %u\n", g_state.surface_w, g_state.surface_h,
            g_state.color_targets, g_state.depth_fmt);
    fprintf(f, "vertex program: start %u, reads attributes %04x, writes outputs %08x\n", reg(0x1EA0), g_cur_vp_inputs,
            g_cur_vp_outputs);
    fprintf(f, "fragment program: %08x at %08x, control %08x, samples units %04x (key dims %08x shadow %04x unnorm %04x)\n",
            sp, g_cur_fp_addr, reg(0x1D60), g_cur_fp_units, g_cur_fp_key.tex_dims, g_cur_fp_key.tex_shadow,
            g_cur_fp_key.tex_unnorm);
    fprintf(f, "viewport scale %g %g %g %g, offset %g %g %g %g\n", regf(0x0A30), regf(0x0A34), regf(0x0A38),
            regf(0x0A3C), regf(0x0A20), regf(0x0A24), regf(0x0A28), regf(0x0A2C));

    fprintf(f, "\nvertex arrays (base offset %08x, base index %u):\n", reg(0x1738), reg(0x173C));
    for (int a = 0; a < 16; a++) {
        u32 fmt = reg(0x1740 + 4 * a), off = reg(0x1680 + 4 * a);
        u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
        bool read = g_cur_vp_inputs >> a & 1;
        if (!size && !read) continue;
        fprintf(f, "  a%-2d %s format %08x (type %u, size %u, stride %u, frequency %u) offset %08x", a, read ? "read" : "    ",
                fmt, type, size, stride, fmt >> 16, off);
        if (!size || imm)
            fprintf(f, ", %s %g %g %g %g", imm ? "current" : "constant", g_attr_cur[a][0], g_attr_cur[a][1],
                    g_attr_cur[a][2], g_attr_cur[a][3]);
        fputc('\n', f);
    }
    if (g_attr_slot[0] >= 0 && g_vstride) {  // extent of attribute 0 (positions) over the decoded vertices
        float mn[4] = {1e30f, 1e30f, 1e30f, 1e30f}, mx[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
        for (size_t i = 0; i + g_vstride <= g_vdata.size(); i += g_vstride)
            for (int c = 0; c < 4; c++) {
                float v = g_vdata[i + g_attr_slot[0] * 4 + c];
                mn[c] = std::min(mn[c], v), mx[c] = std::max(mx[c], v);
            }
        fprintf(f, "  a0 extent over %zu vertices: x %g..%g y %g..%g z %g..%g w %g..%g\n", g_vdata.size() / g_vstride, mn[0],
                mx[0], mn[1], mx[1], mn[2], mx[2], mn[3], mx[3]);
    }
    // the first vertices: decoded as the vertex program gets them, then the bytes in memory
    for (size_t k = 0, shown = 0; k < idx.size() && shown < 4; k++) {
        if (idx[k] == 0xFFFFFFFF) continue;
        shown++;
        u32 vi = idx[k] + (g_inline.empty() ? lo : 0);
        fprintf(f, "  vertex %u:\n", vi);
        for (int a = 0; a < 16; a++) {
            if (g_attr_slot[a] < 0) continue;
            const float* v = &g_vdata[(size_t)idx[k] * g_vstride + g_attr_slot[a] * 4];
            fprintf(f, "    a%-2d %13g %13g %13g %13g", a, v[0], v[1], v[2], v[3]);
            u32 fmt = reg(0x1740 + 4 * a), off = reg(0x1680 + 4 * a);
            u32 type = fmt & 0xF, size = (fmt >> 4) & 0xF, stride = (fmt >> 8) & 0xFF;
            if (size && g_inline.empty() && !imm) {
                u32 boff = reg(0x1738);
                u32 ea = (off >> 31) ? rsx::io_to_ea((off & 0x7FFFFFFF) + boff) : rsx::LOCAL_BASE + (off & 0x7FFFFFFF) + boff;
                u32 nb = type == 6 ? 4 : attr_elem_size(type) * size;
                fprintf(f, "   |");
                if (vm::is_committed(ea + vi * stride, nb))
                    for (u32 i = 0; i < nb; i++) fprintf(f, "%s%02x", i % 4 ? "" : " ", *vm_ptr(ea + vi * stride + i));
            }
            fputc('\n', f);
        }
    }

    fprintf(f, "\ntexture units:\n");
    for (int u = 0; u < 16; u++) {
        u32 b = 0x1A00 + u * 32;
        u32 off = reg(b), fmt = reg(b + 4), ad = reg(b + 8), c0 = reg(b + 12), remap = reg(b + 16), filt = reg(b + 20),
            rect = reg(b + 24), border = reg(b + 28), c3 = reg(0x1840 + 4 * u);
        bool used = g_cur_fp_units >> u & 1;
        if (!(c0 >> 31) && !used) continue;
        fprintf(f, " tex%d%s: offset %08x format %08x address %08x control0 %08x control1 %08x filter %08x rect %08x border "
                   "%08x control2 %08x control3 %08x coord control %08x\n",
                u, used ? " (sampled)" : "", off, fmt, ad, c0, remap, filt, rect, border, reg(0x0B00 + 4 * u), c3,
                reg(0x0B40 + 4 * u));
        fprintf(f, "   format: location %u, cube %u, border %u, dimension %u, code %02x (%02x%s%s), mipmaps %u; %ux%u, pitch "
                   "%u, depth %u\n",
                fmt & 3, fmt >> 2 & 1, fmt >> 3 & 1, fmt >> 4 & 0xF, fmt >> 8 & 0xFF, fmt >> 8 & 0x9F,
                fmt >> 8 & 0x20 ? " LN" : "", fmt >> 8 & 0x40 ? " UN" : "", fmt >> 16, rect >> 16, rect & 0xFFFF,
                c3 & 0xFFFFF, c3 >> 20);
        fprintf(f, "   address: wrap s %u t %u r %u, aniso bias %u, unsigned remap %x, gamma %x, signed remap %x, zfunc %u\n",
                ad & 0xF, ad >> 8 & 0xF, ad >> 16 & 0xF, ad >> 4 & 0xF, ad >> 12 & 0xF, ad >> 20 & 0xF, ad >> 24 & 0xF,
                ad >> 28);
        fprintf(f, "   control0: enable %u, lod %g..%g, max aniso %u, alpha kill %u; filter: bias %03x, conv %u, min %u, mag "
                   "%u, signed %x; remap: in %02x out %02x\n",
                c0 >> 31, (c0 >> 19 & 0xFFF) / 256.0, (c0 >> 7 & 0xFFF) / 256.0, c0 >> 4 & 7, c0 >> 2 & 1, filt & 0x1FFF,
                filt >> 13 & 7, filt >> 16 & 0xFF, filt >> 24 & 0xF, filt >> 28, remap & 0xFF, remap >> 8 & 0xFF);
        if (used) dump_unit_texture(f, n, u);
    }
    glActiveTexture(GL_TEXTURE0);
    for (int u = 0; u < 4; u++) {  // vertex texture units
        u32 b = 0x0900 + u * 32;
        if (!(reg(b + 12) >> 31)) continue;
        fprintf(f, " vertex tex%d: offset %08x format %08x address %08x control0 %08x control3 %08x filter %08x rect "
                   "%08x border %08x\n",
                u, reg(b), reg(b + 4), reg(b + 8), reg(b + 12), reg(b + 16), reg(b + 20), reg(b + 24), reg(b + 28));
    }

    fprintf(f, "\nvertex constants (nonzero):\n");
    for (int i = 0; i < 468; i++) {
        const u32* c = &g_vp_consts[i * 4];
        if (!(c[0] | c[1] | c[2] | c[3])) continue;
        float v[4];
        memcpy(v, c, 16);
        fprintf(f, "  c%-3d %14g %14g %14g %14g   %08x %08x %08x %08x\n", i, v[0], v[1], v[2], v[3], c[0], c[1], c[2], c[3]);
    }
    static float fc[1024][4];
    u32 nfc = fp_constants(vm_ptr(g_cur_fp_addr), fc, 1024);
    fprintf(f, "\nfragment program constants (%u, in program order):\n", nfc);
    for (u32 i = 0; i < nfc; i++) fprintf(f, "  fpc[%u] %g %g %g %g\n", i, fc[i][0], fc[i][1], fc[i][2], fc[i][3]);

    fprintf(f, "\nregisters (nonzero, by method address; program/constant upload windows left out):\n");
    for (u32 r = 0; r < 0x10000; r += 4) {
        if ((r >= 0x0B80 && r < 0x0C00) || (r >= 0x1F00 && r < 0x1F80)) continue;
        if (u32 v = reg(r)) fprintf(f, "  %04x %08x\n", r, v);
    }
    fclose(f);

    VpInfo info;
    std::string vsrc = vp_to_glsl(g_vp_ucode, reg(0x1EA0), &info);
    if (FILE* g = fopen(dump_path(stem + "_vp.glsl").c_str(), "w")) {
        fputs(vsrc.c_str(), g);
        // the microcode, one 128-bit instruction per line, from the start index to the end bit
        u32 start = reg(0x1EA0);
        fprintf(g, "// vp start %u (reads %04x, writes %08x):\n", start, info.inputs_read, info.outputs_written);
        for (u32 i = start; i < 512; i++) {
            const u32* w = &g_vp_ucode[i * 4];
            fprintf(g, "// %3u: %08x %08x %08x %08x\n", i, w[0], w[1], w[2], w[3]);
            if (w[3] & 1) break;
        }
        fclose(g);
    }
    u32 fsize = 0;
    std::string fsrc = fp_to_glsl(vm_ptr(g_cur_fp_addr), g_cur_fp_key, &fsize);
    if (FILE* g = fopen(dump_path(stem + "_fp.glsl").c_str(), "w")) {
        fputs(fsrc.c_str(), g);
        // the microcode as it is in memory (16-byte slots)
        u32 size = 0;
        fp_ucode_hash(vm_ptr(g_cur_fp_addr), 0, &size);
        const u8* p = vm_ptr(g_cur_fp_addr);
        fprintf(g, "// control %08x, %u bytes (memory byte order):\n", reg(0x1D60), size);
        for (u32 i = 0; i < nfc; i++) fprintf(g, "// fpc[%u] = %g %g %g %g\n", i, fc[i][0], fc[i][1], fc[i][2], fc[i][3]);
        for (u32 i = 0; i < size; i += 16) {
            fprintf(g, "// %3u:", i / 16);
            for (u32 k = 0; k < 16; k += 4) fprintf(g, " %02x%02x%02x%02x", p[i + k], p[i + k + 1], p[i + k + 2], p[i + k + 3]);
            fputc('\n', g);
        }
        fclose(g);
    }
    static const bool before = getenv("GT6_DUMP_BEFORE") != nullptr;  // the target before the draw too
    if (before) dump_target(stem + "_before");
    return true;
}

static void flush() {
    const bool imm = g_ranges.empty() && g_inline.empty() && g_immediate_idx.empty();  // immediate-mode vertices
    static const bool no_imm = getenv("GT6_NO_IMMEDIATE") != nullptr;  // debug: drop them as before
    if (imm && (g_imm_verts.empty() || no_imm)) {
        g_imm_verts.clear();
        return;
    }
    if (!reg(0x1E98) && false) return;  // SET_RENDER_ENABLE (conditional rendering) ignored for now
    u64 t0 = qpc();
    GLuint prog = get_program();
    u64 t1 = qpc();
    g_prof[P_PROG] += t1 - t0;
    g_prof_draws++;
    if (!prog) {  // its shaders failed to build
        g_skipped_draws++;
        clear_draw();
        return;
    }
    static const bool all_units = getenv("GT6_ALLUNITS") != nullptr;  // debug: bind every enabled unit
    textures_prepare(all_units ? 0xFFFF : g_cur_fp_units);
    u64 t2 = qpc();
    g_prof[P_PREP] += t2 - t1;
    if (!bind_render_targets()) {
        clear_draw();
        return;
    }
    if (hud_skip_draw(reg(0x1A00))) {  // GT6's own course map, hidden (res_passes.h)
        clear_draw();
        return;
    }
    if (!g_settings.motion_blur && camera_blur_program((const u32*)vm_ptr(g_cur_fp_addr))) {
        clear_draw();
        return;
    }
    if (!g_settings.depth_of_field && depth_of_field_program((const u32*)vm_ptr(g_cur_fp_addr))) {
        clear_draw();
        return;
    }
    count_draw();
    u64 t3 = qpc();
    g_prof[P_RT] += t3 - t2;
    {  // the fragment program's inline constants, as they are in memory now
        static float fpc[1024][4];
        static GLuint ubo;
        if (!ubo) glGenBuffers(1, &ubo);
        u32 nc = fp_constants(vm_ptr(g_cur_fp_addr), fpc, 1024);
        glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        glBufferData(GL_UNIFORM_BUFFER, std::max(1u, nc) * 16, fpc, GL_STREAM_DRAW);
        glBindBufferBase(GL_UNIFORM_BUFFER, 4, ubo);
    }
    u64 tu = qpc();
    g_prof[P_USE] += tu - t3;
    apply_state();
    u64 t4 = qpc();
    g_prof[P_STATE] += t4 - tu;
    bind_textures();
    u64 t5 = qpc();
    g_prof[P_TEX] += t5 - t4;

    // build an index list over decoded vertices
    std::vector<u32> idx;
    u32 lo = 0, hi = 0;
    VCacheEntry* vce = nullptr;  // a decode kept from an earlier draw (or kept for later ones)
    static std::vector<u32> vkey;
    u64 vhash = 0;
    static const bool vverify = getenv("GT6_VCACHE_VERIFY") != nullptr;
    const bool vcache = g_inline.empty() && !imm && vcache_on();
    if (vcache) {
        vcache_key(vkey, g_indexed ? reg(0x173C) : 0);
        vhash = vcache_hash(vkey);
        vcache_sweep();
        vce = vcache_find(vkey, vhash);
        if (vce) {
            g_vcache_hits++;
            lo = vce->lo;
            hi = vce->hi;
            layout_attrs();
        } else {
            g_vcache_misses++;
        }
    }
    if (!g_inline.empty() || imm) {
        u32 n = imm ? fetch_immediate() : fetch_inline();
        for (u32 i = 0; i < n; i++) idx.push_back(i);
    } else if (!vce || vverify) {
        std::vector<u32> raw;
        if (!g_immediate_idx.empty()) {
            raw = g_immediate_idx;
        } else if (g_indexed) {
            u32 ia = reg(0x181C), idma = reg(0x1820);
            u32 ea = (idma & 0xF) ? rsx::io_to_ea(ia) : rsx::LOCAL_BASE + ia;
            bool u16 = (idma >> 4) & 1;
            for (auto& r : g_ranges)
                for (u32 i = 0; i < r.count; i++) {
                    u32 k = r.first + i;
                    raw.push_back(u16 ? vm_r16(ea + 2 * k) : vm_r32(ea + 4 * k));
                }
        } else {
            for (auto& r : g_ranges)
                for (u32 i = 0; i < r.count; i++) raw.push_back(r.first + i);
        }
        // the restart value is compared with the index as stored, before the base index is added
        const bool restart_on = reg(0x1DAC) != 0;
        const u32 restart = reg(0x1DB0);
        u32 base_index = g_indexed ? reg(0x173C) : 0;
        lo = 0xFFFFFFFF;
        hi = 0;
        for (u32& v : raw) {
            if (restart_on && v == restart) {
                v = 0xFFFFFFFF;
                continue;
            }
            v += base_index;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
        if (lo > hi || hi - lo > 4000000) {
            static int logged;
            if (logged++ < 20)
                LOGW("RSX: draw dropped: vertex range %u-%u for %zu indices (indexed %d, u16 %u, base %u, restart %u/%08x)",
                     lo, hi, raw.size(), g_indexed, (reg(0x1820) >> 4) & 1, reg(0x173C), reg(0x1DAC), reg(0x1DB0));
            clear_draw();
            return;
        }
        if (hi - lo > 65536 && raw.size() * 4 < hi - lo) {  // diagnostics: sparse, expensive vertex ranges
            static int logged;
            if (logged++ < 12)
                LOGI("RSX: wide vertex range %u-%u for %zu indices (indexed %d, u16 %u, base %u, restart %u/%08x)",
                     lo, hi, raw.size(), g_indexed, (reg(0x1820) >> 4) & 1, reg(0x173C), reg(0x1DAC), reg(0x1DB0));
        }
        fetch_vertices(lo, hi);
        for (u32 v : raw) idx.push_back(v == 0xFFFFFFFF ? 0xFFFFFFFF : v - lo);
    }
    if (!idx.empty() && (g_prim == 8 || g_prim == 9)) expand_quads(idx, g_prim);
    if (vcache && vce && vverify) {  // GT6_VCACHE_VERIFY: the kept decode must be what decoding now gives
        static u64 checked, bad;
        checked++;
        if (vce->idx != idx || vce->vdata != g_vdata) {
            if (bad++ < 20) LOGW("vertex cache: kept decode differs (draw fp %08x, vertices %u-%u, %zu indices)", reg(0x08E4), lo, hi, idx.size());
        }
        if ((checked & 0xFFFF) == 0) LOGI("vertex cache verify: %llu hits checked, %llu different", (unsigned long long)checked, (unsigned long long)bad);
    }
    if (vcache && !vce && vcache_admit(vhash, lo, hi)) vce = vcache_store(std::vector<u32>(vkey), vhash, lo, hi, idx);
    const size_t n_idx = vce ? vce->n_idx : idx.size();  // indices this draw issues
    static u32 draw_no;
    u32 this_draw = draw_no++;
    // Debug: GT6_DRAWLOG=<n> logs one line per draw of the frame n flips after a depth buffer was
    // first read as color (the menu's text pass); GT6_DRAWLOG=@<seconds>: the first frame after that
    // much run time.
    static const char* dl = getenv("GT6_DRAWLOG");
    static u64 dl_frame = ~0ull;
    static u64 dl_start = host_time_us();
    if (dl && dl_frame == ~0ull) {
        if (dl[0] == '@') {
            if (host_time_us() - dl_start >= (u64)(atof(dl + 1) * 1e6)) dl_frame = rsx::g_gcm.flips + 1;
        } else if (g_depth_view_flip != ~0ull) {
            dl_frame = g_depth_view_flip + strtoull(dl, nullptr, 10);
        }
    }
    if (g_drawlog_request) {
        g_drawlog_request = false;
        dl_frame = rsx::g_gcm.flips + 1;
    }
    g_drawlog_frame = dl_frame;
    // GT6_TRACE_SURF=<width>: the fdraw line for every draw into a target of that width, in any frame
    static const u32 trace_w = getenv("GT6_TRACE_SURF") ? (u32)atoi(getenv("GT6_TRACE_SURF")) : 0;
    if (rsx::g_gcm.flips == dl_frame || (trace_w && g_state.surface_w == trace_w))
        LOGI("fdraw %u: prim %u n %zu | col %x/%x dma %x tgt %x fmt %08x zeta %x %ux%u | cmask %08x | z %u/%x/%u | "
             "st %u f %x r %x m %x wm %x op %x/%x/%x two %u | bl %u %08x %08x | t0 %08x %08x %08x p%u t1 %08x %08x | "
             "fp %08x | at %u %x %x | vp %08x %08x pitch %08x clip %08x %08x wo %08x sc %08x %08x",
             this_draw, g_prim, n_idx, reg(0x0210), reg(0x0218), reg(0x0194), reg(0x0220), reg(0x0208),
             reg(0x0214), g_state.surface_w, g_state.surface_h, reg(0x0324), reg(0x0A74), reg(0x0A6C), reg(0x0A70),
             reg(0x0328), reg(0x0330), reg(0x0334), reg(0x0338), reg(0x032C), reg(0x033C), reg(0x0340), reg(0x0344),
             reg(0x0348), reg(0x0310), reg(0x0314), reg(0x0318), (reg(0x1A0C) >> 31) ? reg(0x1A00) : 0, reg(0x1A04),
             reg(0x1A18), reg(0x1840) & 0xFFFFF, (reg(0x1A2C) >> 31) ? reg(0x1A20) : 0, reg(0x1A24), reg(0x08E4),
             reg(0x0304), reg(0x0308), reg(0x030C), reg(0x0A00), reg(0x0A04), reg(0x020C), reg(0x0200), reg(0x0204),
             reg(0x02B8), reg(0x08C0), reg(0x08C4));
    if (rsx::g_gcm.flips == dl_frame && imm) {  // first and last vertex: position, colour, texture coordinate 0
        const float *v0 = &g_imm_verts[0], *v1 = &g_imm_verts[g_imm_verts.size() - 64];
        LOGI("  immediate: %zu vertices, a0 %g %g %g .. %g %g %g, a3 %g %g %g %g, a8 %g %g .. %g %g | vp reads %04x | "
             "window %08x | t1 fmt %08x",
             g_imm_verts.size() / 64, v0[0], v0[1], v0[2], v1[0], v1[1], v1[2], v0[12], v0[13], v0[14], v0[15], v0[32],
             v0[33], v1[32], v1[33], g_cur_vp_inputs, reg(0x1D88), reg(0x1A24));
    }
    // GT6_DRAWDUMP=f<n>[:count]: draw numbers counted from the start of the GT6_DRAWLOG frame
    static const char* dd = getenv("GT6_DRAWDUMP");
    static const bool dd_rel = dd && dd[0] == 'f';
    static u32 frame_first = 0;
    static u64 frame_seen = ~0ull;
    if (rsx::g_gcm.flips == dl_frame && frame_seen != dl_frame) {
        frame_seen = dl_frame;
        frame_first = this_draw;
    }
    u32 dump_no = !dd_rel ? this_draw : rsx::g_gcm.flips == dl_frame ? this_draw - frame_first : 0xFFFFFFFF;
    bool dumped = dd && dump_draw(dump_no, idx, lo);

    u64 t6 = qpc();
    g_prof[P_VTX] += t6 - t5;
    glBindVertexArray(g_vao);
    // the vertices: a kept decode's buffer, or this draw's decode streamed into g_vbo
    const GLuint vbo = vce ? vce->vbo : g_vbo, ibo = vce ? vce->ibo : g_ibo;
    if (!vce) {
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, g_vdata.size() * 4, g_vdata.data(), GL_STREAM_DRAW);
    }
    glBindVertexBuffer(0, vbo, 0, g_vstride * sizeof(float));
    // the attribute layout, as last set on g_vao
    static u32 enabled = 0;
    static int set_slot[16];  // slot + 1
    for (int a = 0; a < 16; a++) {
        int s = g_attr_slot[a];
        if (s < 0) {
            if (enabled >> a & 1) glDisableVertexAttribArray(a);
            enabled &= ~(1u << a);
            continue;
        }
        if (!(enabled >> a & 1)) glEnableVertexAttribArray(a);
        enabled |= 1u << a;
        if (set_slot[a] != s + 1) glVertexAttribFormat(a, 4, GL_FLOAT, GL_FALSE, s * 16);
        set_slot[a] = s + 1;
    }
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, ibo);
    if (!vce) glBufferData(GL_ELEMENT_ARRAY_BUFFER, idx.size() * 4, idx.data(), GL_STREAM_DRAW);
    if (probe_attached()) {  // debug (GT6_FP_PROBE): the probe value lands as written
        glDisablei(GL_BLEND, 4);
        glColorMaski(4, 1, 1, 1, 1);
    }
    static const bool zq_log = getenv("GT6_ZPASS_LOG") != nullptr;
    const bool zq_split = zq_log && draw_logging_or_next();
    if (zq_split) zq_debug_split(false);
    {
        // The program is bound last: AMD's driver builds a real pipeline for the program and the state
        // it sees at the bind, so binding it before the state was set built pipelines for the previous
        // draw's state.
        const u64 tb = qpc();
        if (g_bound_program != prog) {
            glUseProgram(prog);
            g_bound_program = prog;
        }
        if (g_draw_feedback) glTextureBarrier();
        if (n_idx) glDrawElements(gl_prim(g_prim), (GLsizei)n_idx, GL_UNSIGNED_INT, nullptr);
        // diagnostics: draws that cost the driver real work (a pipeline built for this state?)
        static const double us_per_tick = [] {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return 1e6 / (double)f.QuadPart;
        }();
        const double us = (qpc() - tb) * us_per_tick;
        if (us > 2000) {
            g_slow_draws++;
            g_slow_draw_us += us;
            static int slow;
            if (slow++ < 40)
                LOGI("slow draw: %.1f ms (program %u, %d targets, surface fmt %08x, depth fmt %u, blend %u, "
                     "colormask %08x)",
                     us / 1000, prog, g_state.color_targets, reg(0x0208), g_state.depth_fmt, reg(0x0310), reg(0x0324));
        }
    }
    if (zq_split) {
        int samples = zq_debug_split(true);
        if (samples >= 0)
            LOGI("zpass: draw %u fp %08x prim %u n %zu -> %d samples (cmask %08x z %u/%x/%u, %ux%u)", this_draw,
                 reg(0x08E4), g_prim, n_idx, samples, reg(0x0324), reg(0x0A74), reg(0x0A6C), reg(0x0A70),
                 g_state.surface_w, g_state.surface_h);
    }
    g_prof[P_DRAW] += qpc() - t6;
    // depth/stencil writes change what a color view of the depth surface must show
    if (g_state.depth_surface && ((reg(0x0A74) && reg(0x0A70)) || reg(0x0328))) g_state.depth_surface->gen++;
    // Debug (with GT6_DRAWLOG): GT6_PIXTRACE=<x>,<y>[;<x>,<y>...] logs each draw of the logged frame that
    // changes those pixels of a 1280x720 target, or of a GT6_PIXTRACE_SURF=<w>x<h> one (pixel position
    // top-first), with its program and textures
    static const char* pixtrace = getenv("GT6_PIXTRACE");
    static u32 pt_w, pt_h;
    if (pixtrace && !pt_w) {
        pt_w = 1280, pt_h = 720;
        if (const char* ps = getenv("GT6_PIXTRACE_SURF")) sscanf(ps, "%ux%u", &pt_w, &pt_h);
    }
    if (pixtrace && draw_logging_or_next() && g_state.color_targets && (pt_h == 0 || (g_state.surface_w == pt_w && g_state.surface_h == pt_h))) {
        static std::vector<std::pair<int, int>> pts;
        static u32 last[16];
        if (pts.empty())
            for (const char* p = pixtrace; p && *p;) {
                int x = 0, y = 0;
                if (sscanf(p, "%d,%d", &x, &y) == 2) pts.push_back({x, y});
                p = strchr(p, ';');
                if (p) p++;
            }
        GLint dfb = 0;
        glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, dfb);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);  // (readbacks leave a pack buffer bound)
        for (size_t i = 0; i < pts.size() && i < 16; i++) {
            u32 px = 0;
            glReadPixels(pts[i].first, pts[i].second, 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, &px);
            static const bool every = getenv("GT6_PIXTRACE_ALL") != nullptr;  // every draw, changed or not
            if (px != last[i] || (every && i == 0))
                LOGI("pixtrace %d,%d: %08x -> %08x by draw %u fp %08x t0 %08x t1 %08x t2 %08x vp %08x n %zu fbo %d col %08x "
                     "cmask %08x z %u/%x",
                     pts[i].first, pts[i].second, last[i], px, this_draw, reg(0x08E4), reg(0x1A00), reg(0x1A20), reg(0x1A40),
                     reg(0x1EA0), n_idx, dfb, reg(0x0210), reg(0x0324), reg(0x0A74), reg(0x0A6C));
            last[i] = px;
        }
    }
    // Debug (with GT6_DRAWLOG): GT6_DRAWSTEPS=<w>x<h> makes a contact sheet of a target of that size
    // after each draw of the logged frame (shots\steps.bmp, 160x90 tiles in draw order).
    static const char* steps = getenv("GT6_DRAWSTEPS");
    if (steps && draw_logging() && g_state.color_targets) {
        static u32 sw, sh;
        if (!sw) sscanf(steps, "%ux%u", &sw, &sh);
        if (g_state.surface_w == sw && g_state.surface_h == sh) {
            static std::vector<u8> sheet;
            static u32 tiles;
            const u32 tw = 160, th = 90, cols = 16, rows = 16;
            if (sheet.empty()) sheet.assign((size_t)tw * cols * th * rows * 4, 0x40);
            if (tiles < cols * rows) {
                std::vector<u8> px((size_t)sw * sh * 4);
                GLint dfb = 0, rfb = 0;
                glGetIntegerv(0x8CA6 /*DRAW_FRAMEBUFFER_BINDING*/, &dfb);
                glGetIntegerv(0x8CAA /*READ_FRAMEBUFFER_BINDING*/, &rfb);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, dfb);
                glReadBuffer(GL_COLOR_ATTACHMENT0);
                static int logged;
                if (logged++ < 3) LOGI("drawsteps: draw fbo %d, read fbo was %d", dfb, rfb);
                glPixelStorei(GL_PACK_ALIGNMENT, 4);
                glReadPixels(0, 0, sw, sh, GL_BGRA, GL_UNSIGNED_BYTE, px.data());
                {  // which draws change the target, and how many pixels they leave with a low alpha
                    static std::vector<u8> prev;
                    u32 changed = 0, low = 0;
                    if (prev.size() == px.size())
                        for (size_t i = 0; i < px.size(); i += 4)
                            if (memcmp(&prev[i], &px[i], 4)) {
                                changed++;
                                if (px[i + 3] < 64) low++;
                            }
                    LOGI("steps tile %u: fp %08x t0 %08x, %u pixels changed, %u with alpha < 64", tiles, reg(0x08E4),
                         (reg(0x1A0C) >> 31) ? reg(0x1A00) : 0, changed, low);
                    prev = px;
                }
                u32 tx = tiles % cols, ty = tiles / cols;
                for (u32 y = 0; y < th - 2; y++)
                    for (u32 x = 0; x < tw - 2; x++) {
                        const u8* s = &px[((size_t)(y * sh / th) * sw + x * sw / tw) * 4];
                        u8* d = &sheet[(((size_t)(ty * th + y)) * tw * cols + tx * tw + x) * 4];
                        static const bool alpha = getenv("GT6_DRAWSTEPS_A") != nullptr;  // show alpha instead
                        if (alpha) d[0] = d[1] = d[2] = s[3], d[3] = 255;
                        else d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = 255;
                    }
                tiles++;
                CreateDirectoryA("shots", nullptr);
                if (FILE* f = fopen("shots\\steps.bmp", "wb")) {
                    u32 W = tw * cols, H = th * rows;
                    u8 fh[14] = {'B', 'M'}, ih[40] = {};
                    u32 size = 54 + W * H * 4, off = 54;
                    memcpy(fh + 2, &size, 4);
                    memcpy(fh + 10, &off, 4);
                    u32 v = 40;
                    memcpy(ih, &v, 4);
                    memcpy(ih + 4, &W, 4);
                    s32 nh = -(s32)H;  // top-down
                    memcpy(ih + 8, &nh, 4);
                    ih[12] = 1, ih[14] = 32;
                    fwrite(fh, 1, 14, f);
                    fwrite(ih, 1, 40, f);
                    fwrite(sheet.data(), 1, sheet.size(), f);
                    fclose(f);
                }
            }
        }
    }
    if (dumped) {  // what the draw left in color target 0
        char stem[32];
        snprintf(stem, sizeof(stem), "draw_%u_after", dump_no);
        dump_target(stem);
    }
    clear_draw();
}

bool draw_method(u32 r, u32 arg) {
    if (r == 0x1D78) g_zminmax_written = true;  // (until then the hardware default, clipping on)
    if (r >= 0x0B80 && r < 0x0C00) {  // TRANSFORM_PROGRAM
        if (g_vp_cursor < 512 * 4) g_vp_ucode[g_vp_cursor++] = arg;
        return true;
    }
    if (r >= 0x1F00 && r < 0x1F80) {  // TRANSFORM_CONSTANT
        // debug: GT6_WATCH_VC=<n>[@<seconds>]: log writes to vertex constant n (from that run time on)
        static const char* wv = getenv("GT6_WATCH_VC");
        static const int watch = wv ? atoi(wv) : -1;
        static const u64 watch_from = wv && strchr(wv, '@') ? (u64)(atof(strchr(wv, '@') + 1) * 1e6) : 0;
        static const u64 watch_t0 = host_time_us();
        if (watch >= 0 && (int)g_vc_cursor / 4 == watch && host_time_us() - watch_t0 >= watch_from) {
            static int logged;
            float f;
            memcpy(&f, &arg, 4);
            u32 wea = rsx::debug_method_ea();
            if (logged++ < 40)
                LOGI("vc%d.%u = %g (%08x) via %04x from FIFO word at %08x (after %08x %08x, flip %llu)", watch,
                     g_vc_cursor & 3, f, arg, r, wea, wea >= 8 ? vm_r32(wea - 8) : 0, wea >= 4 ? vm_r32(wea - 4) : 0,
                     (unsigned long long)rsx::g_gcm.flips);
        }
        // GT6 computes some constants on the SPUs, whose floats have no NaN or infinity: 0x7FFFFFFF is
        // their largest number. Without shadow casters its shadow matrix is made of them, and the
        // fragment programs rely on the RSX keeping that finite: they compute w * depth - w, which is 0
        // (lit) for any finite w. GL would read a NaN, and FLT_MAX overflows to infinity in the dot
        // products (inf - inf = NaN, unlit), so it becomes +-2^100: huge, with headroom for products.
        if ((arg & 0x7F800000) == 0x7F800000) arg = (arg & 0x80000000) | 0x71800000;
        if (g_vc_cursor < 468 * 4) g_vp_consts[g_vc_cursor++] = arg;
        return true;
    }
    switch (r) {
    case 0x1E9C: g_vp_cursor = (arg & 511) * 4; return true;   // TRANSFORM_PROGRAM_LOAD
    case 0x1EFC: g_vc_cursor = (arg % 468) * 4; return true;   // TRANSFORM_CONSTANT_LOAD
    case 0x1808:  // SET_BEGIN_END
        if (arg) {
            g_prim = arg;
            clear_draw();
        } else {
            rsx::g_gcm.draws.fetch_add(1, std::memory_order_relaxed);
            flush();
        }
        g_in_begin_end = arg != 0;
        return true;
    case 0x1814:  // DRAW_ARRAYS
        g_indexed = false;
        g_ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1});
        return true;
    case 0x1824:  // DRAW_INDEX_ARRAY
        g_indexed = true;
        g_ranges.push_back({arg & 0xFFFFFF, (arg >> 24) + 1});
        return true;
    case 0x1818: g_inline.push_back(arg); return true;  // INLINE_ARRAY
    case 0x180C:  // ARRAY_ELEMENT16
        g_immediate_idx.push_back(arg & 0xFFFF);
        g_immediate_idx.push_back(arg >> 16);
        return true;
    case 0x1810: g_immediate_idx.push_back(arg); return true;  // ARRAY_ELEMENT32
    default:
        break;
    }
    if (vertex_data_method(r, arg)) return true;
    // plain state registers: stored by the front end; acknowledge the 3D class range
    return r < 0x2000;
}

}  // namespace glr
