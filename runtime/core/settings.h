// Player settings from gt6-launcher.ini (written by GT6 Launcher.exe). Every default keeps the
// behaviour the runtime had before the launcher existed.
#pragma once
#include <string>
#include <vector>

struct Settings {
    // game files (empty: main.cpp's built-in defaults)
    std::string iso, hdd0_read, hdd0, flash, elf, modules;
    // 0 OpenGL, 1 Vulkan (a PC that cannot run it falls back to OpenGL)
    int renderer = 0;
    std::string gpu;  // adapter name for Vulkan; empty = the default GPU
    // 0 window, 1 borderless full screen
    int window_mode = 0;
    int window_width = 1280, window_height = 720;
    int monitor = 0;  // 0 = primary, n = the n-th display (1-based, EnumDisplayMonitors order)
    // PS3 video output the game is told about: 0 720p, 1 1080p
    int video_mode = 0;
    bool vsync = false;
    int fps_cap = 0;  // frames per second, 0 = no cap
    // 0 keep the picture's shape, 1 stretch to the window, 2 whole-number scaling
    int aspect = 0;
    // 0 smooth (bilinear), 1 sharp (nearest)
    int filter = 0;
    bool fps_overlay = false;
    bool spectators = true;  // false: the crowd is not drawn (see main.cpp)
    // Internal resolution: the 3D view, its depth and the display buffers are drawn this many times
    // larger (1 = as the game asks, exactly the old behaviour). res_height asks for a target height
    // instead (1440, 2160, ...); main.cpp turns it into res_scale.
    float res_scale = 1.0f;
    int res_height = 0;
    // The rear-view mirror, the glare and the shadow maps at higher resolutions (0: as the game asks).
    // mirror_res: 1 the same scale as res_scale, 2-4 that scale; glare_res: 2-4 that scale; shadow_res: 2048, 4096.
    int mirror_res = 0, glare_res = 0, shadow_res = 0;
    // What main.cpp makes of them; res_custom: anything above is on (the shaders are generated for it).
    float mirror_scale = 1.0f, glare_scale = 1.0f, shadow_scale = 1.0f;
    bool res_custom = false;
    // Tyre smoke and live tyre marks, each 0 off, 25 the original game, 100 far more (see main.cpp).
    int tyre_smoke = 25, skid_marks = 25;
    // Anisotropic filtering for mipmapped textures: 0 as the game asks, 2/4/8/16 at least that much
    // (the game's own setting is kept where it asks for more). See rsx/*/..._texture.cpp.
    int aniso_filter = 0;
    bool wheel_blur = true;  // false: wheels are drawn as if not turning fast (see gl_fp.cpp, main.cpp)
    int smoke_duration = 25;  // how long smoke lasts: 0 half, 25 the original game, 50 twice, 100 four times
    // single-player cheats (see core/cheats.cpp)
    int cheat_credits = 0;  // above 0: credits are raised to at least this
    bool cheat_no_damage = false, cheat_no_wear = false, cheat_no_penalties = false, cheat_unlock_all = false;
    // unlock_all with its parts: the coffee breaks, and each licence test with the tier it sits in
    bool cheat_unlock_coffee = false, cheat_unlock_license_b = false, cheat_unlock_license_a = false, cheat_unlock_license_ib = false,
         cheat_unlock_license_ia = false, cheat_unlock_license_s = false;
    int log_level = 1;  // LogLevel
    int volume = 100;   // game volume, 0-100
    int language = 1;   // PS3 system language id (1 English)
    int enter_button = 1;  // PS3 confirm button: 1 cross, 0 circle
    bool hide_cursor = false;  // no mouse pointer over the game window
    bool hidden_window = false;  // --precompile: the window only holds the OpenGL context
    bool free_look = false;  // the right stick turns the race camera (see core/freelook.cpp)
    // In-race fuel readout and MFD (see core/hud.cpp). hud_scale: pixels per font pixel, 0 from the window height.
    bool hud_overlay = false, hud_mfd = false, hud_radar = false, hud_map = false, hud_tower = false;
    bool hud_hide_fuel = false, hud_hide_tower = false;  // hide the game's own fuel gauge and standings
    float hud_pos[11][2] = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}};  // HudPiece: top left in percent of the picture (decimals allowed: the in-game drag writes them), -1 the default
    // radar (see core/hud.cpp): show 0 off, 1 while a car is near, 2 always; range and zoom steps in metres; car and
    // background opacity in percent; size in percent; colours RRGGBB for you, other cars (0: each its own), close,
    // alongside, background
    int hud_radar_show = 2, hud_radar_range = 30, hud_radar_cars = 100, hud_radar_bg = 80, hud_radar_size = 100;
    std::vector<int> hud_radar_zoom;
    bool hud_radar_labels = false, hud_radar_square = false;
    unsigned hud_radar_colours[5] = {0xF2B33D, 0xFFFFFF, 0xF08A3C, 0xE5484D, 0x000000};
    // more pieces: race time, clock (the game's time of day, or the PC's with hud_clock_pc), rain, tyres, headlights
    bool hud_time = false, hud_clock = false, hud_rain = false, hud_tyres = false, hud_lights = false;
    bool hud_clock_24h = true, hud_clock_pc = false;
    // timing tower: columns (any of gap,int,best,last), rows shown (0 all), flags, name 0 driver 1 short code 2 car
    std::string hud_tower_cols = "gap";
    int hud_tower_rows = 0, hud_tower_name = 0;
    bool hud_tower_flags = true;
    bool hud_hide_map = false;
    bool hud_hide_pos = false, hud_hide_lap = false, hud_hide_laptime = false, hud_hide_best = false, hud_hide_gmeter = false;  // more of GT6's own
    int hud_map_mode = 0;      // our track map: 0 fixed north-up, 1 rotating, 2 zoomed in and rotating
    int hud_map_zoom = 400;    // metres across the zoomed map
    bool hud_dash = false;     // our digital speedo, tacho and warning lamps (the dash piece)
    int hud_dash_units = 0;    // 0 km/h, 1 mph  // GT6's own course map (its menu widgets, core/hud.cpp)
    bool hud_hide_time = false, hud_hide_clock = false, hud_hide_rain = false, hud_hide_tyres = false, hud_hide_lights = false;  // the game's own
    std::string mfd_zoom;  // the radar zoom button on a wheel, "vid:pid:button" like the mfd_ keys
    int hud_style = 0;  // 0 the GT4 port's boxes (a more modern finish), 1 like GT6's own HUD (outlined bold upright text, light shading)
    int hud_scale = 0;
    std::string mfd_up, mfd_down, mfd_left, mfd_right;  // wheel buttons, "vid:pid:button" (hex, hex, from 1)
    bool rewind = true;        // race rewind: pause, L1 / R key back a second at a time, unpause (core/rewind.cpp)
    int rewind_seconds = 10;   // how far back it can go
    bool login_bonus = true;  // online GT6's consecutive-day prize bonus, played offline (see core/cheats.cpp)
    bool cheat_any_first_car = false;  // a new save can buy any car first, not only the Honda FIT (see core/cheats.cpp)
    int button_style = 0;   // which controller the button prompts show: ButtonStyle (see core/btnicons.cpp)
    int button_layout = 0;  // labels on 8BitDo and GuliKit pads: ButtonLayout; other pads ignore it
    int button_ps_colour = 0;  // 1: PlayStation face symbols in colour; other pads ignore it
    int fov = 0;  // degrees added to the race cameras' vertical field of view; 0 the original game (see core/camera_view.cpp)
    int wide_aspect = 0;  // the race picture's shape: 0 16:9, the original game; 1 21:9; 2 32:9; 3 the window's own
    int bloom = 50;  // strength of the glare around bright things: 0 off, 50 the original game, 100 twice (see bloom_copy)
    bool motion_blur = true, depth_of_field = true;  // false: the game's blur or focus pass is left out (see rsx/res_passes.h)
    int shadow_distance = 100;  // how far the sun's shadows reach, percent of the original game's distance (see main.cpp)
    bool replay_60fps = false;  // replays and TV camera shots at 60 fps, not the game's 30 (see main.cpp)
    bool fast_visibility = false;  // Vulkan: the game's per-object pixel counts are answered at once (see vk_renderer.cpp)
    // HDR output on a display Windows has in HDR mode, Vulkan only (see vk_core.cpp's make_swapchain). Off: the window is as
    // before. hdr_paper_white: nits of the game's white; hdr_peak: nits the highlights above it roll off to;
    // hdr_black: hundredths of a nit the game's black is lifted to. hdr_calibrated: the setup screens have been accepted.
    bool hdr_output = false, hdr_calibrated = false;
    int hdr_paper_white = 203, hdr_peak = 400, hdr_black = 0;
    // Opponents page (core/opponents.cpp): above 0, every AI driver's braking and cornering skill is raised to at least
    // this; ai_roster: AI drivers (and rivals) come from opponents.txt next to GT6.exe, with their own names and skills
    int ai_skill = 0;
    bool ai_roster = false;
    // Anti-aliasing (see rsx/aa.h): 0 off, 1 FXAA or 3 SMAA on the game's picture before the HUD, 2/4/8 MSAA on the 3D view
    int anti_aliasing = 0;
    // Upscaling (Vulkan, internal resolution above 720p): the internal resolution is what comes out, the 3D view draws lower.
    int upscaler = 0;       // 0 off, 1 AMD FSR 4, 2 NVIDIA DLSS (not in this build)
    int fsr_quality = 0;    // 0 native AA (x1), 1 quality (x1.5), 2 balanced (x1.7), 3 performance (x2), 4 ultra performance (x3)
    int fsr_sharpness = 0;  // 0-100
    // HUD position on a wide picture: 0 the HUD stays in the middle 16:9, 1 its side parts go out to the screen edges
    int hud_position = 0;
    bool hud_edges = false;  // what main.cpp makes of it: 1, and the picture really is wider than 16:9
    // (kept last, so objects built before them still find every other field where it was)
    int hud_piece_size[11] = {100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100};  // HudPiece: % of the normal size (the radar: hud_radar_size)
    int hud_piece_style[11] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};  // HudPiece: 0 modern, 1 game, 2 GT4; -1 hud_style
    std::string hud_tyres_show = "temp,wear";
    int hud_tyres_layout = 0;  // 0 a card per tyre, 1 compact (small tyres round a car)  // the tyres piece's lines: any of temp, wear, load, slip
    int hud_piece_opacity[11] = {-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};  // HudPiece: the box's background 0..100; -1 the style's own
    // Phone dashboard (see core/phone.cpp): a page on the home network with live telemetry; phone_mirror adds the
    // rear-view mirror as a video stream (fps, and the width pictures are scaled to). (Kept last, like the fields above.)
    bool phone_dashboard = false, phone_mirror = false;
    int phone_port = 8095, phone_mirror_fps = 20, phone_mirror_width = 640;
    // Second display (see core/hud.cpp): chosen pieces drawn in a borderless black window on another monitor.
    // hud2_monitor: the monitor's device name (\\.\DISPLAY4) or its number from 1 in Windows' order; empty the first
    // monitor that is not the primary. hud2_pieces: those pieces move there (HudPiece bits).
    bool hud2 = false;
    std::string hud2_monitor;
    unsigned hud2_pieces = 0;
    float hud2_pos[11][2] = {{-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}, {-1, -1}};  // % of that monitor (decimals allowed), -1 the default
    int hud2_size[11] = {100, 100, 100, 100, 100, 100, 100, 100, 100, 100, 100};  // % of the normal size there (on top of the piece's own)
    int hud2_scale = 0;  // the second display's HUD unit: 0 from its height, as the main HUD
    // Rig devices (see core/rig.cpp): a SimHub-firmware dash board on a COM port, a tachometer gauge and an 8x8 gear
    // matrix. Defaults are Kyle's SimHub settings.
    bool rig = false, rig_tach = true, rig_matrix = true, rig_tach_stretch = false;  // (Kyle 12 Nov: the needle should match the car)
    std::string rig_port = "COM3";
    int rig_baud = 115200, rig_cylinders = 4, rig_tach_max = 11000, rig_blink = 92, rig_bright = 7, rig_rotate = 0;
    bool rig_mirror_lr = false, rig_mirror_ud = false;  // (Kyle's board: 0 and no mirror once rig_proto sends the rows bottom first)
    int rig_tach_smooth = 0;  // ms: the needle follows the rpm this smoothly (0 none)
    int rig_tach_cal = 100;  // overall trim, % on the tone (Kyle 12 Nov: the needle stopped short of 11000 at 100)
    int rig_tach_off[12] = {};  // rpm offset at 0, 1000 ... 11000 rpm (rig_tach_cal_0 .. rig_tach_cal_11), straight lines between
    // How much smoke a smoking tyre makes, without changing the temperature it starts at (tyre_smoke): 0 a quarter, 25 the
    // original game, 100 four times (g_smoke_gain, see tools/patch_smoke_gain.py).
    int smoke_amount = 25;
    // Triple screens (core/triple.cpp, Vulkan only). display_layout: 0 one display (as before), 1 panorama: one wide
    // picture in a borderless window across span_monitors (left,centre,right: display numbers as `monitor`; empty: the
    // three side by side found in Windows), 2 true triple (three views; not built yet).
    // span_res: rows the panorama is drawn at, 0 the window's height. span_bezel_px: pixels hidden behind each bezel
    // between two screens (the picture is drawn that much wider and those columns are skipped).
    int display_layout = 0;
    std::string span_monitors;
    int span_res = 0;
    int span_bezel_px = 0;
    // Mode 2's geometry (read now so the launcher's values survive; used once true triple is built): side screen angle
    // in degrees (0: from the geometry, facing the eye), bezel in mm, screen diagonal in inches, eye to centre screen in
    // cm, field of view override in degrees across the centre screen (0: calculated).
    int triple_angle = 0, triple_bezel_mm = 0, triple_size_in = 32, triple_eye_cm = 70, triple_fov = 0;
    // Track Editor (kept last too): online features talk to GT6LocalServer on this PC, never beyond 127.0.0.1 (see hle/local_server.cpp).
    bool local_server = false;
    int server_port = 8086;
    std::string online_id = "KILLAKIWI";
};
enum ButtonStyle {
    BUTTON_STYLE_PS3 = 0,  // the game's own icons
    BUTTON_STYLE_XBOX_SERIES = 1,
    BUTTON_STYLE_PS4 = 2,
    BUTTON_STYLE_PS5 = 3,
    BUTTON_STYLE_XBOX_ONE = 4,
    BUTTON_STYLE_8BITDO_ULTIMATE = 5,
    BUTTON_STYLE_8BITDO_ULTIMATE_2 = 6,
    BUTTON_STYLE_GULIKIT_KK3_MAX = 7,
};
enum ButtonLayout { BUTTON_LAYOUT_XBOX = 0, BUTTON_LAYOUT_NINTENDO = 1 };
// Which letters the prompts use. Nintendo labels go by position, as these pads send positional XInput:
// bottom (the game's Cross) B, right (Circle) A, left (Square) Y, top (Triangle) X.
enum ButtonFamily { BUTTON_FAMILY_PLAYSTATION, BUTTON_FAMILY_XBOX, BUTTON_FAMILY_NINTENDO };
extern Settings g_settings;
// True for the pads with uncoloured labels, which is where button_layout applies.
inline bool button_style_plain() {
    const int s = g_settings.button_style;
    return s == BUTTON_STYLE_8BITDO_ULTIMATE || s == BUTTON_STYLE_8BITDO_ULTIMATE_2 || s == BUTTON_STYLE_GULIKIT_KK3_MAX;
}
inline ButtonFamily button_family() {
    const int s = g_settings.button_style;
    if (s == BUTTON_STYLE_PS3 || s == BUTTON_STYLE_PS4 || s == BUTTON_STYLE_PS5) return BUTTON_FAMILY_PLAYSTATION;
    return button_style_plain() && g_settings.button_layout == BUTTON_LAYOUT_NINTENDO ? BUTTON_FAMILY_NINTENDO : BUTTON_FAMILY_XBOX;
}
// True when the PlayStation symbols are shown in colour (Cross, Circle, Square, Triangle: see core/btnicons.cpp).
inline bool button_ps_coloured() { return g_settings.button_ps_colour != 0 && button_family() == BUTTON_FAMILY_PLAYSTATION; }
extern float g_shadow_far_scale;  // defined with the translated shadow setter (tools/patch_shadow_far.py); 1 by default
extern bool g_replay60;  // defined with the translated frame interval code (tools/patch_replay60.py); false by default
extern float g_skid_delta;  // read by the translated wheel effects code (tools/patch_gen.py); 0 by default
extern float g_smoke_gain;  // the same code's smoke strength factor (tools/patch_smoke_gain.py); 1 by default

// Bloom: GT6 draws its glare image on the GPU, and copies it to memory at 480x270 for the SPUs to add to the tone-mapped
// frame. The strength setting scales that copy's colour on its way into memory, so the SPUs add more or less of it.
// (memory holds [A R G B] bytes)
float bloom_strength();  // 1: the original game
void bloom_set(int v);   // the slider's 0-100, changed while the game runs (core/live_settings.cpp)
inline void bloom_copy(unsigned* row, unsigned pixels, float k) {
    for (unsigned x = 0; x < pixels; x++) {
        unsigned char* p = (unsigned char*)&row[x];
        for (int c = 1; c < 4; c++) {
            const float v = (float)p[c] * k + 0.5f;
            p[c] = v >= 255.0f ? 255 : (unsigned char)v;
        }
    }
}

// Reads the file (missing file or keys: defaults). Returns false if the file could not be opened.
bool settings_load(const std::string& path);
// The same into any Settings (the file read again while the game runs: core/live_settings.cpp).
bool settings_parse(const std::string& path, Settings& s);
// <folder of GT6.exe>\gt6-launcher.ini
std::string settings_default_path();
// One log line with what was read (after the log file is open).
void settings_log(const std::string& path);
// RSX max-anisotropy index (0..7 = 1, 2, 4, 6, 8, 10, 12, 16x) a sampler uses: the game's own `game`,
// raised to aniso_filter for a mipmapped colour texture (never for depth compares or unmipmapped reads,
// which are render targets and lookup tables).
inline unsigned aniso_index(unsigned game, bool mipmapped, bool depth_compare) {
    const int f = g_settings.aniso_filter;
    if (f <= 1 || !mipmapped || depth_compare) return game;
    const unsigned want = f >= 16 ? 7 : f >= 8 ? 4 : f >= 4 ? 2 : 1;
    return want > game ? want : game;
}
