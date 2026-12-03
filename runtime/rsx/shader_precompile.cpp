// GT6.exe --precompile (the launcher's Build shader cache button): no game. Each renderer, resolution and upscaler
// keeps its own cache folder with the list of the programs the game has used (manifest.bin, with their microcode).
// Here every Vulkan list gets every program any of them has seen, then every Vulkan folder (and an OpenGL player's
// own folder, from its own list) is built at once, each by its own
// GT6.exe --precompile-one <folder> (settings that pick that folder, one process per folder so they all run side by
// side), and the process exits when they have all finished.
// Progress goes to stdout as "precompile <done> <total>" lines: the sums over the folders.
#include <windows.h>

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "core/common.h"
#include "core/settings.h"
#include "core/camera_view.h"
#include "rsx/rsx.h"

namespace glr {
bool fp_is_junk(const u8* ucode, u32 size);  // (rsx/gl/gl_fp.cpp)
void precompile_slice(u32 k, u32 n);         // (rsx/gl/gl_draw.cpp)
}
namespace vkr {
bool upscale_wanted();                  // (rsx/vk/vk_upscale.cpp)
void precompile_threads(unsigned n);    // (rsx/vk/vk_shaders.cpp)
}
void gl_renderer_precompile();
bool vk_renderer_precompile();  // false: this PC cannot run Vulkan

void precompile_progress(u32 done, u32 total) {
    printf("precompile %u %u\n", done, total);
    fflush(stdout);
}

static const char* const kDirs[] = {"shader_cache", "shader_cache_hr", "shader_cache_wide2", "shader_cache_hud2",
                                    "shader_cache_vk", "shader_cache_vk_hr", "shader_cache_vk_up"};
static constexpr DWORD kNoVulkan = 3, kNotThisFolder = 4;  // --precompile-one exit codes that are not failures

// The records of one manifest.bin, in the newest format. A run killed mid-write leaves a partial last record: it's dropped.
static std::vector<u8> read_manifest(const std::string& path, std::unordered_set<u64>* seen) {
    std::vector<u8> out;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return out;
    for (;;) {
        u32 h[13] = {};
        if (fread(h, 4, 12, f) != 12 || (h[0] != 0x4D365447 && h[0] != 0x4E365447)) break;
        if (h[0] == 0x4E365447 && fread(&h[12], 4, 1, f) != 1) break;
        h[0] = 0x4E365447;
        const size_t body = h[4] * 4ull + h[5];
        if (h[3] + h[4] / 4 > 512 || body > (1u << 24)) break;
        std::vector<u8> code(body);
        if (fread(code.data(), 1, body, f) != body) break;
        const u64 ph = (u64)h[2] << 32 | h[1];
        if (glr::fp_is_junk(code.data() + h[4] * 4ull, h[5])) continue;  // (so a merge drops them and passes none on)
        if (!seen->insert(ph).second) continue;
        out.insert(out.end(), (const u8*)h, (const u8*)h + sizeof(h));
        out.insert(out.end(), code.begin(), code.end());
    }
    fclose(f);
    return out;
}

// The target's own records first (its order), then what only the other folders have seen.
static void merge_manifests(const char* target) {
    std::unordered_set<u64> seen;
    const std::string path = std::string(target) + "\\manifest.bin", tmp = path + ".tmp";
    std::vector<u8> all = read_manifest(path, &seen);
    const size_t own = seen.size();
    for (const char* d : kDirs) {
        if (!strcmp(d, target)) continue;
        std::vector<u8> more = read_manifest(std::string(d) + "\\manifest.bin", &seen);
        all.insert(all.end(), more.begin(), more.end());
    }
    LOGI("precompile: %s knows %zu programs, %zu more from the other caches", target, own, seen.size() - own);
    CreateDirectoryA(target, nullptr);
    if (FILE* f = fopen(tmp.c_str(), "wb")) {
        bool ok = all.empty() || fwrite(all.data(), 1, all.size(), f) == all.size();
        fclose(f);
        if (ok) MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
}

// The folders these settings use (as cache_dir in gl_draw.cpp and cache_path in vk_shaders.cpp).
static std::string gl_dir() {
    return g_settings.hud_edges ? "shader_cache_hud2" : camera_view_wide_aspect() > 16.0f / 9.0f + 1e-3f ? "shader_cache_wide2" : g_settings.res_custom ? "shader_cache_hr" : "shader_cache";
}
static std::string vk_dir() { return vkr::upscale_wanted() ? "shader_cache_vk_up" : g_settings.res_custom ? "shader_cache_vk_hr" : "shader_cache_vk"; }

// ---- one folder: GT6.exe --precompile-one <folder>, started by the one below with settings that pick it --------------
// (OpenGL: --precompile-slice k n, this process builds part k of n of the list)
void shader_precompile_one(const std::string& dir, unsigned threads, unsigned slice, unsigned slices) {
    if (dir.rfind("shader_cache_vk", 0) == 0) {
        if (vk_dir() != dir) {  // e.g. TAA without the upscaler's DLL next to GT6.exe
            LOGW("precompile: these settings use %s, not %s: nothing to build", vk_dir().c_str(), dir.c_str());
            ExitProcess(kNotThisFolder);
        }
        vkr::precompile_threads(threads);
        if (vk_renderer_precompile()) ExitProcess(0);
        LOGW("precompile: Vulkan is not available on this PC");
        ExitProcess(kNoVulkan);
    }
    if (gl_dir() != dir) {
        LOGW("precompile: these settings use %s, not %s: nothing to build", gl_dir().c_str(), dir.c_str());
        ExitProcess(kNotThisFolder);
    }
    glr::precompile_slice(slice, slices);
    // OpenGL needs a window for its context, and the thread that pumps its messages
    g_settings.hidden_window = true;
    std::thread([] {
        gl_renderer_precompile();
        ExitProcess(0);
    }).detach();
    rsx::display_loop();
}

// ---- every folder -------------------------------------------------------------------------------------------------
struct Child {
    std::string dir;
    unsigned slice = 0, slices = 1;
    HANDLE proc = nullptr;
    std::atomic<u32> done{0}, total{0};
    std::atomic<bool> reported{false}, exited{false};
    DWORD code = 1;
    u64 t0 = 0, t1 = 0;
};

static void child_reader(Child* c, HANDLE out) {
    std::string pending;
    char buf[512];
    DWORD got;
    while (ReadFile(out, buf, sizeof(buf), &got, nullptr) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            unsigned a, b;
            if (sscanf(pending.c_str(), "precompile %u %u", &a, &b) == 2) {
                c->total = b;
                c->done = a;
                c->reported = true;
            }
            pending.erase(0, nl + 1);
        }
    }
    CloseHandle(out);
    WaitForSingleObject(c->proc, INFINITE);
    GetExitCodeProcess(c->proc, &c->code);
    c->t1 = host_time_us();
    c->exited = true;
}

// The settings lines that pick a folder, after the player's own (a later line wins). What the folder doesn't decide
// (wide picture, HUD position, anti-aliasing other than TAA) stays the player's, so the folder they play gets their
// variant of each program. One screen everywhere but in Vulkan's high-resolution folder (true triple turns TAA off,
// and changes the programs: a triple player's variant goes there).
static std::string overrides_for(const std::string& dir) {
    const int h = g_settings.res_height > 0 ? g_settings.res_height : 1440;  // (the programs only change with it on, not with its size)
    const int aa = g_settings.anti_aliasing == 5 ? 0 : g_settings.anti_aliasing;
    const std::string native = "res_height=0\nmirror_res=0\nglare_res=0\nshadow_res=0\nwide_aspect=0\nanti_aliasing=0\n";
    const std::string wide = "wide_aspect=" + std::to_string(g_settings.wide_aspect == 1 || g_settings.wide_aspect == 2 ? g_settings.wide_aspect : 1) + "\n";
    std::string s = "\n# --precompile-one " + dir + "\n" + (dir == "shader_cache_vk_hr" ? "" : "display_layout=0\n");
    if (dir == "shader_cache_vk") s += "renderer=1\n" + native;
    else if (dir == "shader_cache_vk_hr") s += "renderer=1\nres_height=" + std::to_string(h) + "\nanti_aliasing=" + std::to_string(aa) + "\n";
    else if (dir == "shader_cache_vk_up") s += "renderer=1\nres_height=" + std::to_string(h) + "\nanti_aliasing=taa\n";
    else if (dir == "shader_cache") s += "renderer=0\n" + native;
    else if (dir == "shader_cache_hr") s += "renderer=0\nwide_aspect=0\nres_height=" + std::to_string(h) + "\nanti_aliasing=" + std::to_string(aa) + "\n";
    else if (dir == "shader_cache_wide2") s += "renderer=0\n" + wide + "hud_position=0\nanti_aliasing=" + std::to_string(aa) + "\n";
    else if (dir == "shader_cache_hud2") s += "renderer=0\n" + wide + "hud_position=1\nanti_aliasing=" + std::to_string(aa) + "\n";
    return s;
}

static std::string read_file(const std::string& path) {
    std::string s;
    if (FILE* f = fopen(path.c_str(), "rb")) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) s.append(buf, n);
        fclose(f);
    }
    return s;
}

static std::string log_name(const Child& c) {
    return c.slices > 1 ? "precompile_" + std::to_string(c.slice + 1) + ".log" : "precompile.log";
}
static std::string ini_name(const Child& c) {
    char tmp_dir[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp_dir);
    return std::string(tmp_dir) + "gt6_precompile_" + c.dir + "_" + std::to_string(c.slice + 1) + ".ini";
}

static bool start_child(Child* c, const std::string& config, unsigned threads, HANDLE job) {
    char exe[MAX_PATH];
    GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const std::string ini = ini_name(*c);
    if (FILE* f = fopen(ini.c_str(), "wb")) {
        const std::string text = read_file(config) + overrides_for(c->dir);
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
    } else {
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd, wr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    std::string cmd = "\"" + std::string(exe) + "\" --config \"" + ini + "\" --precompile-one " + c->dir + " --precompile-threads " + std::to_string(threads) +
                      " --precompile-slice " + std::to_string(c->slice) + " " + std::to_string(c->slices);
    CreateDirectoryA(c->dir.c_str(), nullptr);
    SetEnvironmentVariableA("GT6_LOG_FILE", (c->dir + "\\" + log_name(*c)).c_str());  // (the child's log: gt6.log is this process's)
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = wr;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessA(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &si, &pi);
    SetEnvironmentVariableA("GT6_LOG_FILE", nullptr);
    CloseHandle(wr);
    if (!ok) {
        CloseHandle(rd);
        return false;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);  // (Cancel in the launcher ends this process: the job ends the children with it)
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    c->proc = pi.hProcess;
    c->t0 = host_time_us();
    std::thread(child_reader, c, rd).detach();
    return true;
}

void shader_precompile_run(const std::string& config) {
    const u64 t0 = host_time_us();
    // Which folders: the three Vulkan ones always (a folder these settings can't use, or no Vulkan at all, ends its
    // process with nothing built), each given every program any folder has seen. OpenGL: only the player's own folder
    // when they play OpenGL, from its own list. (3 Dec 2026, OpenGL with the merged list and its binaries built here:
    // 2 races of 2 far worse than before, down to 4-22 fps with an 8.6 s freeze; cause not measured. So OpenGL's
    // folders are left as the game wrote them.)
    std::vector<std::string> targets = {"shader_cache_vk", "shader_cache_vk_hr", "shader_cache_vk_up"};
    for (const std::string& t : targets) merge_manifests(t.c_str());
    if (g_settings.renderer != 1) targets.push_back(gl_dir());
    LOGI("precompile: lists merged in %.1f s", (host_time_us() - t0) / 1e6);

    HANDLE job = CreateJobObjectA(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof(li));
    }
    // Vulkan builds pipelines on as many threads as it is given; OpenGL's driver builds one program at a time, so each
    // OpenGL folder is shared out between a quarter as many processes as there are cores. Everything runs at once,
    // each Vulkan folder with a thread per core: the cores stay busy until the last one is done.
    // (16 threads, 2 Dec 2026, one OpenGL process per folder: Vulkan's three done at 146 s, OpenGL's at 352-376 s.)
    const unsigned cores = std::max(2u, std::thread::hardware_concurrency());
    std::vector<std::unique_ptr<Child>> kids;
    for (const std::string& t : targets) {
        const unsigned n = t.rfind("shader_cache_vk", 0) == 0 ? 1 : std::max(1u, cores / 4);
        for (unsigned k = 0; k < n; k++) {
            auto c = std::make_unique<Child>();
            c->dir = t;
            c->slice = k;
            c->slices = n;
            if (start_child(c.get(), config, cores, job)) kids.push_back(std::move(c));
            else LOGE("precompile: cannot start the build of %s (part %u of %u)", t.c_str(), k + 1, n);
        }
    }
    // One bar: the sums, once every folder has said how much it has to do (so the total doesn't grow under the bar).
    u32 last_done = ~0u, last_total = ~0u;
    for (;;) {
        bool all_exited = true, all_known = true;
        u32 done = 0, total = 0;
        for (auto& c : kids) {
            const bool ex = c->exited;
            all_exited &= ex;
            if (ex && c->code != 0) continue;  // (nothing built: no Vulkan, or not its folder)
            if (!c->reported) {
                all_known &= ex;
                continue;
            }
            done += c->done;
            total += c->total;
        }
        if (all_known && (done != last_done || total != last_total)) {
            precompile_progress(done, total);
            last_done = done;
            last_total = total;
        }
        if (all_exited) break;
        Sleep(200);
    }
    DWORD result = 0;
    for (auto& c : kids) {
        const bool fine = c->code == 0 || c->code == kNoVulkan || c->code == kNotThisFolder;
        LOGI("precompile: %s (part %u of %u): %s, %u of %u, %.1f s (log: %s\\%s)", c->dir.c_str(), c->slice + 1, c->slices,
             c->code == 0 ? "built" : c->code == kNoVulkan ? "no Vulkan on this PC" : c->code == kNotThisFolder ? "not usable with this PC's files" : "FAILED",
             (u32)c->done, (u32)c->total, (c->t1 - c->t0) / 1e6, c->dir.c_str(), log_name(*c).c_str());
        if (!fine) result = 1;
        CloseHandle(c->proc);
        DeleteFileA(ini_name(*c).c_str());
    }
    LOGI("precompile: every folder done in %.1f s", (host_time_us() - t0) / 1e6);
    ExitProcess(result);
}
