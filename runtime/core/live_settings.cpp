// Launcher options that change while the game runs.
//
// Two ways in, one set of options:
// - The launcher writes gt6-launcher.ini the moment an option is changed. A thread here looks at the file's time every
//   0.3 s and, when it changed, reads it again; every live option whose value in the file changed is applied.
// - The in-game settings panel (F1 on the keyboard; L3 and R3 together on a pad) lists the same options over the
//   picture (drawn by core/hud.cpp). Each change is applied at once and written to the ini, so the launcher and the next
//   start see it. While it is open the game gets no pad input.
//
// What is live and how (all were start-up only before):
// - read by the renderers every frame or draw: picture shape, scaling filter, frame rate counter, frame rate cap,
//   anisotropic filtering (sampler objects are keyed by it), motion blur, depth of field, fast visibility checks
//   (vk_renderer.cpp's fv_mode lands what was asked the old way first), bloom (bloom_set);
// - a flag or number the translated code reads: 60 fps replays (g_replay60), shadow distance (g_shadow_far_scale, used
//   the next time the game sets the shadow's far distance), tyre marks (g_skid_delta);
// - game data written in place, as main.cpp did at the start: tyre smoke threshold, smoke duration, wheel blur speed,
//   the crowd's render descriptor (spectators), the race camera's field of view slot (camera_view_set_fov).
// Everything else (resolutions, anti-aliasing, screen shape, renderer, window, vsync, HDR) sizes render targets,
// shaders or the swapchain at the start and still needs a restart.
#include "core/live_settings.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "core/camera_view.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"
#include "rsx/rsx.h"

namespace {

// ---- applying -----------------------------------------------------------------------------------------------------

const u32 SMOKE_THRESHOLD = 0x01145c60;           // rodata, used as (value - 130) / 20 by the wheel effects
const u32 SMOKE_LIFE_LO = 0x01148b74, SMOKE_LIFE_HI = 0x01148b78;  // read only by the smoke emitter f_004d5bd8
const u32 WHEEL_BLUR_SPEED = 0x01139c88;          // read only by f_003badd4
const u32 AUDIENCE_RENDER_OPD = 0x01610798, AUDIENCE_RENDER = 0x0054042c;

u32 g_orig_threshold, g_orig_life_lo, g_orig_life_hi, g_orig_blur_speed;  // as the game has them
u32 g_noop_entry;                                                        // a function that does nothing

u32 fbits(float f) {
    u32 b;
    memcpy(&b, &f, 4);
    return b;
}

// Tyre smoke and marks: GT6 starts both once a wheel value passes 130. That value stays for smoke, and the marks get the
// difference added (see tools/patch_gen.py). Slider: 0 off, 25 the original game, 50 and 75 chosen from tests, 100 far more.
float smoke_threshold(int s) {
    if (s <= 0) return 100000.0f;
    if (s <= 25) return 130.0f + (25 - s) * 1.4f;
    if (s <= 50) return 130.0f - (s - 25) * 2.8f;
    if (s <= 75) return 60.0f - (s - 50) * 0.8f;
    return 40.0f - (std::min(s, 100) - 75) * 0.8f;
}
void apply_tyre(bool startup) {
    const float smoke = smoke_threshold(g_settings.tyre_smoke), marks = smoke_threshold(g_settings.skid_marks);
    vm_w32(SMOKE_THRESHOLD, smoke == 130.0f ? g_orig_threshold : fbits(smoke));
    g_skid_delta = (smoke - marks) / 20.0f;
    if (!startup || g_settings.tyre_smoke != 25 || g_settings.skid_marks != 25)
        LOGI("settings: tyre smoke %d (threshold %g), tyre marks %d (threshold %g)", g_settings.tyre_smoke, smoke, g_settings.skid_marks, marks);
}
// Smoke amount: a factor on the wheel's smoke strength (how far over the threshold, per slip), so a smoking tyre makes
// more or less smoke while the temperature it starts at stays with tyre_smoke. The marks have it taken out again
// (tools/patch_smoke_gain.py). Slider: 0 a quarter, 25 the original game, 50 twice, 100 four times. (Tested 14 Nov: in a
// full burnout every wheel already smokes every frame at full strength, so it shows mostly in lighter slides.)
void apply_smoke_amount(bool startup) {
    const int s = std::min(std::max(g_settings.smoke_amount, 0), 100);
    g_smoke_gain = s <= 25 ? 0.25f + 0.75f * (float)s / 25.0f : 1.0f + (float)(s - 25) / 25.0f;
    if (!startup || s != 25) LOGI("settings: smoke amount %d (x%g)", s, g_smoke_gain);
}
// 60 fps replays: f_001f90fc draws heavy scenes at every second vblank; this keeps them at every vblank.
void apply_replay(bool startup) {
    g_replay60 = g_settings.replay_60fps;
    if (!startup || g_replay60) LOGI("settings: 60 fps replays and TV camera shots %s", g_replay60 ? "on" : "off");
}
// Shadow distance: scales what the translated setter f_008bd2b4 stores as the shadow map's far distance.
void apply_shadow_distance(bool startup) {
    const int percent = std::min(std::max(g_settings.shadow_distance, 100), 400);
    g_shadow_far_scale = (float)percent / 100.0f;
    if (!startup || percent != 100) LOGI("settings: shadow distance %d%%", percent);
}
// Smoke duration: each smoke particle's life is a random 0.8-1.0 of what the wheel asks for.
void apply_smoke_duration(bool startup) {
    const int s = std::min(std::max(g_settings.smoke_duration, 0), 100);
    if (s == 25) {
        vm_w32(SMOKE_LIFE_LO, g_orig_life_lo);
        vm_w32(SMOKE_LIFE_HI, g_orig_life_hi);
        if (!startup) LOGI("settings: smoke duration 25 (as the original game)");
        return;
    }
    const float rate = s < 25 ? 0.5f + s / 50.0f : 1.0f + (s - 25) / 25.0f;
    vm_w32(SMOKE_LIFE_LO, fbits(0.8f * rate));
    vm_w32(SMOKE_LIFE_HI, fbits(rate));
    LOGI("settings: smoke duration %d (x%g)", s, rate);
}
// Wheel blur off: GT6 picks the ROT_ tyre materials over the STATIC_ ones above a wheel speed, and the largest float
// means it never does. The rims' blur constant is changed per draw (glr::fp_constants), so it follows g_settings.
void apply_wheel_blur(bool startup) {
    vm_w32(WHEEL_BLUR_SPEED, g_settings.wheel_blur ? g_orig_blur_speed : 0x7f7fffff);
    if (!startup || !g_settings.wheel_blur) LOGI("settings: wheel blur %s", g_settings.wheel_blur ? "on" : "off");
}
// Spectators off: GTCourse::AudienceManager's render (only reached through its vtable) draws the people into the sheet
// the tracks' crowd geometry samples. Pointing its descriptor at a function that does nothing leaves the sheet as it is
// (empty, when it is off from the start).
void apply_spectators(bool startup) {
    const u32 now = vm_r32(AUDIENCE_RENDER_OPD);
    if (now != AUDIENCE_RENDER && now != g_noop_entry) {
        if (!g_settings.spectators) LOGW("spectators off: no AudienceManager render at %08x", AUDIENCE_RENDER_OPD);
        return;
    }
    vm_w32(AUDIENCE_RENDER_OPD, g_settings.spectators ? AUDIENCE_RENDER : g_noop_entry);
    if (!startup || !g_settings.spectators) LOGI("spectators %s", g_settings.spectators ? "on" : "off");
}

// ---- the options --------------------------------------------------------------------------------------------------

struct Choice {
    int value;
    const char* label;
};
struct Item {
    const char* key;
    const char* label;
    int Settings::*ip;   // an int option, or
    bool Settings::*bp;  // a toggle
    int lo, hi, step;    // a range, when there are no choices
    std::vector<Choice> choices;
    bool vulkan_only;
    void (*apply)(bool startup);
    bool next_track = false;  // the game only picks it up when a track loads (seen in a race: the crowd stays as drawn)
};
void apply_none(bool) {}
void apply_bloom(bool) {
    bloom_set(g_settings.bloom);
    LOGI("settings: bloom %d", g_settings.bloom);
}
void apply_fov(bool) {
    camera_view_set_fov(g_settings.fov);
    LOGI("settings: race camera field of view %+d degrees", g_settings.fov);
}

const std::vector<Item>& items() {
    static const std::vector<Item> list = {
        {"bloom", "Bloom", &Settings::bloom, nullptr, 0, 100, 5, {}, false, apply_bloom},
        {"motion_blur", "Motion blur", nullptr, &Settings::motion_blur, 0, 1, 1, {}, false, apply_none},
        {"depth_of_field", "Depth of field", nullptr, &Settings::depth_of_field, 0, 1, 1, {}, false, apply_none},
        {"replay_60fps", "60 fps replays", nullptr, &Settings::replay_60fps, 0, 1, 1, {}, false, apply_replay},
        {"fast_visibility", "Fast visibility checks", nullptr, &Settings::fast_visibility, 0, 1, 1, {}, true, apply_none},
        {"spectators", "Spectators", nullptr, &Settings::spectators, 0, 1, 1, {}, false, apply_spectators, true},
        {"tyre_smoke", "Smoke start", &Settings::tyre_smoke, nullptr, 0, 100, 5, {}, false, apply_tyre},
        {"smoke_amount", "Smoke amount", &Settings::smoke_amount, nullptr, 0, 100, 5, {}, false, apply_smoke_amount},
        {"smoke_duration", "Smoke duration", &Settings::smoke_duration, nullptr, 0, 100, 5, {}, false, apply_smoke_duration},
        {"skid_marks", "Tyre marks", &Settings::skid_marks, nullptr, 0, 100, 5, {}, false, apply_tyre},
        {"wheel_blur", "Tyre blur", nullptr, &Settings::wheel_blur, 0, 1, 1, {}, false, apply_wheel_blur},
        {"shadow_distance", "Shadow distance", &Settings::shadow_distance, nullptr, 0, 0, 0,
         {{100, "Original"}, {150, "1.5x"}, {200, "2x"}, {300, "3x"}}, false, apply_shadow_distance, true},
        {"fov", "Field of view", &Settings::fov, nullptr, 0, 0, 0,
         {{-10, "10\xC2\xB0 narrower"}, {-5, "5\xC2\xB0 narrower"}, {0, "Original"}, {5, "5\xC2\xB0 wider"}, {10, "10\xC2\xB0 wider"},
          {15, "15\xC2\xB0 wider"}, {20, "20\xC2\xB0 wider"}, {30, "30\xC2\xB0 wider"}},
         false, apply_fov},
        {"aniso_filter", "Anisotropic filtering", &Settings::aniso_filter, nullptr, 0, 0, 0,
         {{0, "Off"}, {2, "2x"}, {4, "4x"}, {8, "8x"}, {16, "16x"}}, false, apply_none},
        {"aspect", "Picture shape", &Settings::aspect, nullptr, 0, 0, 0, {{0, "Keep shape"}, {1, "Stretch to window"}, {2, "Whole-number scaling"}},
         false, apply_none},
        {"filter", "Scaling filter", &Settings::filter, nullptr, 0, 0, 0, {{0, "Smooth"}, {1, "Sharp"}}, false, apply_none},
        {"fps_cap", "Frame rate cap", &Settings::fps_cap, nullptr, 0, 0, 0, {{0, "No cap"}, {30, "30 fps"}, {60, "60 fps"}, {120, "120 fps"}},
         false, apply_none},
        {"fps_overlay", "Frame rate counter", nullptr, &Settings::fps_overlay, 0, 1, 1, {}, false, apply_none},
    };
    return list;
}
bool shown(const Item& it) { return !it.vulkan_only || g_settings.renderer == 1; }

int get(const Settings& s, const Item& it) { return it.bp ? (s.*it.bp ? 1 : 0) : s.*it.ip; }
void put(Settings& s, const Item& it, int v) {
    if (it.bp) s.*it.bp = v != 0;
    else s.*it.ip = v;
}
std::string value_label(const Item& it, int v) {
    if (it.bp) return v ? "On" : "Off";
    for (const Choice& c : it.choices)
        if (c.value == v) return c.label;
    return std::to_string(v);
}
// The value one step along (dir -1 or 1), or the same at the end.
int step(const Item& it, int v, int dir) {
    if (it.bp) return dir > 0 ? 1 : 0;
    if (it.choices.empty()) {  // (a value off the steps goes to the next step that way)
        int down = (int)std::floor((double)v / it.step) * it.step, up = down == v ? v : down + it.step;
        return std::min(std::max(dir > 0 ? (up == v ? v + it.step : up) : (down == v ? v - it.step : down), it.lo), it.hi);
    }
    int i = -1;  // the last choice at or below v
    for (int k = 0; k < (int)it.choices.size(); k++)
        if (it.choices[k].value <= v) i = k;
    const bool exact = i >= 0 && it.choices[i].value == v;
    int j = exact ? i + dir : dir > 0 ? i + 1 : i;
    j = std::min(std::max(j, 0), (int)it.choices.size() - 1);
    return it.choices[j].value;
}

// ---- the ini ------------------------------------------------------------------------------------------------------

std::string g_ini;
Settings g_file;       // what the ini held when last read (or written here)
FILETIME g_ini_time;   // its time then
std::mutex g_mutex;    // the panel's changes and the watcher

bool file_time(FILETIME& t) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExA(g_ini.c_str(), GetFileExInfoStandard, &a)) return false;
    t = a.ftLastWriteTime;
    return true;
}

// The key's line replaced (or added at the end), through a temporary file as the launcher writes it.
bool write_key(const char* key, const std::string& value) {
    FILE* f = fopen(g_ini.c_str(), "rb");
    std::string text;
    if (f) {
        char buf[4096];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
        fclose(f);
    }
    const std::string line = std::string(key) + "=" + value;
    bool done = false;
    std::string out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        std::string l = text.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
        pos = end == std::string::npos ? text.size() : end + 1;
        const bool cr = !l.empty() && l.back() == '\r';
        if (cr) l.pop_back();
        size_t a = l.find_first_not_of(" \t"), eq = l.find('=');
        if (!done && a != std::string::npos && eq != std::string::npos && l[a] != '#' && l[a] != ';') {
            std::string k = l.substr(a, eq - a);
            while (!k.empty() && (k.back() == ' ' || k.back() == '\t')) k.pop_back();
            if (k == key) {
                l = line;
                done = true;
            }
        }
        out += l + (cr ? "\r\n" : "\n");
    }
    if (!done) out += line + "\r\n";
    const std::string tmp = g_ini + ".game.tmp";
    FILE* w = fopen(tmp.c_str(), "wb");
    if (!w) return false;
    const bool ok = fwrite(out.data(), 1, out.size(), w) == out.size();
    fclose(w);
    return ok && MoveFileExA(tmp.c_str(), g_ini.c_str(), MOVEFILE_REPLACE_EXISTING);
}

bool write_key(const char* key, int v) { return write_key(key, std::to_string(v)); }

// The file changed: the live options whose value in it changed take that value.
bool reread() {
    Settings n;
    if (!settings_parse(g_ini, n)) {  // (being replaced right now: tried again on the next look)
        LOGI("settings: %s could not be read just now", g_ini.c_str());
        return false;
    }
    for (const Item& it : items()) {
        const int v = get(n, it);
        if (v == get(g_file, it)) continue;
        LOGI("settings: %s = %d (changed in the launcher)", it.key, v);
        put(g_settings, it, v);
        it.apply(false);
    }
    const bool restart = n.renderer != g_file.renderer || n.res_height != g_file.res_height || n.res_scale != g_file.res_scale ||
                         n.mirror_res != g_file.mirror_res || n.glare_res != g_file.glare_res || n.shadow_res != g_file.shadow_res ||
                         n.anti_aliasing != g_file.anti_aliasing || n.wide_aspect != g_file.wide_aspect || n.vsync != g_file.vsync;
    if (restart) LOGI("settings: a change in the launcher needs a restart of the game to show");
    g_file = n;
    return true;
}

// ---- the panel ----------------------------------------------------------------------------------------------------

std::atomic<bool> g_open{false}, g_swallow{false}, g_dump{false};
std::atomic<int> g_sel{0};
std::string g_status;  // (under g_mutex)

std::vector<const Item*> visible() {
    std::vector<const Item*> v;
    for (const Item& it : items())
        if (shown(it)) v.push_back(&it);
    return v;
}

const Item& selected_item() {
    std::vector<const Item*> v = visible();
    return *v[std::min(std::max(g_sel.load(), 0), (int)v.size() - 1)];
}

void set_to(const Item& it, int nv) {
    if (nv == get(g_settings, it)) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    put(g_settings, it, nv);
    it.apply(false);
    LOGI("settings: %s = %d (in-game panel)", it.key, nv);
    if (!g_ini.empty() && write_key(it.key, nv)) {
        put(g_file, it, nv);  // (so the watcher does not apply it again)
        file_time(g_ini_time);
        g_status = std::string(it.label) + ": " + value_label(it, nv) + (it.next_track ? ". Shows from the next track. Saved." : ". Saved.");
    } else {
        g_status = std::string(it.label) + ": " + value_label(it, nv) + (g_ini.empty() ? "" : ". Couldn't save it.");
    }
}

struct XState {
    DWORD packet;
    WORD buttons;
    BYTE lt, rt;
    SHORT lx, ly, rx, ry;
};
typedef DWORD(WINAPI* PFN_XInputGetState)(DWORD, XState*);

void run() {
    PFN_XInputGetState xinput = nullptr;
    for (const wchar_t* dll : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"})
        if (HMODULE h = LoadLibraryW(dll)) {
            xinput = (PFN_XInputGetState)(void*)GetProcAddress(h, "XInputGetState");
            if (xinput) break;
        }
    enum { B_UP = 1, B_DOWN = 2, B_LEFT = 4, B_RIGHT = 8, B_OK = 16, B_BACK = 32, B_TOGGLE = 64 };
    u32 prev = 0;
    u64 held_since = 0, last_repeat = 0, last_check = 0;
    for (;;) {
        Sleep(15);
        const u64 now = host_time_us();
        if (!g_ini.empty() && now - last_check > 300000) {  // the launcher changed something?
            last_check = now;
            FILETIME t;
            if (file_time(t) && CompareFileTime(&t, &g_ini_time) != 0) {
                std::lock_guard<std::mutex> lk(g_mutex);
                if (reread()) g_ini_time = t;
            }
        }
        u32 b = 0;
        bool kb_any = false;  // any key the game or the panel uses (the game is not given one that closed the panel)
        const bool fg = GetForegroundWindow() == FindWindowW(L"GT6Native", nullptr);
        if (fg) {
            auto key = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
            for (int vk : {VK_F1, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_RETURN, VK_ESCAPE, VK_BACK, (int)'Z', (int)'X', (int)'C', (int)'V'})
                kb_any |= key(vk);
            if (key(VK_F1)) b |= B_TOGGLE;
            if (g_open) {
                if (key(VK_UP)) b |= B_UP;
                if (key(VK_DOWN)) b |= B_DOWN;
                if (key(VK_LEFT)) b |= B_LEFT;
                if (key(VK_RIGHT)) b |= B_RIGHT;
                if (key(VK_RETURN) || key('Z')) b |= B_OK;
                if (key(VK_ESCAPE) || key(VK_BACK) || key('X')) b |= B_BACK;
            }
        }
        XState xs{};
        u32 pad_any = 0;
        if (fg && xinput && xinput(0, &xs) == 0) {  // (only with the game in front: the pad may be in use elsewhere)
            const WORD w = xs.buttons;
            pad_any = w | (xs.lt > 30) | (xs.rt > 30) << 1;
            if ((w & 0x00C0) == 0x00C0) b |= B_TOGGLE;  // L3 + R3
            if (g_open) {
                if (w & 0x0001 || xs.ly > 16000) b |= B_UP;
                if (w & 0x0002 || xs.ly < -16000) b |= B_DOWN;
                if (w & 0x0004 || xs.lx < -16000) b |= B_LEFT;
                if (w & 0x0008 || xs.lx > 16000) b |= B_RIGHT;
                if (w & 0x1000) b |= B_OK;
                if (w & 0x2000) b |= B_BACK;
            }
        }
        // Test aid: GT6_LIVE_TEST=<seconds>:<open|up|down|left|right|ok|back|dump>,... presses panel buttons at those times
        // after the start, without a window in front; dump writes the next overlay picture to live_panel_<n>.bmp.
        {
            struct TestPress {
                double t;
                std::string what;
                bool done;
            };
            static std::vector<TestPress> script = [] {
                std::vector<TestPress> v;
                const char* e = getenv("GT6_LIVE_TEST");
                for (const char* p = e; p && *p;) {
                    const char* c = strchr(p, ':');
                    const char* end = strchr(p, ',');
                    if (!end) end = p + strlen(p);
                    if (c && c < end) v.push_back({atof(p), std::string(c + 1, end), false});
                    p = *end ? end + 1 : end;
                }
                return v;
            }();
            static const u64 t0 = host_time_us();
            for (TestPress& tp : script)
                if (!tp.done && ((double)now - (double)t0) / 1e6 >= tp.t) {
                    tp.done = true;
                    LOGI("live test: %s", tp.what.c_str());
                    const std::string& w = tp.what;
                    b |= w == "open" ? B_TOGGLE : w == "up" ? B_UP : w == "down" ? B_DOWN : w == "left" ? B_LEFT : w == "right" ? B_RIGHT
                       : w == "ok" ? B_OK : w == "back" ? B_BACK : 0;
                    if (w == "dump") g_dump = true;
                    if (w != "dump") prev &= ~b;  // (a press even if the same button was pressed just before)
                    break;
                }
        }
        const u32 pressed = b & ~prev;
        // held arrows repeat: after 0.4 s, then every 0.09 s
        u32 rep = 0;
        if (b & (B_UP | B_DOWN | B_LEFT | B_RIGHT)) {
            if (pressed & (B_UP | B_DOWN | B_LEFT | B_RIGHT)) held_since = last_repeat = now;
            else if (now - held_since > 400000 && now - last_repeat > 90000) {
                rep = b & (B_UP | B_DOWN | B_LEFT | B_RIGHT);
                last_repeat = now;
            }
        }
        prev = b;
        const u32 act = pressed | rep;
        if (act & B_TOGGLE) {
            const bool open = !g_open;
            g_open = open;
            g_swallow = true;
            if (open) {
                std::lock_guard<std::mutex> lk(g_mutex);
                g_status = "Changes apply at once and are saved for next time.";
            }
            LOGI("settings panel %s", open ? "open" : "closed");
            continue;
        }
        if (g_open) {
            const int n = (int)visible().size();
            if (act & B_BACK) {
                g_open = false;
                g_swallow = true;
                LOGI("settings panel closed");
            } else {
                if (act & B_UP) g_sel = (g_sel.load() + n - 1) % n;
                if (act & B_DOWN) g_sel = (g_sel.load() + 1) % n;
                const Item& it = selected_item();
                const int cur = get(g_settings, it);
                if (act & B_LEFT) set_to(it, step(it, cur, -1));
                if (act & B_RIGHT) set_to(it, step(it, cur, 1));
                if (act & B_OK) {  // a toggle flips; anything else goes one step up, and from the last back to the first
                    const int up = step(it, cur, 1);
                    set_to(it, it.bp ? !cur : up != cur ? up : it.choices.empty() ? it.lo : it.choices.front().value);
                }
            }
        } else if (g_swallow && !b && !pad_any && !kb_any) {
            g_swallow = false;  // everything that closed it has been let go
        }
    }
}

}  // namespace

void live_settings_startup(const std::string& ini) {
    g_orig_threshold = vm_r32(SMOKE_THRESHOLD);
    g_orig_life_lo = vm_r32(SMOKE_LIFE_LO);
    g_orig_life_hi = vm_r32(SMOKE_LIFE_HI);
    g_orig_blur_speed = vm_r32(WHEEL_BLUR_SPEED);
    if (g_orig_threshold != fbits(130.0f) || g_orig_life_lo != fbits(0.8f) || g_orig_life_hi != fbits(1.0f))
        LOGW("live settings: unexpected game data (%08x %08x %08x): tyre smoke or smoke duration may not change", g_orig_threshold,
             g_orig_life_lo, g_orig_life_hi);
    g_noop_entry = vm_r32(ppu_register_host_fn([](PPUContext&, u8*) {}));
    // (in main.cpp's old order)
    apply_tyre(true);
    apply_replay(true);
    apply_shadow_distance(true);
    apply_smoke_duration(true);
    apply_smoke_amount(true);
    apply_wheel_blur(true);
    apply_spectators(true);
    g_ini = ini;
    if (!g_ini.empty()) {
        settings_parse(g_ini, g_file);
        file_time(g_ini_time);
    }
    // (the launcher looks for this name in GT6.exe to know the game can switch options while it runs)
    LOGI("live_settings: watching %s; settings panel on F1 or L3+R3", g_ini.empty() ? "(no ini)" : g_ini.c_str());
    std::thread(run).detach();
}

bool live_menu_open() { return g_open.load(std::memory_order_relaxed); }
bool live_menu_take_dump() { return g_dump.exchange(false); }
bool live_menu_blocks_pad() { return g_open.load(std::memory_order_relaxed) || g_swallow.load(std::memory_order_relaxed); }

bool live_menu_view(LiveMenuView& v) {
    if (!g_open) return false;
    v.rows.clear();
    for (const Item* it : visible()) {
        const int cur = get(g_settings, *it);
        v.rows.push_back({it->label, value_label(*it, cur), step(*it, cur, -1) == cur, step(*it, cur, 1) == cur});
    }
    v.selected = std::min(std::max(g_sel.load(), 0), (int)v.rows.size() - 1);
    std::lock_guard<std::mutex> lk(g_mutex);
    v.status = g_status;
    return true;
}

// A key the game itself changes (the in-game HUD editor's positions, core/hud.cpp), written to the ini at once.
bool live_settings_save(const char* key, const std::string& value) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_ini.empty() || !write_key(key, value)) return false;
    file_time(g_ini_time);
    return true;
}
