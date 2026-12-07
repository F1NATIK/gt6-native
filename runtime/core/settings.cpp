#include "core/settings.h"
int g_course_tree_limit = 0;  // levels the course maker's collision tree may reach, 0 for no limit

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "core/common.h"

Settings g_settings;
float g_skid_delta;
float g_smoke_gain = 1.0f;

// Ask hybrid-graphics drivers (laptops with an integrated and a discrete GPU) for the discrete one.
extern "C" {
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
}

void settings_log(const std::string& path) {
    const Settings& s = g_settings;
    LOGI("settings from %s: renderer %s, %s %dx%d on display %d, video %s, vsync %d, fps cap %d, aspect %d, "
         "filter %d, fps counter %d, anisotropic filtering %s",
         path.c_str(), s.renderer == 1 ? "Vulkan" : "OpenGL",
         s.window_mode == 1 ? "borderless full screen" : "window", s.window_width, s.window_height, s.monitor,
         s.video_mode == 1 ? "1080p" : "720p", s.vsync, s.fps_cap, s.aspect, s.filter, s.fps_overlay,
         s.aniso_filter > 1 ? (std::to_string(s.aniso_filter) + "x").c_str() : "as the game asks");
    if (!s.gpu.empty()) LOGI("settings: GPU '%s' (used by Vulkan; OpenGL uses the display's GPU)", s.gpu.c_str());
}

static std::atomic<float> g_bloom_k{-1.0f};  // -1: not worked out yet
float bloom_strength() {
    float k = g_bloom_k.load(std::memory_order_relaxed);
    if (k < 0) {
        const char* e = getenv("GT6_BLOOM");
        const int v = e ? atoi(e) : g_settings.bloom;
        if (v != 50) LOGI("settings: bloom %d", v);
        k = (v < 0 ? 0 : v > 100 ? 100 : v) / 50.0f;
        g_bloom_k.store(k, std::memory_order_relaxed);
    }
    return k;
}
void bloom_set(int v) { g_bloom_k.store((v < 0 ? 0 : v > 100 ? 100 : v) / 50.0f, std::memory_order_relaxed); }

std::string settings_default_path() {
    char path[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
    std::string s(path, n);
    size_t slash = s.find_last_of("\\/");
    return (slash == std::string::npos ? std::string() : s.substr(0, slash + 1)) + "gt6-launcher.ini";
}

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

bool settings_load(const std::string& path) { return settings_parse(path, g_settings); }

bool settings_parse(const std::string& path, Settings& s) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return false;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        std::string l = trim(line);
        if (l.empty() || l[0] == '#' || l[0] == ';' || l[0] == '[') continue;
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(l.substr(0, eq)), v = trim(l.substr(eq + 1));
        int n = atoi(v.c_str());
        if (k == "iso") s.iso = v;
        else if (k == "hdd0_read") s.hdd0_read = v;
        else if (k == "hdd0") s.hdd0 = v;
        else if (k == "flash") s.flash = v;
        else if (k == "elf") s.elf = v;
        else if (k == "modules") s.modules = v;
        else if (k == "renderer") s.renderer = n;
        else if (k == "gpu") s.gpu = v;
        else if (k == "window_mode") s.window_mode = n;
        else if (k == "window_width") s.window_width = n;
        else if (k == "window_height") s.window_height = n;
        else if (k == "monitor") s.monitor = n;
        else if (k == "video_mode") s.video_mode = n;
        else if (k == "vsync") s.vsync = n != 0;
        else if (k == "fps_cap") s.fps_cap = n;
        else if (k == "aspect") s.aspect = n;
        else if (k == "filter") s.filter = n;
        else if (k == "fps_overlay") s.fps_overlay = n != 0;
        else if (k == "hdr_output") s.hdr_output = n != 0;
        else if (k == "hdr_paper_white") s.hdr_paper_white = n;
        else if (k == "hdr_peak") s.hdr_peak = n;
        else if (k == "hdr_black") s.hdr_black = n;
        else if (k == "hdr_calibrated") s.hdr_calibrated = n != 0;
        else if (k == "spectators") s.spectators = n != 0;
        else if (k == "res_scale") s.res_scale = (float)atof(v.c_str());
        else if (k == "res_height") s.res_height = n;
        else if (k == "mirror_res") s.mirror_res = n;
        else if (k == "glare_res") s.glare_res = n;
        else if (k == "shadow_res") s.shadow_res = n;
        else if (k == "fov") s.fov = n;
        else if (k == "wide_aspect") s.wide_aspect = n;
        else if (k == "display_layout") s.display_layout = n;  // triple screens (core/triple.cpp)
        else if (k == "span_monitors") s.span_monitors = v;
        else if (k == "span_res") s.span_res = n;
        else if (k == "span_bezel_px") s.span_bezel_px = n;
        else if (k == "triple_angle") s.triple_angle = n;
        else if (k == "triple_bezel_mm") s.triple_bezel_mm = n;
        else if (k == "triple_size_in") s.triple_size_in = n;
        else if (k == "triple_eye_cm") s.triple_eye_cm = n;
        else if (k == "triple_fov") s.triple_fov = n;
        else if (k == "hud_position") s.hud_position = n;
        else if (k == "bloom") s.bloom = n;
        else if (k == "motion_blur") s.motion_blur = n != 0;
        else if (k == "depth_of_field") s.depth_of_field = n != 0;
        else if (k == "shadow_distance") s.shadow_distance = n;
        else if (k == "replay_60fps") s.replay_60fps = n != 0;
        else if (k == "fast_visibility") s.fast_visibility = n != 0;
        else if (k == "tyre_smoke") s.tyre_smoke = n;
        else if (k == "skid_marks") s.skid_marks = n;
        else if (k == "aniso_filter") s.aniso_filter = n;
        else if (k == "wheel_blur") s.wheel_blur = n != 0;
        else if (k == "smoke_duration") s.smoke_duration = n;
        else if (k == "smoke_amount") s.smoke_amount = n;
        else if (k == "upscaler") s.upscaler = n;
        else if (k == "fsr_quality") s.fsr_quality = n;
        else if (k == "fsr_sharpness") s.fsr_sharpness = n;
        else if (k == "cheat_credits") s.cheat_credits = n;
        else if (k == "cheat_no_damage") s.cheat_no_damage = n != 0;
        else if (k == "cheat_no_wear") s.cheat_no_wear = n != 0;
        else if (k == "cheat_no_penalties") s.cheat_no_penalties = n != 0;
        else if (k == "cheat_unlock_all") s.cheat_unlock_all = n != 0;
        else if (k == "cheat_any_first_car") s.cheat_any_first_car = n != 0;
        else if (k == "rewind") s.rewind = n != 0;
        else if (k == "rewind_seconds") s.rewind_seconds = n < 1 ? 1 : n > 30 ? 30 : n;
        else if (k == "login_bonus") s.login_bonus = n != 0;
        else if (k == "cheat_unlock_coffee") s.cheat_unlock_coffee = n != 0;
        else if (k == "cheat_unlock_license_b") s.cheat_unlock_license_b = n != 0;
        else if (k == "cheat_unlock_license_a") s.cheat_unlock_license_a = n != 0;
        else if (k == "cheat_unlock_license_ib") s.cheat_unlock_license_ib = n != 0;
        else if (k == "cheat_unlock_license_ia") s.cheat_unlock_license_ia = n != 0;
        else if (k == "cheat_unlock_license_s") s.cheat_unlock_license_s = n != 0;
        else if (k == "log_level") s.log_level = n;
        else if (k == "volume") s.volume = n;
        else if (k == "language") s.language = n;
        else if (k == "enter_button") s.enter_button = n;
        else if (k == "button_style") s.button_style = n;
        else if (k == "button_layout") s.button_layout = n;
        else if (k == "button_ps_colour") s.button_ps_colour = n;
        else if (k == "hide_cursor") s.hide_cursor = n != 0;
        else if (k == "free_look") s.free_look = n != 0;
        else if (k == "long_courses") g_course_tree_limit = n != 0 ? 40 : 0;  // tools/patch_course_tree.py
        else if (k == "hud_overlay") s.hud_overlay = n != 0;
        else if (k == "phone_dashboard") s.phone_dashboard = n != 0;
        else if (k == "phone_mirror") s.phone_mirror = n != 0;
        else if (k == "phone_port") s.phone_port = n;
        else if (k == "phone_mirror_fps") s.phone_mirror_fps = n;
        else if (k == "phone_mirror_width") s.phone_mirror_width = n;
        else if (k == "hud_mfd") s.hud_mfd = n != 0;
        else if (k == "hud_radar") s.hud_radar = n != 0;
        else if (k == "hud_map") s.hud_map = n != 0;
        else if (k == "hud_tower") s.hud_tower = n != 0;
        else if (k == "hud_hide_fuel") s.hud_hide_fuel = n != 0;
        else if (k == "hud_hide_tower") s.hud_hide_tower = n != 0;
        else if (k == "hud_time") s.hud_time = n != 0;
        else if (k == "hud_clock") s.hud_clock = n != 0;
        else if (k == "hud_rain") s.hud_rain = n != 0;
        else if (k == "hud_tyres") s.hud_tyres = n != 0;
        else if (k == "hud_lights") s.hud_lights = n != 0;
        else if (k == "hud_clock_24h") s.hud_clock_24h = v == "12" ? false : v == "24" || n != 0;
        else if (k == "hud_clock_pc") s.hud_clock_pc = n != 0 || v == "pc";
        else if (k == "hud_hide_time") s.hud_hide_time = n != 0;
        else if (k == "hud_hide_clock") s.hud_hide_clock = n != 0;
        else if (k == "hud_hide_rain") s.hud_hide_rain = n != 0;
        else if (k == "hud_hide_tyres") s.hud_hide_tyres = n != 0;
        else if (k == "hud_hide_lights") s.hud_hide_lights = n != 0;
        else if (k == "hud_hide_map") s.hud_hide_map = n != 0;
        else if (k == "hud_hide_pos") s.hud_hide_pos = n != 0;
        else if (k == "hud_hide_lap") s.hud_hide_lap = n != 0;
        else if (k == "hud_hide_laptime") s.hud_hide_laptime = n != 0;
        else if (k == "hud_hide_best") s.hud_hide_best = n != 0;
        else if (k == "hud_hide_gmeter") s.hud_hide_gmeter = n != 0;
        else if (k == "hud_dash") s.hud_dash = n != 0;
        else if (k == "hud_map_mode") s.hud_map_mode = v == "rotating" ? 1 : v == "zoomed" ? 2 : v == "fixed" ? 0 : std::max(0, std::min(n, 2));
        else if (k == "hud_map_zoom") s.hud_map_zoom = std::max(100, std::min(n, 3000));
        else if (k == "hud_dash_units") s.hud_dash_units = v == "mph" ? 1 : v == "kmh" ? 0 : n;
        else if (k == "hud_tower_cols") s.hud_tower_cols = v;
        else if (k == "hud_tower_rows") s.hud_tower_rows = std::max(0, std::min(n, 32));
        else if (k == "hud_tower_name") s.hud_tower_name = v == "short" ? 1 : v == "car" ? 2 : v == "driver" ? 0 : n;
        else if (k == "hud_tyres_show") s.hud_tyres_show = v;
        else if (k == "hud_tyres_layout") s.hud_tyres_layout = v == "compact" ? 1 : v == "cards" ? 0 : n;
        else if (k == "hud_tower_flags") s.hud_tower_flags = n != 0 || v == "on";
        else if (k == "hud_style") s.hud_style = v == "gt4" ? 0 : v == "gt6" ? 1 : n;
        else if (k == "hud_radar_show") s.hud_radar_show = v == "off" ? 0 : v == "near" ? 1 : v == "always" ? 2 : n;
        else if (k == "hud_radar_range") s.hud_radar_range = std::max(5, std::min(n, 200));
        else if (k == "hud_radar_cars") s.hud_radar_cars = std::max(0, std::min(n, 100));
        else if (k == "hud_radar_bg") s.hud_radar_bg = std::max(0, std::min(n, 100));
        else if (k == "hud_radar_size") s.hud_radar_size = std::max(25, std::min(n, 300));
        else if (k == "hud_radar_labels") s.hud_radar_labels = n != 0 || v == "on";
        else if (k == "hud_radar_square") s.hud_radar_square = n != 0 || v == "square";
        else if (k == "hud_radar_zoom") {  // "10,20,40" or "off"
            s.hud_radar_zoom.clear();
            for (const char* q = v.c_str(); *q;) {
                int m = atoi(q);
                if (m >= 5) s.hud_radar_zoom.push_back(std::min(m, 200));
                const char* c = strchr(q, ',');
                if (!c) break;
                q = c + 1;
            }
        } else if (k == "hud_radar_colours") {  // "ffffff,auto,ffb020,ff4040,0c1015"
            const char* q = v.c_str();
            for (int i = 0; i < 5 && *q; i++) {
                s.hud_radar_colours[i] = strncmp(q, "auto", 4) == 0 ? 0 : (unsigned)strtoul(q, nullptr, 16) & 0xFFFFFF;
                const char* c = strchr(q, ',');
                if (!c) break;
                q = c + 1;
            }
        } else if (k == "mfd_zoom") s.mfd_zoom = v;
        else if (k == "ai_skill") s.ai_skill = n < 0 ? 0 : n > 255 ? 255 : n;
        else if (k == "ai_roster") s.ai_roster = n != 0;
        else if (k == "rig") s.rig = n != 0 || v == "on";
        else if (k == "rig_port") s.rig_port = v;
        else if (k == "rig_baud") s.rig_baud = n == 19200 ? 19200 : 115200;
        else if (k == "rig_tach") s.rig_tach = n != 0;
        else if (k == "rig_matrix") s.rig_matrix = n != 0;
        else if (k == "rig_tach_stretch") s.rig_tach_stretch = n != 0;
        else if (k == "rig_cylinders") s.rig_cylinders = std::max(1, std::min(n, 16));
        else if (k == "rig_tach_max") s.rig_tach_max = std::max(1000, std::min(n, 20000));
        else if (k == "rig_blink") s.rig_blink = std::max(0, std::min(n, 100));
        else if (k == "rig_bright") s.rig_bright = std::max(0, std::min(n, 15));
        else if (k == "rig_rotate") s.rig_rotate = n & 3;
        else if (k == "rig_mirror_lr") s.rig_mirror_lr = n != 0;
        else if (k == "rig_mirror_ud") s.rig_mirror_ud = n != 0;
        else if (k == "rig_tach_smooth") s.rig_tach_smooth = std::max(0, std::min(n, 1000));
        else if (k == "rig_tach_cal") s.rig_tach_cal = std::max(50, std::min(n, 150));
        else if (k.rfind("rig_tach_cal_", 0) == 0 && k.size() > 13) {
            const int i = atoi(k.c_str() + 13);
            if (i >= 0 && i < 12) s.rig_tach_off[i] = std::max(-2000, std::min(n, 2000));
        }
        else if (k == "hud2") s.hud2 = n != 0 || v == "on";
        else if (k == "hud2_monitor") s.hud2_monitor = v;
        else if (k == "hud2_scale") s.hud2_scale = n;
        else if (k == "hud2_pieces") {  // "mfd,tyres,map"
            static const char* pieces[] = {"mfd", "fuel", "radar", "map", "tower", "time", "clock", "rain", "tyres", "lights", "dash"};  // HudPiece order
            s.hud2_pieces = 0;
            size_t a = 0;
            while (a <= v.size()) {
                size_t b = v.find(',', a);
                if (b == std::string::npos) b = v.size();
                std::string w = v.substr(a, b - a);
                while (!w.empty() && w.front() == ' ') w.erase(0, 1);
                while (!w.empty() && w.back() == ' ') w.pop_back();
                for (int i = 0; i < 11; i++)
                    if (w == pieces[i]) s.hud2_pieces |= 1u << i;
                a = b + 1;
            }
        } else if (k.rfind("hud2_", 0) == 0) {  // hud2_<piece>_x / _y / _size
            static const char* pieces[] = {"mfd", "fuel", "radar", "map", "tower", "time", "clock", "rain", "tyres", "lights", "dash"};  // HudPiece order
            const size_t u = k.rfind('_');
            const std::string name = k.substr(5, u > 5 ? u - 5 : 0), what = k.substr(u + 1);
            for (int i = 0; i < 11; i++)
                if (name == pieces[i]) {
                    if (what == "x" || what == "y") s.hud2_pos[i][what == "y"] = n < 0 ? -1.0f : std::max(0.0f, std::min((float)atof(v.c_str()), 100.0f));
                    else if (what == "size") s.hud2_size[i] = std::max(25, std::min(n > 0 ? n : 100, 400));
                }
        }
        else if (k.rfind("hud_", 0) == 0 && ((k.size() > 10 && k.compare(k.size() - 6, 6, "_style") == 0) || (k.size() > 12 && k.compare(k.size() - 8, 8, "_opacity") == 0) || (k.size() > 9 && k.compare(k.size() - 5, 5, "_size") == 0 && k != "hud_radar_size"))) {
            // hud_<piece>_style = modern | game | gt4 (absent: hud_style), hud_<piece>_opacity = 0..100 (the box's background)
            static const char* pieces[] = {"mfd", "fuel", "radar", "map", "tower", "time", "clock", "rain", "tyres", "lights", "dash"};  // HudPiece order
            const bool style = k.back() == 'e' && k.compare(k.size() - 6, 6, "_style") == 0, size = k.compare(k.size() - 5, 5, "_size") == 0;
            const std::string name = k.substr(4, k.size() - 4 - (style ? 6 : size ? 5 : 8));
            for (int i = 0; i < 11; i++)
                if (name == pieces[i]) {
                    if (size) s.hud_piece_size[i] = std::max(25, std::min(n > 0 ? n : 100, 300));
                    else if (style) s.hud_piece_style[i] = v == "modern" ? 0 : v == "game" || v == "gt6" ? 1 : v == "gt4" ? 2 : v == "default" || v.empty() ? -1 : std::max(-1, std::min(n, 2));
                    else s.hud_piece_opacity[i] = v.empty() || v == "default" ? -1 : std::max(0, std::min(n, 100));
                }
        }
        else if (k.rfind("hud_", 0) == 0 && k.size() > 6 && (k.back() == 'x' || k.back() == 'y') && k[k.size() - 2] == '_') {
            static const char* pieces[] = {"mfd", "fuel", "radar", "map", "tower", "time", "clock", "rain", "tyres", "lights", "dash"};  // HudPiece order
            for (int i = 0; i < 11; i++)
                if (k.substr(4, k.size() - 6) == pieces[i]) s.hud_pos[i][k.back() == 'y'] = n < 0 ? -1.0f : std::max(0.0f, std::min((float)atof(v.c_str()), 100.0f));
        }
        else if (k == "hud_scale") s.hud_scale = n;
        else if (k == "anti_aliasing") {  // 0 off, "fxaa" 1, "smaa" 3, "msaa2"/"msaa4"/"msaa8" 2/4/8, "ssaa150"/"ssaa200" 15/20
            const int a = v == "fxaa" ? 1 : v == "smaa" ? 3 : v == "taa" ? 5 : v == "ssaa150" ? 15 : v == "ssaa200" ? 20 : v.rfind("msaa", 0) == 0 ? atoi(v.c_str() + 4) : n;
            s.anti_aliasing = a == 1 || a == 2 || a == 3 || a == 4 || a == 5 || a == 8 || a == 15 || a == 20 ? a : 0;
        }
        else if (k == "mfd_up") s.mfd_up = v;
        else if (k == "mfd_down") s.mfd_down = v;
        else if (k == "mfd_left") s.mfd_left = v;
        else if (k == "mfd_right") s.mfd_right = v;
        else if (k == "local_server") s.local_server = n != 0;
        else if (k == "server_port") s.server_port = n;
        else if (k == "online_id") { if (!v.empty()) s.online_id = v; }  // (empty: keep the default)
    }
    fclose(f);
    if (s.anti_aliasing == 5) {  // TAA: AMD FSR 4 at native resolution (rsx/vk/vk_upscale.cpp), Vulkan only
        s.upscaler = 1;
        s.fsr_quality = 0;
    }
    if (s.window_width < 320) s.window_width = 1280;
    if (s.window_height < 240) s.window_height = 720;
    if (s.fps_cap < 0) s.fps_cap = 0;
    if (s.hdr_paper_white < 80 || s.hdr_paper_white > 1000) s.hdr_paper_white = 203;
    if (s.hdr_peak < s.hdr_paper_white) s.hdr_peak = s.hdr_paper_white;
    if (s.hdr_peak > 10000) s.hdr_peak = 10000;
    if (s.hdr_black < 0 || s.hdr_black > 100) s.hdr_black = 0;
    return true;
}
